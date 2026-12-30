// SPDX-License-Identifier: GPL-2.0-or-later
// Core guest hook engine: detour allocator, boot/job/cache/GParam/FxInit fixes,
// SIGTRAP handler, MainTask profiler, and top-level Install() dispatcher.
#include "bb_guest_hooks_internal.h"
#include "bb_golden_engine.h"
#include "bbport_cheats.h"
#include "bbport_crash_blackbox.h"
#include "bbport_effect_flags.h"
#include "bbport_frame_rate.h"
#include "bbport_fx_init_clear.h"
#include "bbport_gparam_lerp_fix.h"
#include "bbport_heap_sites.h"
#include "bbport_portrait_remaster.h"
#include "bbport_sections.h"
#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "platform/gnm/gnm.h"
#include "render/runtime.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#include <utility>

extern "C" void runtime_memory_note_write(uintptr_t address, uint64_t size);
extern "C" bool BbLookupMappedEnd(uint64_t address, uintptr_t& out_end);
extern "C" void runtime_re_watch(uint64_t address);

namespace BbGuestHooks {
namespace Detail {


/// The return of the game's GPU memory range allocator 0x26aa070 (rdi allocator, rsi size,
/// rdx alignment; it returns a node: [node + 8] the start, [[node + 0x18] + 8] the end, the next
/// node's start): `add rsp, 0x18` in its epilogue, reached by its own branches only.
constexpr u64 AllocReturn = 0x26aa255;
constexpr unsigned char AllocReturnCode[4] = {0x48, 0x83, 0xc4, 0x18};
RangeCallback on_range_allocated = nullptr;

/// The game's other GPU memory heap (TLSF-like, headers in the memory: free at 0x20858a0, alloc at
/// 0x2085a60), reached through a pointer at 0x54b9f38 set at startup. Its only three callers
/// (wrappers that record {address, size} in a map) pass r8 = rbp - 0x50 for the size handed out and
/// follow the call with `mov rbx, rax` (rax: the address).
constexpr std::array<u64, 3> HeapAllocReturns = {0x11e6629, 0x11e6736, 0x11e6846};
constexpr unsigned char HeapAllocReturnCode[3] = {0x48, 0x89, 0xc3};

/// BB_FRAME_STATS: the range allocator's collector (0x26aa860, `push rbp`; rdi the allocator): its
/// live range count [+0xc8] and byte count [+0xd0] are noted for the frame stats.
constexpr u64 CollectorEntry = 0x26aa860;
constexpr unsigned char CollectorEntryCode[1] = {0x55};

/// BB_HEAP_SITES=1: the game's deferred object release (0xbb5f10) skips the destruction when the
/// registry check (0xbf0790) fails: `js 0xbb5fc7` there, its result counted (eax).
constexpr u64 ReleaseCheck = 0xbb5fb0;
constexpr unsigned char ReleaseCheckCode[2] = {0x78, 0x15};

/// `call memcpy` (0x261a1b0: rdi destination, rsi source, rdx size) in the resource loaders:
/// 0x216d420 and 0x2171d60 copy texture and buffer data into GPU memory (most of the write
/// faults while areas stream in).
struct CallSite {
    u64 offset;
    unsigned char code[5];
};
constexpr std::array<CallSite, 2> MemcpySites = {{
    {0x216d5ea, {0xe8, 0xc1, 0xcb, 0x4a, 0x00}},
    {0x2171fea, {0xe8, 0xc1, 0x81, 0x4a, 0x00}},
}};
std::array<std::atomic<u64>, MemcpySites.size()> hits{};

/// The game's memcpy at those sites: the GPU side is told before (its write traps lift: no fault
/// per page) and after the copy (the data now there), as for file reads.
void* PS4_SYSV_ABI LoaderCopy(void* dst, const void* src, std::size_t size) {
    runtime_memory_note_write(reinterpret_cast<u64>(dst), size);
    std::memcpy(dst, src, size);
    runtime_memory_note_write(reinterpret_cast<u64>(dst), size);
    return dst;
}

/// bbport: native detours (default; BB_GUEST_HOOK_TRAPS=1: int3 traps). Each hooked site jumps to
/// a stub next to the image that calls the handler and runs the instructions the jump covers;
/// the copy call sites call LoaderCopy through a trampoline there. An int3 trap costs a signal
/// (a few microseconds in the kernel) per call; a detour costs a call. The int3 written first
/// stays the fallback while the jump's bytes go in: OnTrap sends a thread that meets it to the stub.
struct NativeSite {
    u64 offset;
    std::atomic<u64> stub{0};
};
std::array<NativeSite, 4> native_sites{{{AllocReturn}, {HeapAllocReturns[0]}, {HeapAllocReturns[1]},
                                        {HeapAllocReturns[2]}}};
u8* stub_page = nullptr;
bool HasStubPage() noexcept { return stub_page != nullptr; }
std::size_t stub_used = 0;
constexpr std::size_t StubPageSize = 65536;

/// A page within +-2 GiB of the image (below or above its base).
u8* MapStubPage() {
    const u64 above_base = ImageBase + 0x6000000ull;
    for (u64 k = 1; k <= 64; ++k) {
        for (const u64 hint : {ImageBase - k * (16ull << 20), above_base + k * (16ull << 20)}) {
            void* p = mmap(reinterpret_cast<void*>(hint & ~0xFFFFull), StubPageSize,
                           PROT_READ | PROT_WRITE | PROT_EXEC,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p != MAP_FAILED) {
                return static_cast<u8*>(p);
            }
        }
    }
    return nullptr;
}


/// Copies `e` into the stub page; returns its address there, or 0.
u64 PlaceStub(const Emitter& e) {
    if (!stub_page || e.overflow || stub_used + e.size > StubPageSize) {
        return 0;
    }
    u8* at = stub_page + stub_used;
    std::memcpy(at, e.code.data(), e.size);
    stub_used += (e.size + 15) & ~std::size_t(15);
    return reinterpret_cast<u64>(at);
}

bool Rel32To(u64 from_next, u64 to, std::uint32_t& rel) {
    const std::int64_t d = std::int64_t(to) - std::int64_t(from_next);
    if (d < INT32_MIN || d > INT32_MAX) {
        return false;
    }
    rel = std::uint32_t(std::int32_t(d));
    return true;
}

/// Replaces bytes [1, 5) at `address` (byte 0 is the trap already there), then byte 0.
void WriteJumpOverTrap(u64 address, u8 opcode, std::uint32_t rel) {
    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
    const std::size_t span = (address + 5) - reinterpret_cast<u64>(page);
    mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
    auto* p = reinterpret_cast<u8*>(address);
    for (int i = 0; i < 4; ++i) {
        __atomic_store_n(p + 1 + i, u8(rel >> (8 * i)), __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(p, opcode, __ATOMIC_SEQ_CST);
    mprotect(page, span, Core::GuestCodeProtection());
}

void PS4_SYSV_ABI AllocHook(u64 node) {
    if (!node) {
        return;
    }
    const u64 start = *reinterpret_cast<const u64*>(node + 8);
    const u64 next = *reinterpret_cast<const u64*>(node + 0x18);
    const u64 end = next ? *reinterpret_cast<const u64*>(next + 8) : start;
    if (end > start && end - start < (u64(1) << 32)) {
        on_range_allocated(start, end - start);
    }
}

void PS4_SYSV_ABI HeapHook(u64 address, u64 size) {
    if (address != 0 && size != 0 && size < (u64(1) << 32)) {
        on_range_allocated(address, size);
    }
}

/// The detour of a site whose int3 is in place (Patch). False: left as a trap.
bool InstallDetour(NativeSite& site) {
    const u64 address = ImageBase + site.offset;
    Emitter e;
    u64 back = 0;
    if (site.offset == AllocReturn) {
        // `add rsp, 0x18; pop rbx` (5 bytes) in the allocator's epilogue; rax: the node.
        if (reinterpret_cast<const u8*>(address)[4] != 0x5b) {
            return false;
        }
        e.SaveVolatile();
        e.Bytes({0x48, 0x89, 0xc7}); // mov rdi, rax (unchanged by the saving)
        e.CallAbs(reinterpret_cast<const void*>(&AllocHook));
        e.RestoreVolatile();
        e.Bytes({0x48, 0x83, 0xc4, 0x18}); // add rsp, 0x18
        e.Bytes({0x5b});                   // pop rbx
        back = address + 5;
    } else {
        // `mov rbx, rax; test rbx, rbx` (6 bytes) after the heap call; [rbp - 0x50]: the size.
        const auto* code = reinterpret_cast<const u8*>(address);
        if (code[3] != 0x48 || code[4] != 0x85 || code[5] != 0xdb) {
            return false;
        }
        e.Bytes({0x48, 0x89, 0xc3});                               // mov rbx, rax
        e.Bytes({0x48, 0x8d, 0xa4, 0x24, 0x80, 0xff, 0xff, 0xff}); // lea rsp, [rsp - 128]
        e.SaveVolatile();
        e.Bytes({0x48, 0x89, 0xdf});       // mov rdi, rbx
        e.Bytes({0x48, 0x8b, 0x75, 0xb0}); // mov rsi, [rbp - 0x50]
        e.CallAbs(reinterpret_cast<const void*>(&HeapHook));
        e.RestoreVolatile();
        e.Bytes({0x48, 0x8d, 0xa4, 0x24, 0x80, 0x00, 0x00, 0x00}); // lea rsp, [rsp + 128]
        e.Bytes({0x48, 0x85, 0xdb});                               // test rbx, rbx
        back = address + 6;
    }
    // jmp back
    const u64 jmp_at = reinterpret_cast<u64>(stub_page + stub_used) + e.size;
    std::uint32_t rel_back = 0;
    if (!Rel32To(jmp_at + 5, back, rel_back)) {
        return false;
    }
    e.Bytes({0xe9});
    e.U32(rel_back);
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    site.stub.store(stub, std::memory_order_release); // a thread at the trap now goes there
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// The copy call sites: the call's target becomes a trampoline to LoaderCopy.
bool InstallCallDetour(u64 offset) {
    Emitter e;
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(reinterpret_cast<u64>(&LoaderCopy));
    const u64 stub = PlaceStub(e);
    const u64 address = ImageBase + offset;
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe8, rel);
    return true;
}
/// Game effects switched while the game runs (no restart). The community patches only set them
/// at start; here the same switches are written live:
///  - Ambient occlusion (SSAO), motion blur, the game's own anti-aliasing and the shadows of
///    dynamic lights are bytes of the renderer's options (+0x2968, +0x2969, +0x296a, +0x296e;
///    the patches change the immediates that set them in the constructor at 0x22c2542, 0x22c2532).
///    The renderer tests them while it builds each frame. The constructor's tail (0x22c254c)
///    reports the options' address; written there and on every change.
///  - Chromatic aberration (0x229faa8) and depth of field (0x21d7bbc) are code the patches
///    replace: written back and forth here; the game's own bytes are kept as they were found.
/// BB_HOT_EFFECTS=0: the patches at start as before (patches.py).
/// The options objects built so far (the game builds about ten at a load, one per render context).
constexpr std::size_t MaxEffectObjects = 64;
constexpr u64 SceneTargetsVtable0 = 0x53b8450ull; // Primary vtable written at sub_22c1050+0x14 / dtor 0x22c2e10+0x11
constexpr u64 SceneTargetsVtable1 = 0x53b8480ull; // Secondary vtable written at sub_22c1050+0x1e / dtor 0x22c2e10+0x1b
std::mutex effects_objects_mutex{};
std::array<std::atomic<u64>, MaxEffectObjects> effects_objects{};
std::atomic<std::size_t> effects_object_count{0};
struct HotCode {
    int effect;              ///< BbSettings::Effects index
    u64 offset;
    std::array<u8, 12> patch; /// the community patch's bytes
    std::size_t size;
    bool patch_when_on = false; /// the patch enables the effect (SSR), else disables it
    bool data = false;          /// a constant in the game's data, not code
    std::array<u8, 12> original{};
    bool ready = false;
    int applied = -1;
};
/// Hot-patched code sites kept in sync with BbSettings::effects[] even when BB_GX_MODULES=none.
/// Screen-Space Reflections (effect 6) is now a 100% native Vulkan 1.3 Compute Hi-Z pass
/// (`Vulkan::NativeSsr`) with zero PS4 binary patches in eboot.bin.
std::array<HotCode, 3> hot_code = {{
    {0, 0x229faa8, {0xc7, 0x83, 0xac, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90, 0x90}, 12},
    {1, 0x21d7bbc, {0xe9, 0xdf, 0x00, 0x00, 0x00, 0x90}, 6},
    {7, 0x21d72f0, {0x31, 0xf6, 0x0f, 0x1f, 0x40, 0x00}, 6}, // "Disable Bloom"
}};
struct HotFlag {
    int effect;
    std::uint32_t offset;
};
constexpr std::array<HotFlag, 6> hot_flags = {{
    {2, 0x2969}, // Motion Blur velocity mask
    {3, 0x2968}, // SSAO
    {4, 0x296a}, // In-game AA (FXAA)
    {5, 0x296e}, // Dynamic Shadows (local point/spot shadows)
    {7, 0x296b}, // Light Shafts / God Rays pass
    {7, 0x2979}, // Glow / Bloom pre-pass (PointSampleColor1 + Sample13WeightforGlow)
}};

/// Writes `size` bytes of code from the last to the first (the first byte, an opcode, is the
/// one that makes the new code reachable).
void WriteHotCode(u64 address, const u8* bytes, std::size_t size, bool data) {
    if (data) {
        // A constant: its page keeps the protection it has (read-only data, or read+exec when inside
        // Segment 0 [ImageBase, ImageBase + 0x50da000) of boot.bin / boot-linked.bin) after the write.
        int prot = (address >= ImageBase && address < ImageBase + 0x50da000ULL)
                       ? Core::GuestCodeProtection()
                       : PROT_READ;
        if (FILE* maps = std::fopen("/proc/self/maps", "r")) {
            char line[512];
            while (std::fgets(line, sizeof(line), maps)) {
                unsigned long long lo = 0, hi = 0;
                char perms[8] = {};
                if (std::sscanf(line, "%llx-%llx %7s", &lo, &hi, perms) == 3 && address >= lo && address < hi) {
                    prot = (perms[0] == 'r' ? PROT_READ : 0) | (perms[1] == 'w' ? PROT_WRITE : 0) |
                           (perms[2] == 'x' ? PROT_EXEC : 0);
                    break;
                }
            }
            std::fclose(maps);
        }
        const long page_size = sysconf(_SC_PAGESIZE);
        void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
        const std::size_t span = (address + size) - reinterpret_cast<u64>(page);
        mprotect(page, span, prot | PROT_WRITE);
        std::memcpy(reinterpret_cast<void*>(address), bytes, size);
        mprotect(page, span, prot);
        return;
    }
    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
    const std::size_t span = (address + size) - reinterpret_cast<u64>(page);
    mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
    auto* p = reinterpret_cast<u8*>(address);
    for (std::size_t i = size; i-- > 1;) {
        __atomic_store_n(p + i, bytes[i], __ATOMIC_SEQ_CST);
    }
    __atomic_store_n(p, bytes[0], __ATOMIC_SEQ_CST);
    mprotect(page, span, Core::GuestCodeProtection());
}

// (counted below)
std::atomic<bool> hot_effects_installed{false};
std::atomic<bool> asm_model_lod_site_ready{false};
std::atomic<bool> menu_lod_clamp_active{true};

// AdhocSprjAsmModelDrawItem (0x1d181c0) reads global model_lod [0x5587d20] at 0x1d1875f.
// Assembled player/hunter parts with FaceGen faces/bare forearms break at distant LOD 2, so
// clamp positive model_lod (> 0) to 0 at this site while keeping world/enemy LOD 1..2 intact.
constexpr u64 AsmModelLodReadOff = 0x1d1875f;
constexpr std::array<u8, 6> AsmModelLodReadOrig = {0x8b, 0x05, 0xbb, 0xf5, 0x86, 0x03};
constexpr std::array<u8, 6> AsmModelLodReadZero = {0x31, 0xc0, 0x90, 0x90, 0x90, 0x90};

void ApplyHotEffectsLocked(bool force, u64 fresh = 0) {
    auto& settings = BbSettings::Get();
    // Live Model Detail (LOD) bias: static .bss int32_t at ImageBase + 0x5587d20 (range -2..2),
    // read by all 5 FLVER LOD selectors (0x1d1875f/0x1d217a7/0x1d2487e/0x1d43040/0x1d6fc09).
    // Note: static ELF segments under ImageBase are not tracked by runtime_memory_is_mapped().
    if (hot_effects_installed.load(std::memory_order_acquire)) {
        const std::int32_t want_lod = std::clamp(settings.model_lod.load(std::memory_order_relaxed), -2, 2);
        const std::int32_t eff_lod =
            menu_lod_clamp_active.load(std::memory_order_relaxed) ? std::min(want_lod, 0) : want_lod;
        auto* lod_ptr = reinterpret_cast<std::int32_t*>(ImageBase + 0x5587d20);
        __atomic_store_n(lod_ptr, eff_lod, __ATOMIC_RELAXED);
        if (asm_model_lod_site_ready.load(std::memory_order_acquire)) {
            static int asm_lod_clamped = -1;
            const int want_clamp = (want_lod > 0) ? 1 : 0;
            if (force || asm_lod_clamped != want_clamp) {
                asm_lod_clamped = want_clamp;
                WriteHotCode(ImageBase + AsmModelLodReadOff,
                             want_clamp ? AsmModelLodReadZero.data() : AsmModelLodReadOrig.data(),
                             AsmModelLodReadOrig.size(), false);
            }
        }
    }
    // V5.1: Chromatic Aberration (0x229e990 + 0x21d5f80), DoF (0x21d5f80), and Bloom (0x21d5f80)
    // read BbSettings::Get().effects[...] natively in C++20. We also keep the mid-function
    // boot.bin patches synced (>4 KB past function entry trampolines) so live toggling works
    // identically even when 04_SceneRenderer or 06_DeferredLightingAndAO is disabled via BB_GX_MODULES.
    for (auto& code : hot_code) {
        if (!code.ready) {
            continue;
        }
        const int want = settings.effects[code.effect].load(std::memory_order_relaxed) ? 1 : 0;
        if (!force && code.applied == want) {
            continue;
        }
        code.applied = want;
        const bool use_patch = (want != 0) == code.patch_when_on;
        WriteHotCode(ImageBase + code.offset, use_patch ? code.patch.data() : code.original.data(), code.size,
                     code.data);
    }
    const std::size_t count = std::min(effects_object_count.load(std::memory_order_acquire), MaxEffectObjects);
    std::size_t live_objects = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const u64 object = effects_objects[i].load(std::memory_order_relaxed);
        if (object == 0) {
            continue;
        }
        const bool is_fresh = object == fresh; // just built: certainly an options object
        // Strict live-object identity check (defense-in-depth alongside the destructor hook at
        // 0x22c2e10): every live SceneTargets object has exact dual vtables at +0x00 and +0x08
        // (ImageBase + 0x53b8450 / 0x53b8480) and boolean (0/1) switches across +0x2968..+0x2979.
        // If the game ever freed & reused the chunk (e.g. for particle nodes in GFX heap), the
        // vtables no longer match and we immediately prune the slot without writing a single byte.
        if (!runtime_memory_is_mapped(object, 0x29a0)) {
            if (!is_fresh) {
                effects_objects[i].store(0, std::memory_order_release);
            }
            continue;
        }
        const u64 vt0 = *reinterpret_cast<const u64*>(object + 0x00);
        const u64 vt1 = *reinterpret_cast<const u64*>(object + 0x08);
        if (vt0 != ImageBase + SceneTargetsVtable0 || vt1 != ImageBase + SceneTargetsVtable1) {
            if (!is_fresh) {
                effects_objects[i].store(0, std::memory_order_release);
            }
            continue;
        }
        u8 block[0x20]{};
        std::memcpy(block, reinterpret_cast<const void*>(object + 0x2960), sizeof(block));
        if (!is_fresh) {
            bool switches_bool = true;
            for (int b = 0x08; b <= 0x19; ++b) {
                switches_bool &= (block[b] <= 1);
            }
            if (!switches_bool) {
                continue;
            }
        }
        ++live_objects;
        const u64 obj_ctx_flags =
            !is_fresh ? *reinterpret_cast<const u64*>(object + 0x48) : 0ull;
        const bool is_offscreen_studio =
            !is_fresh && BbPortraitRemaster::IsStudioProfileSceneTargets(object);
        (void)obj_ctx_flags;
        for (const auto& flag : hot_flags) {
            int want = 0;
            if (flag.effect == 3) {
                want = BbSettings::EffectiveAoMode() > 0 ? 1 : 0;
            } else if (flag.effect == 4) {
                want = BbSettings::GuestGameAaWanted() ? 1 : 0;
            } else if (flag.effect == 5) {
                want = BbSettings::EffectiveDynamicShadowsMode() > 0 ? 1 : 0;
            } else if (flag.effect == 7 && flag.offset == 0x2979u) {
                // Under Native Vulkan PostFX, skip FromSoftware's post-Yebis GXGlowFilter
                // (`sub_e5bb70`) so toggling Bloom drives only NativePostFX HDR Bloom with zero
                // double-bloom passes. Re-enables automatically when NativePostFX is turned Off.
                want = (settings.effects[7].load(std::memory_order_relaxed) &&
                        !BbSettings::NativePostFxActive())
                           ? 1
                           : 0;
            } else {
                want = settings.effects[flag.effect].load(std::memory_order_relaxed) ? 1 : 0;
            }
            if (is_offscreen_studio &&
                (flag.effect == 3 || flag.effect == 4 || flag.effect == 5)) {
                // Keep Load Game portrait studio SSAO (3), FXAA (4), and Dynamic Shadows (5)
                // always enabled regardless of gameplay effect toggles. Character Creation and
                // Status views intentionally reflect the player's live Graphics settings.
                want = 1;
            }
            if (flag.effect == 2 && want == 0) {
                // Keep Bloodborne's lightweight Pass 0x2e object-velocity pass (+0x2969) active
                // whenever temporal upscaling or Frame Generation is active so skinned characters,
                // cloth, and weapons have exact per-pixel motion vectors even when visual Motion
                // Blur (`settings.effects[2]`) is turned Off in Effects.
                const bool smaa_t2x_on =
                    (settings.upscaler.load(std::memory_order_relaxed) == BbSettings::UpscalerOff) &&
                    (settings.aa_mode.load(std::memory_order_relaxed) == BbSettings::AaSmaaT2x);
                if (BbSettings::EffectiveUpscaler() != BbSettings::UpscalerOff ||
                    BbSettings::EffectiveFrameGen() != BbSettings::FrameGenOff || smaa_t2x_on) {
                    want = 1;
                }
            }
            if (flag.effect == 3 && !is_fresh) {
                // Menus and auxiliary contexts can deliberately have no SSAO target.
                // Preserve that restriction instead of overriding the game's safety flag.
                // Note: when is_fresh is true (at 0x22c254c inside sub_22c1050), sub_22c39f0 has
                // not run yet to allocate +0x10d0; keep want as the setting so sub_22c39f0 preserves
                // it on main scene views and zeroes +0x2968 on non-SSAO views.
                want = BbEffectFlags::SsaoEnabled(
                    {reinterpret_cast<const u8*>(object), 0x29a0}, want != 0);
            }
            auto* byte = reinterpret_cast<volatile u8*>(object + flag.offset);
            if (force || *byte != want) {
                __atomic_store_n(const_cast<u8*>(byte), u8(want), __ATOMIC_RELAXED);
            }
        }
    }
    static const bool verbose_hooks = [] {
        const char* e = std::getenv("BB_VERBOSE_STATS");
        return e && e[0] == '1';
    }();
    static std::atomic<int> told{0};
    if (verbose_hooks && force && told.fetch_add(1) < 8) {
        std::printf("Guest hooks: game effects written to %zu of %zu options objects (the rest are gone)\n",
                    live_objects, count);
    }
}

void ApplyHotEffects(bool force, u64 fresh = 0) {
    std::scoped_lock lock{effects_objects_mutex};
    ApplyHotEffectsLocked(force, fresh);
}

/// The renderer options object is built (rbx at the constructor's tail): its switches follow the
/// settings from the start.
void PS4_SYSV_ABI EffectsConstructed(u64 object) {
    std::scoped_lock lock{effects_objects_mutex};
    const std::size_t known = std::min(effects_object_count.load(std::memory_order_acquire), MaxEffectObjects);
    std::size_t free_slot = MaxEffectObjects;
    bool seen = false;
    for (std::size_t i = 0; i < known; ++i) {
        const u64 cur = effects_objects[i].load(std::memory_order_relaxed);
        if (cur == object) {
            seen = true;
            break;
        }
        if (cur == 0 && free_slot == MaxEffectObjects) {
            free_slot = i;
        }
    }
    if (!seen) {
        if (free_slot < MaxEffectObjects) {
            effects_objects[free_slot].store(object, std::memory_order_release);
        } else if (known < MaxEffectObjects) {
            effects_objects[known].store(object, std::memory_order_release);
            effects_object_count.store(known + 1, std::memory_order_release);
        }
        static const bool verbose_hooks = [] {
            const char* e = std::getenv("BB_VERBOSE_STATS");
            return e && e[0] == '1';
        }();
        static std::atomic<int> told{0};
        if (verbose_hooks && told.fetch_add(1) < 3) {
            std::printf("Guest hooks: renderer options at %#llx (the game builds several; game effects "
                        "follow the settings in each)\n", static_cast<unsigned long long>(object));
        }
    }
    ApplyHotEffectsLocked(true, object);
}

/// Non-deleting destructor of SceneTargets (`0x22c2e10`): unregisters `object` immediately before
/// its heap memory can be freed and reused by other GFX subsystems (such as particle nodes).
void PS4_SYSV_ABI EffectsDestroyed(u64 object) {
    if (!object) {
        return;
    }
    std::scoped_lock lock{effects_objects_mutex};
    const std::size_t known = std::min(effects_object_count.load(std::memory_order_acquire), MaxEffectObjects);
    for (std::size_t i = 0; i < known; ++i) {
        if (effects_objects[i].load(std::memory_order_relaxed) == object) {
            effects_objects[i].store(0, std::memory_order_release);
        }
    }
}

bool InstallHotEffects() {
    if (const char* env = std::getenv("BB_HOT_EFFECTS"); env && env[0] == '0') {
        return false;
    }
    constexpr u64 offset = 0x22c254c;
    static constexpr std::array<u8, 11> tail = {0x48, 0xc7, 0x83, 0x77, 0x29, 0x00,
                                                0x00, 0x00, 0x00, 0x00, 0x00};
    const u64 address = ImageBase + offset;
    if (std::memcmp(reinterpret_cast<const void*>(address), tail.data(), tail.size())) {
        return false; // another game version, or the patches changed it
    }
    // The code effects: the game's own bytes, taken before anything is written.
    for (auto& code : hot_code) {
        const u8* at = reinterpret_cast<const u8*>(ImageBase + code.offset);
        if (std::memcmp(at, code.patch.data(), code.size) == 0) {
            continue; // the startup patch is in (or the bytes are the same): left as it is
        }
        std::memcpy(code.original.data(), at, code.size);
        code.ready = true;
    }
    Emitter e;
    e.SaveVolatile();
    e.Bytes({0x48, 0x89, 0xdf});                           // mov rdi, rbx
    e.CallAbs(reinterpret_cast<const void*>(&EffectsConstructed));
    e.RestoreVolatile();
    for (const u8 b : tail) {
        e.Bytes({b});                                      // the instruction the jump covers
    }
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00});         // jmp [rip]
    e.U64(address + tail.size());
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe9, rel);
    // Hook SceneTargets destructor (0x22c2e10: push rbp; mov rbp, rsp; push r14) so destroyed
    // objects are unregistered immediately before their GFX heap chunk is freed & reused.
    {
        constexpr u64 dtor_offset = 0x22c2e10;
        static constexpr std::array<u8, 6> dtor_head = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56};
        const u64 dtor_addr = ImageBase + dtor_offset;
        if (std::memcmp(reinterpret_cast<const void*>(dtor_addr), dtor_head.data(),
                        dtor_head.size()) == 0) {
            Emitter de;
            de.SaveVolatile();
            // rdi already holds `this` (SceneTargets*)
            de.CallAbs(reinterpret_cast<const void*>(&EffectsDestroyed));
            de.RestoreVolatile();
            for (const u8 b : dtor_head) {
                de.Bytes({b});
            }
            de.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
            de.U64(dtor_addr + dtor_head.size());
            const u64 dtor_stub = PlaceStub(de);
            std::uint32_t dtor_rel = 0;
            if (dtor_stub && Rel32To(dtor_addr + 5, dtor_stub, dtor_rel)) {
                WriteJumpOverTrap(dtor_addr, 0xe9, dtor_rel);
            }
        }
    }
    // Prevent sub_1d41d60's per-frame scene tick (0x1d41da6: mov [ImageBase+0x5587d20], eax) from
    // overwriting our live Model Detail (LOD) bias back to 0 every frame.
    {
        static constexpr std::array<u8, 6> lod_store_orig = {0x89, 0x05, 0x74, 0x5f, 0x84, 0x03};
        static constexpr std::array<u8, 6> lod_store_nop = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
        if (std::memcmp(reinterpret_cast<const void*>(ImageBase + 0x1d41da6), lod_store_orig.data(),
                        lod_store_orig.size()) == 0) {
            WriteHotCode(ImageBase + 0x1d41da6, lod_store_nop.data(), lod_store_nop.size(), false);
        }
        if (std::memcmp(reinterpret_cast<const void*>(ImageBase + AsmModelLodReadOff),
                        AsmModelLodReadOrig.data(), AsmModelLodReadOrig.size()) == 0) {
            asm_model_lod_site_ready.store(true, std::memory_order_release);
        }
    }
    hot_effects_installed.store(true, std::memory_order_release);
    for (auto& code : hot_code) {
        if (code.ready) {
            code.applied = -1;
        }
    }
    ApplyHotEffects(true); // the code effects before the game runs
    return true;
}

/// The render job pool (found in a hang of Laurence's cinematic, 2026-10-16). Six slots, a queue at
/// 0x1056920 (take a free slot, sleeping until one is free) and 0x1056990 (give it back); the one
/// caller of both is the job runner's step at 0x1067f60: take a slot, check the job's resource
/// (0x2165150), run it, give the slot back. Its two error exits (the resource is not in the state
/// asked for; the run fails) leave through 0x1068092 returning 1 with the slot still held in
/// [runner + 0x120], and the next call takes another one: each failed job loses a slot for good.
/// After six, every thread that needs a slot sleeps for ever (the main thread and Havok's five
/// workers polled the same empty pool in the dump; six runners held its six slots). The exit now
/// gives the held slot back before it returns. BB_JOB_SLOT_FIX=0: as the game has it.
std::atomic<u64> job_slots_released{0};

u64 JobProbeWord(u64 address) {
    u64 value = 0;
    if (address && runtime_memory_is_mapped(address, sizeof(value))) {
        std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    } else if (address) {
        // Stack locals and image vtables are outside the direct-memory map. Read them safely
        // through the kernel; returning zero for those hid the failed request's size/function.
        iovec local{&value, sizeof(value)}, remote{reinterpret_cast<void*>(address), sizeof(value)};
        if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != ssize_t(sizeof(value))) {
            value = 0;
        }
    }
    return value;
}

void JobProbeObject(const char* name, u64 address) {
    std::printf("Job allocation: %s=%#llx", name, static_cast<unsigned long long>(address));
    if (address) {
        for (u64 off = 0; off < 0xe0; off += 8) {
            std::printf(" +%02llx=%#llx", static_cast<unsigned long long>(off),
                        static_cast<unsigned long long>(JobProbeWord(address + off)));
        }
    }
    std::printf("\n");
}

void JobProbeRangeHeap(u64 heap) {
    if (!heap || !runtime_memory_is_mapped(heap, 0xe0)) return;
    const u64 sentinel = heap + 0x68;
    u64 node = JobProbeWord(heap + 0x88), free_bytes = 0, largest = 0;
    unsigned blocks = 0;
    for (; node && node != sentinel && blocks < 8192; ++blocks) {
        if (!runtime_memory_is_mapped(node, 0x30)) return;
        const u64 begin = JobProbeWord(node + 8);
        const u64 end = JobProbeWord(JobProbeWord(node + 0x18) + 8);
        if (end < begin || end - begin > (1ull << 36)) return;
        free_bytes += end - begin;
        largest = std::max(largest, end - begin);
        node = JobProbeWord(node + 0x20);
    }
    if (node == sentinel) {
        std::printf("Job allocation: range heap=%#llx live=%llu reported_free=%llu free=%llu "
                    "largest=%llu free_blocks=%u\n", static_cast<unsigned long long>(heap),
                    static_cast<unsigned long long>(JobProbeWord(heap + 0xc8)),
                    static_cast<unsigned long long>(JobProbeWord(heap + 0xd0)),
                    static_cast<unsigned long long>(free_bytes),
                    static_cast<unsigned long long>(largest), blocks);
    }
}

// Error 9 in 0x2169c30 comes from allocation, not its preceding state check (error 8).
// Observe only failed retries/growth, preserving every guest register and flag.
void PS4_SYSV_ABI JobAllocationFailure(u64 tag, const Core::GuestRegisterSnapshot* r) {
    if (tag == 0 ? r->rcx != 0 : r->r14 != 0) return;
    static std::atomic<u64> failures{0};
    const u64 n = failures.fetch_add(1) + 1;
    if (n > 3 && (n & (n - 1)) != 0) return;
    const u64 allocator = tag == 0 ? r->r12 : JobProbeWord(r->rbx);
    const u64 bytes = tag == 0 ? (JobProbeWord(r->rbp - 0x54) & 0xffffffff)
                              : ((tag == 1 ? r->r15 : JobProbeWord(r->rbx + 0x18) & 0xffffffff) * 24 + 8);
    std::printf("Job allocation: %llu failures, %s bytes=%llu allocator=%#llx "
                "allocate_fn=+%#llx\n", static_cast<unsigned long long>(n),
                tag == 0 ? "resource buffer" : "tracking block",
                static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(allocator),
                static_cast<unsigned long long>(JobProbeWord(JobProbeWord(allocator) +
                                                             (tag == 0 ? 0x18 : 0x58)) - ImageBase));
    JobProbeObject("allocator", allocator);
    JobProbeObject("allocator+8 target", JobProbeWord(allocator + 8));
    JobProbeRangeHeap(JobProbeWord(allocator + 8));
    JobProbeObject("tracking", r->rbx);
}

bool InstallJobAllocationProbe() {
    constexpr std::array<u8, 8> buffer_fail{0xb8, 9, 0, 0, 0, 0x48, 0x85, 0xc9};
    constexpr std::array<u8, 8> tracking_fail{0xb8, 9, 0, 0, 0, 0x4d, 0x85, 0xf6};
    bool ok = Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x26d0dac),
                                         buffer_fail, 0, JobAllocationFailure);
    ok &= Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x26d0e82),
                                     tracking_fail, 1, JobAllocationFailure);
    ok &= Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x26d0ebb),
                                     tracking_fail, 2, JobAllocationFailure);
    return ok;
}

// The resource cache used by 0x26d0d30 has its own backing allocation, independent of the
// graphics-heap budget patches. At high frame rates its 160 MiB range heap fills before the
// cinematic's geometry is prepared; failed 20-40 KiB allocations then leave missing SRTs.
// 320 MiB still failed on 4 MiB requests in the same load; 512 MiB survived that peak and
// returned to a few hundred live ranges with most of the cache free after streaming finished.
// Taken from the game's own allocator (2026-10-17) the larger backing starved the memory areas
// load into: after a trip to the Hunter's Dream and back, map pieces (walls, the city below,
// distant buildings) were missing. Now the game allocates its 160 MiB as always and the cache
// gets the port's direct memory past the game's size instead (runtime_extra_direct_map,
// BB_DMEM_EXTRA_MB): right after the allocation, its result and the size the range heap is
// set up with are replaced. BB_RENDER_RESOURCE_CACHE_MB=160: the game's cache as it is.
extern "C" int runtime_extra_direct_map(uint64_t size, uint64_t alignment, void** out);
void PS4_SYSV_ABI ResourceCacheBacking(u64, const Core::GuestRegisterSnapshot* r) {
    constexpr u64 native_min_bytes = 160ull << 20;
    constexpr u64 native_max_bytes = 416ull << 20;
    const u64 cur_bytes = JobProbeWord(r->r14 + 0x54) & 0xffffffffu;
    if (cur_bytes < native_min_bytes || cur_bytes > native_max_bytes || !r->rax) return;
    static const std::uint32_t requested_bytes = [] {
        const char* env = std::getenv("BB_RENDER_RESOURCE_CACHE_MB");
        const long mb = env ? std::strtol(env, nullptr, 10) : 1024;
        return std::uint32_t(std::clamp(mb, 160l, 1024l)) << 20;
    }();
    std::uint32_t bytes = requested_bytes;
    if (bytes <= cur_bytes) return;
    void* block = nullptr;
    int error = runtime_extra_direct_map(bytes, 64ull << 10, &block);
    if ((error || !block) && bytes > (512u << 20)) {
        bytes = 512u << 20;
        block = nullptr;
        error = runtime_extra_direct_map(bytes, 64ull << 10, &block);
    }
    if (error || !block) {
        std::printf("Render resource cache: no port memory for %u MiB (error %#x): the game's "
                    "%u MiB\n", bytes >> 20, unsigned(error), unsigned(cur_bytes >> 20));
        return;
    }
    // The creation record can be a stack object: not necessarily in the runtime's map.
    std::memcpy(reinterpret_cast<void*>(r->r14 + 0x54), &bytes, sizeof(bytes));
    const_cast<Core::GuestRegisterSnapshot*>(r)->rax = reinterpret_cast<u64>(block);
    std::printf("Render resource cache: %u MiB in the port's memory at %p (the game's %u MiB "
                "stays allocated)\n", bytes >> 20, block, unsigned(cur_bytes >> 20));
}

bool InstallResourceCacheSize() {
    // mov rcx, rbx; mov [rcx + 0x10], rax: right after the allocator's Allocate(size, 16) returns.
    constexpr std::array<u8, 7> code{0x48, 0x89, 0xd9, 0x48, 0x89, 0x41, 0x10};
    return Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x216b21d), code,
                                      0, ResourceCacheBacking);
}

void PS4_SYSV_ABI JobSlotFix(u64 runner, u64 queue, std::uint32_t result,
                            std::uint32_t error) {
    if (result != 1) {
        return;
    }
    u64& held = *reinterpret_cast<u64*>(runner + 0x120);
    const u64 item = held;
    if (!item) {
        return;
    }
    using GiveBack = void(PS4_SYSV_ABI*)(u64 queue, u64 item);
    reinterpret_cast<GiveBack>(ImageBase + 0x1056990)(queue, item);
    held = 0;
    const u64 n = job_slots_released.fetch_add(1) + 1;
    if (n <= 5 || (n & (n - 1)) == 0) {
        const u64 job = *reinterpret_cast<const u64*>(runner + 0x118);
        const u64 resource = job ? *reinterpret_cast<const u64*>(job + 0x40) : 0;
        std::uint32_t state = 0;
        if (resource && runtime_memory_is_mapped(resource + 0x38, sizeof(state))) {
            std::memcpy(&state, reinterpret_cast<const void*>(resource + 0x38), sizeof(state));
        }
        std::printf("Guest hooks: a failed render job gave its slot back (%llu so far); "
                    "error=%u runner=%#llx resource=%#llx state[38..3b]=%08x\n",
                    static_cast<unsigned long long>(n), error,
                    static_cast<unsigned long long>(runner),
                    static_cast<unsigned long long>(resource), state);
    }
}

/// The runner is destroyed or reset (0x106798a, 0x1067a5c: `mov qword [rbx + 0x120], 0`) with a slot
/// still held (a job cancelled in the middle): the slot goes back first. The pool is the global the
/// game's own 0x1057350 returns.
void PS4_SYSV_ABI JobSlotDrop(u64 runner) {
    u64& held = *reinterpret_cast<u64*>(runner + 0x120);
    const u64 item = held;
    if (!item) {
        return;
    }
    const u64 queue = *reinterpret_cast<const u64*>(ImageBase + 0x54b8788);
    if (!queue) {
        return;
    }
    using GiveBack = void(PS4_SYSV_ABI*)(u64 queue, u64 item);
    reinterpret_cast<GiveBack>(ImageBase + 0x1056990)(queue, item);
    held = 0;
    const u64 n = job_slots_released.fetch_add(1) + 1;
    if (n <= 5 || (n & (n - 1)) == 0) {
        std::printf("Guest hooks: a render job destroyed with its slot gave it back (%llu so far)\n",
                    static_cast<unsigned long long>(n));
    }
}

bool InstallJobSlotDropHook(u64 offset) {
    // mov qword [rbx + 0x120], 0
    static constexpr std::array<u8, 11> code = {0x48, 0xc7, 0x83, 0x20, 0x01, 0x00,
                                                0x00, 0x00, 0x00, 0x00, 0x00};
    const u64 address = ImageBase + offset;
    if (std::memcmp(reinterpret_cast<const void*>(address), code.data(), code.size())) {
        return false;
    }
    Emitter e;
    e.SaveVolatile();
    e.Bytes({0x48, 0x89, 0xdf});                   // mov rdi, rbx (the runner)
    e.CallAbs(reinterpret_cast<const void*>(&JobSlotDrop));
    e.RestoreVolatile();
    for (const u8 b : code) {
        e.Bytes({b});
    }
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(address + code.size());
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

bool InstallJobSlotFix() {
    if (const char* env = std::getenv("BB_JOB_SLOT_FIX"); env && env[0] == '0') {
        return false;
    }
    constexpr u64 offset = 0x1068092;
    // mov rax, [rbx]; cmp rax, [rbp-0x30]: the stack check every exit of that function ends in.
    static constexpr std::array<u8, 7> code = {0x48, 0x8b, 0x03, 0x48, 0x3b, 0x45, 0xd0};
    const u64 address = ImageBase + offset;
    if (std::memcmp(reinterpret_cast<const void*>(address), code.data(), code.size())) {
        return false;
    }
    Emitter e;
    e.SaveVolatile();
    e.Bytes({0x4c, 0x89, 0xf7});                   // mov rdi, r14 (the runner)
    // SaveVolatile uses r12 for its stack anchor; the game's r12 (the pool) is
    // saved at [r12]. Passing the anchor itself silently loses the slot:
    // GiveBack finds no matching item, then JobSlotFix clears the held pointer.
    e.Bytes({0x49, 0x8b, 0x34, 0x24});             // mov rsi, [r12] (the saved pool)
    e.Bytes({0x44, 0x89, 0xfa});                   // mov edx, r15d (the result)
    e.Bytes({0x89, 0xc1});                         // mov ecx, eax (the original error)
    e.CallAbs(reinterpret_cast<const void*>(&JobSlotFix));
    e.RestoreVolatile();
    for (const u8 b : code) {
        e.Bytes({b});                              // the two instructions the jump covers
    }
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(address + code.size());
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe9, rel);
    return InstallJobSlotDropHook(0x106798a) & InstallJobSlotDropHook(0x1067a5c) && true;
}

/// Yebis's blur-kernel sample parameters (GPUTexUtil_GetRecursiveSampleParameters, 0xbbc3e0): its
/// first argument, the base sample count, must be at least 3 (an assertion the retail build has
/// compiled out). At >30 FPS, FromSoftware's integer GParam lerp bug truncated `NumBaseSamples = 3`
/// down to `2` during 0.5 s zone blends; `InstallGParamIntLerpFix()` fixes the root cause, while
/// this clamp stays as defense-in-depth for modded data or `BB_GPARAM_LERP_FIX=0`.
/// BB_KERNEL_CLAMP=0: not installed.
bool InstallKernelSampleClamp() {
    if (const char* env = std::getenv("BB_KERNEL_CLAMP"); env && env[0] == '0') {
        return false;
    }
    constexpr u64 offset = 0xbbc3e0;
    static constexpr std::array<u8, 6> entry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57}; // push rbp; mov rbp, rsp; push r15
    const u64 address = ImageBase + offset;
    if (std::memcmp(reinterpret_cast<const void*>(address), entry.data(), entry.size())) {
        return false;
    }
    Emitter e;
    e.Bytes({0x83, 0xff, 0x03});                   // cmp edi, 3
    e.Bytes({0x7d, 0x05});                         // jge over
    e.Bytes({0xbf, 0x03, 0x00, 0x00, 0x00});       // mov edi, 3
    for (const u8 b : entry) {
        e.Bytes({b});                              // the instructions the jump covers
    }
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(address + entry.size());
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// Replaces all 9 integer and packed-RGBA8 GParam `pfnBlend` (vtable + 0x88) handlers with exact
/// identity-preserving equivalents (see `bbport_gparam_lerp_fix.h`), preventing >30 FPS IEEE-754
/// float32 truncation (`3 -> 2`) on Research Hall ColorGrading LUT IDs, MotionBlur NumBaseSamples,
/// and all other integer GParam fields across the game.
/// BB_GPARAM_LERP_FIX=0: not installed.
int InstallGParamIntLerpFix() {
    if (const char* env = std::getenv("BB_GPARAM_LERP_FIX"); env && env[0] == '0') {
        return 0;
    }
    int installed = 0;
    for (const auto& entry : BbGParamLerpFix::HookTable()) {
        const u64 address = ImageBase + entry.offset;
        if (std::memcmp(reinterpret_cast<const void*>(address),
                        BbGParamLerpFix::ExpectedEntry.data(),
                        BbGParamLerpFix::ExpectedEntry.size()) != 0) {
            continue;
        }
        Emitter e;
        e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
        e.U64(reinterpret_cast<u64>(entry.target));
        const u64 stub = PlaceStub(e);
        std::uint32_t rel = 0;
        if (!stub || !Rel32To(address + 5, stub, rel)) {
            continue;
        }
        WriteJumpOverTrap(address, 0xe9, rel);
        ++installed;
    }
    return installed;
}


/// The GX swap-chain's per-frame render command (#162): its 16-byte node comes from a per-frame
/// bump allocator that returns null once the frame's heap is used up; the game writes through it
/// unchecked (`mov [r12 + 8], r13` at 0x2199310, then posts it to the render thread): a guest
/// fault at address 8. Without a node the post is skipped and the pending flag (this + 0x3ab)
/// stays set, so the command goes out with the next frame.
constexpr u64 GxNodeSite = 0x2199310;
constexpr u64 GxNodeSkip = 0x219934e; // past the post and the flag's clear
constexpr unsigned char GxNodeCode[9] = {0x4d, 0x89, 0x6c, 0x24, 0x08,  // mov [r12 + 8], r13
                                         0x49, 0x8b, 0x87, 0xb0};        // mov rax, [r15 + 0xb0]
std::atomic<u64> gx_node_skip_trap{0}; ///< the stub's int3 for a null node (OnTrap)

bool InstallGxNodeGuard() {
    const u64 address = ImageBase + GxNodeSite;
    if (std::memcmp(reinterpret_cast<const void*>(address), GxNodeCode, sizeof(GxNodeCode))) {
        return false;
    }
    Emitter e;
    e.Bytes({0x4d, 0x85, 0xe4});                   // test r12, r12
    e.Bytes({0x74, 0x13});                         // jz null (past the next 19 bytes)
    e.Bytes({0x4d, 0x89, 0x6c, 0x24, 0x08});       // mov [r12 + 8], r13
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(address + 5);
    const std::size_t trap_at = e.size;
    e.Bytes({0xcc});                               // null: OnTrap counts it and skips the post
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) return false;
    gx_node_skip_trap.store(stub + trap_at, std::memory_order_release);
    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
    mprotect(page, (address + 5) - reinterpret_cast<u64>(page), PROT_READ | PROT_WRITE | PROT_EXEC);
    reinterpret_cast<u8*>(address)[0] = 0xcc; // OnTrap runs the instruction meanwhile
    mprotect(page, (address + 5) - reinterpret_cast<u64>(page), Core::GuestCodeProtection());
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}


/// BB_RE_ENTRY=0x20f00,0x12ab4c0,... (reverse engineering): functions' entries (`push rbp; mov rbp,
/// rsp` then `push r1x` or `push rbx`) counted, with the float argument xmm0 (min, max, mean) and
/// rsi, every 2 s: how often the game calls them and with which frame time.
/// BB_RE_ADVANCE=1: the same for Scaleform's MovieImpl::Advance (0x20f00, xmm0: the time).
struct EntrySlot {
    u64 offset = 0;
    std::atomic<u64> calls{0};
    std::atomic<std::uint32_t> min_bits{0x7f800000}, max_bits{0};
    std::atomic<u64> last_rsi{0};
    double sum = 0;
};
std::array<EntrySlot, 128> entry_slots;
std::size_t entry_count = 0;
std::atomic<long long> entry_printed{0};

template <int I>
void PS4_SYSV_ABI EntryProbe(u64, u64 rsi, float x) {
    EntrySlot& slot = entry_slots[I];
    slot.calls.fetch_add(1, std::memory_order_relaxed);
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(x);
    if (x < std::bit_cast<float>(slot.min_bits.load())) slot.min_bits.store(bits);
    if (x > std::bit_cast<float>(slot.max_bits.load()) || slot.max_bits.load() == 0) slot.max_bits.store(bits);
    slot.sum += x;
    slot.last_rsi.store(rsi, std::memory_order_relaxed);
    std::atomic<long long>& printed = entry_printed;
    const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch()).count();
    long long last = printed.load();
    if (now - last < 2000 || !printed.compare_exchange_strong(last, now)) return;
    for (std::size_t k = 0; k < entry_count; ++k) {
        EntrySlot& e = entry_slots[k];
        const u64 n = e.calls.exchange(0);
        if (n == 0) continue;
        std::printf("RE entry %#llx: %llu calls in 2 s, xmm0 %.5f..%.5f mean %.5f, rsi %#llx\n",
                    (unsigned long long)e.offset, (unsigned long long)n,
                    n ? std::bit_cast<float>(e.min_bits.load()) : 0.0f, std::bit_cast<float>(e.max_bits.load()),
                    n ? e.sum / double(n) : 0.0, (unsigned long long)e.last_rsi.load());
        e.sum = 0;
        e.min_bits.store(0x7f800000);
        e.max_bits.store(0);
    }
}
template <std::size_t... I>
constexpr std::array<void (PS4_SYSV_ABI*)(u64, u64, float), sizeof...(I)> EntryProbes(std::index_sequence<I...>) {
    return {&EntryProbe<int(I)>...};
}
constexpr auto entry_probes = EntryProbes(std::make_index_sequence<128>{});

bool InstallEntryProbe(u64 offset) {
    if (entry_count == entry_slots.size()) return false;
    const u64 address = ImageBase + offset;
    const u8* code = reinterpret_cast<const u8*>(address);
    // push rbp; mov rbp, rsp; then push r12..r15 (2 bytes) or push rbx (1 byte)
    if (code[0] != 0x55 || code[1] != 0x48 || code[2] != 0x89 || code[3] != 0xe5) return false;
    std::size_t length = 0;
    if (code[4] == 0x41 && code[5] >= 0x54 && code[5] <= 0x57) length = 6;
    else if (code[4] == 0x53) length = 5;
    else return false;
    Emitter e;
    e.SaveVolatile();
    e.SaveXmm(); // xmm0 reaches the probe as its float argument
    e.CallAbs(reinterpret_cast<const void*>(entry_probes[entry_count]));
    e.RestoreXmm();
    e.RestoreVolatile();
    for (std::size_t i = 0; i < length; ++i) e.Bytes({code[i]});
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(address + length);
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) return false;
    entry_slots[entry_count++].offset = offset;
    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
    mprotect(page, (address + length) - reinterpret_cast<u64>(page), PROT_READ | PROT_WRITE | PROT_EXEC);
    reinterpret_cast<u8*>(address)[0] = 0xcc;
    for (std::size_t i = 5; i < length; ++i) reinterpret_cast<u8*>(address)[i] = 0xcc;
    mprotect(page, (address + length) - reinterpret_cast<u64>(page), Core::GuestCodeProtection());
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

struct sigaction previous_action {};

void OnTrap(int sig, siginfo_t* info, void* context) {
    auto* g = static_cast<ucontext_t*>(context)->uc_mcontext.gregs;
    const u64 rip = u64(g[REG_RIP]) - 1; // past the int3
    // The GX node guard (#162): its site while the detour goes in, and its null case.
    const bool gx_site = rip == ImageBase + GxNodeSite;
    if (gx_site || (rip != 0 && rip == gx_node_skip_trap.load(std::memory_order_acquire))) {
        if (gx_site && g[REG_R12] != 0) {
            *reinterpret_cast<u64*>(u64(g[REG_R12]) + 8) = u64(g[REG_R13]);
            g[REG_RIP] = greg_t(ImageBase + GxNodeSite + 5);
            return;
        }
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) {
            static const char text[] = "Guest hooks: the GX per-frame command heap was full: a render "
                                       "command waits for the next frame (#162)\n";
            [[maybe_unused]] const auto written = write(STDOUT_FILENO, text, sizeof(text) - 1);
        }
        g[REG_RIP] = greg_t(ImageBase + GxNodeSkip);
        return;
    }
    for (const auto& site : native_sites) {
        if (rip == ImageBase + site.offset) {
            if (const u64 stub = site.stub.load(std::memory_order_acquire)) {
                g[REG_RIP] = greg_t(stub); // the detour is going in: its stub runs the site
                return;
            }
        }
    }
    if (rip == ImageBase + ReleaseCheck) {
        const auto result = static_cast<std::int32_t>(g[REG_RAX] & 0xffffffff);
        BbHeapSites::NoteReleaseCheck(std::uint32_t(result));
        g[REG_RIP] = greg_t(ImageBase + (result < 0 ? 0xbb5fc7 : ReleaseCheck + 2));
        return;
    }
    if (rip == ImageBase + CollectorEntry) {
        const u64 allocator = u64(g[REG_RDI]);
        for (std::size_t i = 0; i < BbStats::range_allocators.size(); ++i) {
            u64 expected = 0;
            if (BbStats::range_allocators[i].load(std::memory_order_relaxed) == allocator ||
                BbStats::range_allocators[i].compare_exchange_strong(expected, allocator)) {
                BbStats::range_live[i].store(*reinterpret_cast<const u64*>(allocator + 0xc8),
                                             std::memory_order_relaxed);
                BbStats::range_bytes[i].store(*reinterpret_cast<const u64*>(allocator + 0xd0),
                                              std::memory_order_relaxed);
                break;
            }
        }
        g[REG_RSP] -= 8; // push rbp
        *reinterpret_cast<u64*>(g[REG_RSP]) = u64(g[REG_RBP]);
        g[REG_RIP] = greg_t(ImageBase + CollectorEntry + 1);
        return;
    }
    for (const u64 site : HeapAllocReturns) {
        if (rip != ImageBase + site) {
            continue;
        }
        const u64 address = u64(g[REG_RAX]);
        const u64 size = *reinterpret_cast<const u64*>(u64(g[REG_RBP]) - 0x50);
        if (address != 0 && size != 0 && size < (u64(1) << 32)) {
            on_range_allocated(address, size);
        }
        g[REG_RBX] = g[REG_RAX];
        g[REG_RIP] = greg_t(ImageBase + site + sizeof(HeapAllocReturnCode));
        return;
    }
    if (rip == ImageBase + AllocReturn) {
        if (const u64 node = u64(g[REG_RAX])) {
            const u64 start = *reinterpret_cast<const u64*>(node + 8);
            const u64 next = *reinterpret_cast<const u64*>(node + 0x18);
            const u64 end = next ? *reinterpret_cast<const u64*>(next + 8) : start;
            if (end > start && end - start < (u64(1) << 32)) {
                on_range_allocated(start, end - start);
            }
        }
        g[REG_RSP] += 0x18;
        g[REG_RIP] = greg_t(ImageBase + AllocReturn + sizeof(AllocReturnCode));
        return;
    }
    for (std::size_t i = 0; i < MemcpySites.size(); ++i) {
        const auto& site = MemcpySites[i];
        if (rip != ImageBase + site.offset) {
            continue;
        }
        hits[i].fetch_add(1, std::memory_order_relaxed);
        // The call, to LoaderCopy instead of the game's memcpy: push the return address, jump.
        const u64 ret = ImageBase + site.offset + 5;
        g[REG_RSP] -= 8;
        *reinterpret_cast<u64*>(g[REG_RSP]) = ret;
        g[REG_RIP] = greg_t(reinterpret_cast<u64>(&LoaderCopy));
        return;
    }
    if (previous_action.sa_flags & SA_SIGINFO) {
        if (previous_action.sa_sigaction) {
            previous_action.sa_sigaction(sig, info, context);
            return;
        }
    } else if (previous_action.sa_handler != SIG_DFL && previous_action.sa_handler != SIG_IGN &&
               previous_action.sa_handler) {
        previous_action.sa_handler(sig);
        return;
    }
    signal(SIGTRAP, SIG_DFL);
    raise(SIGTRAP);
}

bool Patch(u64 address, const unsigned char* expected, std::size_t size) {
    unsigned char bytes[16]{};
    iovec local{bytes, size}, remote{reinterpret_cast<void*>(address), size};
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != ssize_t(size) ||
        std::memcmp(bytes, expected, size) != 0) {
        return false;
    }
    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
    const std::size_t span = (address + size) - reinterpret_cast<u64>(page);
    if (mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return false;
    }
    __atomic_store_n(reinterpret_cast<unsigned char*>(address), static_cast<unsigned char>(0xcc),
                     __ATOMIC_SEQ_CST);
    mprotect(page, span, Core::GuestCodeProtection());
    return true;
}

void PS4_SYSV_ABI FxInitClear(void* context, void* state, void* texture, const float* color) {
    if (gettid() == getpid() && texture && color &&
        runtime_memory_is_mapped(reinterpret_cast<u64>(texture) + 0x10, 11 * sizeof(u32))) {
        std::array<u32, 11> target;
        std::memcpy(target.data(), static_cast<const u8*>(texture) + 0x10, sizeof(target));
        const auto clear = BbFxInit::Plan(target, std::span{color, 4});
        if (clear && runtime_memory_is_mapped(clear->address, clear->bytes) &&
            BbGnm::SubmitFxInitZero(clear->address, clear->bytes)) {
            static const bool verbose_fx = [] {
                const char* e = std::getenv("BB_VERBOSE_STATS");
                return e && e[0] == '1';
            }();
            static u64 count = 0; // main thread only
            if (verbose_fx && (++count <= 3 || (count & (count - 1)) == 0))
                std::printf("FX initialization: %llu targets cleared through private commands "
                            "(%#llx +%u bytes)\n", (unsigned long long)count,
                            (unsigned long long)clear->address, clear->bytes);
            return;
        }
    }
    using NativeClear = void(PS4_SYSV_ABI *)(void*, void*, void*, const float*);
    reinterpret_cast<NativeClear>(ImageBase + 0x2168630)(context, state, texture, color);
}

bool InstallFxInitClear() {
    if (const char* env = std::getenv("BB_FX_INIT_CLEAR"); env && env[0] == '0') return false;
    // Only the three initialization calls in 0xebb960; regular clears retain the game's path.
    constexpr std::array<CallSite, 3> sites{{
        {0xebbc86, {0xe8, 0xa5, 0xc9, 0x2a, 0x01}},
        {0xebbca4, {0xe8, 0x87, 0xc9, 0x2a, 0x01}},
        {0xebbcc2, {0xe8, 0x69, 0xc9, 0x2a, 0x01}},
    }};
    for (const auto& site : sites)
        if (std::memcmp(reinterpret_cast<const void*>(ImageBase + site.offset), site.code, 5))
            return false;
    Emitter e;
    e.JmpAbs(reinterpret_cast<u64>(&FxInitClear));
    const u64 stub = PlaceStub(e);
    if (!stub) return false;
    for (const auto& site : sites) {
        std::uint32_t rel = 0;
        if (!Rel32To(ImageBase + site.offset + 5, stub, rel)) return false;
        WriteJumpOverTrap(ImageBase + site.offset, 0xe8, rel);
    }
    return true;
}

} // namespace Detail

using namespace Detail;


// Main-thread SprjTaskGroup X-Ray profiler (`0x1042a10` in `EZTaskGroupRunner::Execute`):
// Measures every one of Bloodborne's named `FD4TaskGroup` engine phases (`InGameStep`,
// `HavokWorldUpdate_*`, `HavokClothUpdate_*`, `SfxMan`, `ScaleformStep`, `GameSceneDraw`, etc.)
// directly inside `FD4TaskExecutor::RunTask` (`0x103d3b0`) via its empty built-in profiler calls
// `0x103d3e5: call 0x103bd10` and `0x103d43d: call 0x103bd20`. Zero static TLS.
struct alignas(64) MxThreadSlot {
    s32 slot = -1;
    s32 task_slot = -1;
    u64 t0 = 0;
    u64 task_entry_ptr = 0;
    u64 wall_t0_ns = 0;
    u64 cpu_t0_ns = 0;
};
std::array<MxThreadSlot, 32> g_mx_threads{};

inline u64 MxMonotonicNs() noexcept {
#if defined(__linux__)
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return static_cast<u64>(ts.tv_sec) * 1'000'000'000ULL + static_cast<u64>(ts.tv_nsec);
    }
#endif
    return 0ULL;
}

inline u64 MxThreadCpuNs() noexcept {
#if defined(__linux__)
    struct timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
        return static_cast<u64>(ts.tv_sec) * 1'000'000'000ULL + static_cast<u64>(ts.tv_nsec);
    }
#endif
    return 0ULL;
}

constexpr std::size_t MxHashMask = 255;
std::array<std::atomic<u32>, 256> g_mx_hash_id{};
std::array<std::atomic<s32>, 256> g_mx_hash_slot{};
std::atomic_flag g_mx_reg_lock = ATOMIC_FLAG_INIT;

constexpr std::size_t MxTaskHashMask = 511;
std::array<std::atomic<u64>, 512> g_mx_task_key{};
std::array<std::atomic<s32>, 512> g_mx_task_slot{};
std::atomic_flag g_mx_task_lock = ATOMIC_FLAG_INIT;

void CaptureMainTaskGroupNameById(std::size_t slot, u32 group_id) noexcept {
    auto& mx = BbSections::main_xray;
    char* dst = mx.names[slot];
    std::snprintf(dst, BbSections::MainXRay::NameCap, "Grp#%u", group_id);

    auto valid_ptr = [](u64 addr) noexcept -> bool {
        return addr >= 0x100000ULL && addr < 0x0000800000000000ULL;
    };
    // FD4TaskManager* at ImageBase + 0x54b2e30 -> +0x40 TaskRunner* -> [+0x18..+0x20) 0x88-byte entries
    // (+0x00 u32 id, +0x04 char16_t name[66]). Matches 0xf89b60 verbatim.
    const u64 tm_ptr_va = ImageBase + 0x54b2e30ULL;
    if (valid_ptr(tm_ptr_va)) {
        const u64 tm = *reinterpret_cast<const u64*>(tm_ptr_va);
        if (valid_ptr(tm)) {
            const u64 tr = *reinterpret_cast<const u64*>(tm + 0x40ULL);
            if (valid_ptr(tr)) {
                const u64 beg = *reinterpret_cast<const u64*>(tr + 0x18ULL);
                const u64 end = *reinterpret_cast<const u64*>(tr + 0x20ULL);
                if (valid_ptr(beg) && end > beg && (end - beg) <= 0x88ULL * 512ULL) {
                    for (u64 p = beg; p + 0x88ULL <= end; p += 0x88ULL) {
                        if (*reinterpret_cast<const u32*>(p) == group_id) {
                            const auto* w = reinterpret_cast<const u16*>(p + 4ULL);
                            char full[96]{};
                            std::size_t n = 0;
                            for (; n < 64 && w[n] != 0; ++n) {
                                const u16 ch = w[n];
                                full[n] = (ch >= 32 && ch < 127) ? static_cast<char>(ch) : '?';
                            }
                            full[n] = '\0';
                            if (n > 0) {
                                const char* trimmed = full;
                                if (std::strncmp(trimmed, "TaskLineIdx_InGame_", 19) == 0) {
                                    trimmed += 19;
                                } else if (std::strncmp(trimmed, "TaskLineIdx_", 12) == 0) {
                                    trimmed += 12;
                                }
                                std::snprintf(dst, BbSections::MainXRay::NameCap, "%s", trimmed);
                            }
                            break;
                        }
                    }
                }
            }
        }
    }
    mx.name_ready[slot].store(1, std::memory_order_release);
}

s32 FindOrAllocMainGroupSlot(u32 group_id) noexcept {
    if (group_id == 0) {
        return -1;
    }
    std::size_t h = (group_id * 2654435761u) & MxHashMask;
    for (std::size_t probe = 0; probe < 16; ++probe) {
        const std::size_t pos = (h + probe) & MxHashMask;
        const u32 k = g_mx_hash_id[pos].load(std::memory_order_acquire);
        if (k == group_id) {
            return g_mx_hash_slot[pos].load(std::memory_order_relaxed);
        }
        if (k == 0) {
            break;
        }
    }
    // Slow path (first encounter of this group_id, ~76 times total per run).
    while (g_mx_reg_lock.test_and_set(std::memory_order_acquire)) {
    }
    s32 result = -1;
    for (std::size_t probe = 0; probe < 256; ++probe) {
        const std::size_t pos = (h + probe) & MxHashMask;
        const u32 k = g_mx_hash_id[pos].load(std::memory_order_relaxed);
        if (k == group_id) {
            result = g_mx_hash_slot[pos].load(std::memory_order_relaxed);
            break;
        }
        if (k == 0) {
            const u32 idx = BbSections::main_xray.group_count.load(std::memory_order_relaxed);
            if (idx < BbSections::MainXRay::MaxGroups) {
                CaptureMainTaskGroupNameById(idx, group_id);
                BbSections::main_xray.group_count.store(idx + 1, std::memory_order_release);
                g_mx_hash_slot[pos].store(static_cast<s32>(idx), std::memory_order_relaxed);
                g_mx_hash_id[pos].store(group_id, std::memory_order_release);
                result = static_cast<s32>(idx);
            }
            break;
        }
    }
    g_mx_reg_lock.clear(std::memory_order_release);
    return result;
}

s32 FindOrAllocMainTaskSlot(u64 fn_off, s32 group_slot) noexcept {
    if (fn_off == 0) {
        return -1;
    }
    const u64 key = (fn_off << 8) ^ static_cast<u64>(group_slot & 0xFF);
    const u64 nz_key = key ? key : 1ULL;
    const std::size_t h =
        static_cast<std::size_t>((nz_key * 11400714819323198485ULL) >> 55) & MxTaskHashMask;
    for (std::size_t probe = 0; probe < 16; ++probe) {
        const std::size_t pos = (h + probe) & MxTaskHashMask;
        const u64 k = g_mx_task_key[pos].load(std::memory_order_acquire);
        if (k == nz_key) {
            return g_mx_task_slot[pos].load(std::memory_order_relaxed);
        }
        if (k == 0) {
            break;
        }
    }
    while (g_mx_task_lock.test_and_set(std::memory_order_acquire)) {
    }
    s32 result = -1;
    for (std::size_t probe = 0; probe < 512; ++probe) {
        const std::size_t pos = (h + probe) & MxTaskHashMask;
        const u64 k = g_mx_task_key[pos].load(std::memory_order_relaxed);
        if (k == nz_key) {
            result = g_mx_task_slot[pos].load(std::memory_order_relaxed);
            break;
        }
        if (k == 0) {
            const u32 idx = BbSections::main_xray.task_count.load(std::memory_order_relaxed);
            if (idx < BbSections::MainXRay::MaxTasks) {
                BbSections::main_xray.task_fn_off[idx] = fn_off;
                BbSections::main_xray.task_group_slot[idx] = static_cast<std::int16_t>(group_slot);
                BbSections::main_xray.task_count.store(idx + 1, std::memory_order_release);
                g_mx_task_slot[pos].store(static_cast<s32>(idx), std::memory_order_relaxed);
                g_mx_task_key[pos].store(nz_key, std::memory_order_release);
                result = static_cast<s32>(idx);
            }
            break;
        }
    }
    g_mx_task_lock.clear(std::memory_order_release);
    return result;
}

u64 ResolveMainTaskFnOff(u64 task_entry_ptr, u64& out_obj) noexcept {
    auto valid_ptr = [](u64 p) noexcept -> bool {
        return p >= 0x100000ULL && p < 0x0000800000000000ULL;
    };
    out_obj = 0;
    if (!valid_ptr(task_entry_ptr)) {
        return 0;
    }
    u64 fn_va = 0;
    u64 obj = 0;
    const u64 p8 = *reinterpret_cast<const u64*>(task_entry_ptr + 8ULL);
    if (valid_ptr(p8)) {
        obj = p8;
        const u64 vt = *reinterpret_cast<const u64*>(p8);
        if (valid_ptr(vt)) {
            fn_va = *reinterpret_cast<const u64*>(vt + 0x10ULL);
        }
    } else {
        const u64 p0 = *reinterpret_cast<const u64*>(task_entry_ptr);
        if (valid_ptr(p0)) {
            obj = p0;
            const u64 vt = *reinterpret_cast<const u64*>(p0);
            if (valid_ptr(vt)) {
                fn_va = *reinterpret_cast<const u64*>(vt + 0x18ULL);
            }
        }
    }
    if (fn_va == 0) {
        return 0;
    }
    auto to_off = [](u64 va) noexcept -> u64 {
        return (va >= ImageBase && va < ImageBase + 0x6000000ULL) ? (va - ImageBase) : va;
    };
    u64 fn_off = to_off(fn_va);
    // Unwrap SprjTask wrapper chain:
    // 1) `0x20507c0`: `obj = *(obj+0x10); fn = *(*(obj)+0x18)`
    // 2) `0x142de10`: `fn = *(*(obj)+0x20)`
    // 3) `0x142de20` (Itanium PMF delegate):
    //    `obj2 = *(obj+0x18) + *(obj+0x28); pmf = *(obj+0x20);`
    //    `fn = (pmf & 1) ? *(*(obj2) + pmf - 1) : pmf`
    if (fn_off == 0x20507c0ULL && valid_ptr(obj)) {
        const u64 obj2 = *reinterpret_cast<const u64*>(obj + 0x10ULL);
        if (valid_ptr(obj2)) {
            obj = obj2;
            const u64 vt2 = *reinterpret_cast<const u64*>(obj);
            if (valid_ptr(vt2)) {
                fn_off = to_off(*reinterpret_cast<const u64*>(vt2 + 0x18ULL));
            }
        }
    }
    if (fn_off == 0x142de10ULL && valid_ptr(obj)) {
        const u64 vt2 = *reinterpret_cast<const u64*>(obj);
        if (valid_ptr(vt2)) {
            fn_off = to_off(*reinterpret_cast<const u64*>(vt2 + 0x20ULL));
        }
    }
    if (fn_off < 0x6000000ULL && valid_ptr(obj)) {
        static constexpr u8 pmf_sig[7] = {0x48, 0x89, 0xf8, 0x48, 0x8b, 0x78, 0x18};
        const auto* code_ptr = reinterpret_cast<const u8*>(ImageBase + fn_off);
        if (std::memcmp(code_ptr, pmf_sig, sizeof(pmf_sig)) == 0) {
            const u64 raw_obj = *reinterpret_cast<const u64*>(obj + 0x18ULL);
            const u64 pmf = *reinterpret_cast<const u64*>(obj + 0x20ULL);
            const u64 adj = *reinterpret_cast<const u64*>(obj + 0x28ULL);
            const u64 target_obj = raw_obj + adj;
            if (valid_ptr(target_obj)) {
                obj = target_obj;
                if ((pmf & 1ULL) != 0ULL) {
                    const u64 vt3 = *reinterpret_cast<const u64*>(obj);
                    if (valid_ptr(vt3) && pmf < 0x10000ULL) {
                        fn_off = to_off(*reinterpret_cast<const u64*>(vt3 + (pmf - 1ULL)));
                    }
                } else if (pmf != 0ULL) {
                    fn_off = to_off(pmf);
                }
            }
        }
    }
    out_obj = obj;
    return fn_off;
}

void PS4_SYSV_ABI MainTaskGroupBeginHook(u32 group_id, u32 thread_idx, u64 task_entry_ptr) noexcept {
    auto& ts = g_mx_threads[thread_idx & 31u];
    const bool deep = BbSections::main_xray.deep_enabled.load(std::memory_order_relaxed);
    if (!deep && !BbStats::HudTelemetryActive()) [[likely]] {
        ts.slot = -1;
        return;
    }
    const s32 slot = FindOrAllocMainGroupSlot(group_id);
    s32 tslot = -1;
    if (deep && slot >= 0) {
        u64 obj = 0;
        const u64 fn_off = ResolveMainTaskFnOff(task_entry_ptr, obj);
        if (fn_off != 0) {
            // If MoveMapStep::Execute (0x19386e0), record active state index [obj+0xc].
            if (fn_off == 0x19386e0ULL && obj >= 0x100000ULL && obj < 0x0000800000000000ULL) {
                const s32 st = *reinterpret_cast<const s32*>(obj + 0x0cULL);
                BbSections::main_xray.movemap_last_state.store(st, std::memory_order_relaxed);
            }
            tslot = FindOrAllocMainTaskSlot(fn_off, slot);
        }
    }
    ts.slot = slot;
    ts.task_slot = tslot;
    ts.task_entry_ptr = task_entry_ptr;
    if (deep && thread_idx == 0 && slot >= 0) {
        ts.wall_t0_ns = MxMonotonicNs();
        ts.cpu_t0_ns = MxThreadCpuNs();
    } else {
        ts.wall_t0_ns = 0ULL;
        ts.cpu_t0_ns = 0ULL;
    }
    ts.t0 = (slot >= 0) ? __rdtsc() : 0ULL;
}

void PS4_SYSV_ABI MainTaskGroupEndHook(u32 /*group_id*/, u32 thread_idx) noexcept {
    auto& ts = g_mx_threads[thread_idx & 31u];
    const s32 slot = ts.slot;
    const s32 tslot = ts.task_slot;
    if (slot >= 0) {
        const u64 dt = __rdtsc() - ts.t0;
        const u64 entry_ptr = ts.task_entry_ptr;
        const u64 wall_t0 = ts.wall_t0_ns;
        const u64 cpu_t0 = ts.cpu_t0_ns;
        ts.slot = -1;
        ts.task_slot = -1;
        ts.task_entry_ptr = 0;
        ts.wall_t0_ns = 0ULL;
        ts.cpu_t0_ns = 0ULL;
        if (thread_idx == 0 && wall_t0 != 0ULL && cpu_t0 != 0ULL) {
            const u64 wall_t1 = MxMonotonicNs();
            const u64 cpu_t1 = MxThreadCpuNs();
            if (wall_t1 >= wall_t0 && cpu_t1 >= cpu_t0) {
                const u64 dwall = wall_t1 - wall_t0;
                const u64 dcpu = cpu_t1 - cpu_t0;
                if (dwall > dcpu && dwall < 100'000'000ULL) {
                    BbSections::main_xray.sync_wait_ns_t0[static_cast<std::size_t>(slot)].fetch_add(
                        dwall - dcpu, std::memory_order_relaxed);
                }
            }
        }
        auto& arr = (thread_idx == 0) ? BbSections::main_xray.cycles_t0
                                      : BbSections::main_xray.cycles_wk;
        arr[static_cast<std::size_t>(slot)].fetch_add(dt, std::memory_order_relaxed);
        if (thread_idx == 0 &&
            dt > BbSections::main_xray.frame_max_t0_cycles.load(std::memory_order_relaxed)) {
            u64 obj = 0;
            const u64 fn_off = ResolveMainTaskFnOff(entry_ptr, obj);
            s32 mm_st = -1;
            if (fn_off == 0x19386e0ULL && obj >= 0x100000ULL && obj < 0x0000800000000000ULL) {
                mm_st = *reinterpret_cast<const s32*>(obj + 0x0cULL);
            }
            BbSections::main_xray.frame_max_t0_cycles.store(dt, std::memory_order_relaxed);
            BbSections::main_xray.frame_max_t0_fn_off.store(fn_off, std::memory_order_relaxed);
            BbSections::main_xray.frame_max_t0_group.store(slot, std::memory_order_relaxed);
            BbSections::main_xray.frame_max_t0_movemap_state.store(mm_st, std::memory_order_relaxed);
        }
        if (tslot >= 0) {
            const auto ti = static_cast<std::size_t>(tslot);
            BbSections::main_xray.task_cycles[ti].fetch_add(dt, std::memory_order_relaxed);
            BbSections::main_xray.task_calls[ti].fetch_add(1ULL, std::memory_order_relaxed);
        }
    }
}

u64 g_adhoc_sub_t0[BbSections::MainXRay::AdhocSubCount]{};

void PS4_SYSV_ABI AdhocSubBeginHook(u32 idx) noexcept {
    if (!BbStats::HudTelemetryActive()) [[likely]] {
        return;
    }
    if (idx < BbSections::MainXRay::AdhocSubCount) {
        g_adhoc_sub_t0[idx] = __rdtsc();
    }
}

void PS4_SYSV_ABI AdhocSubEndHook(u32 idx) noexcept {
    if (!BbStats::HudTelemetryActive()) [[likely]] {
        return;
    }
    if (idx < BbSections::MainXRay::AdhocSubCount) {
        const u64 t0 = g_adhoc_sub_t0[idx];
        if (t0 != 0ULL) {
            const u64 dt = __rdtsc() - t0;
            BbSections::main_xray.adhoc_sub_cycles[idx].fetch_add(dt, std::memory_order_relaxed);
        }
    }
}

u64 g_movemap_sub_t0[BbSections::MainXRay::MoveMapSubCount]{};

void PS4_SYSV_ABI MoveMapSubBeginHook(u32 idx) noexcept {
    if (!BbStats::HudTelemetryActive()) [[likely]] {
        return;
    }
    if (idx < BbSections::MainXRay::MoveMapSubCount) {
        g_movemap_sub_t0[idx] = __rdtsc();
    }
}

void PS4_SYSV_ABI MoveMapSubEndHook(u32 idx) noexcept {
    if (!BbStats::HudTelemetryActive()) [[likely]] {
        return;
    }
    if (idx < BbSections::MainXRay::MoveMapSubCount) {
        const u64 t0 = g_movemap_sub_t0[idx];
        if (t0 != 0ULL) {
            const u64 dt = __rdtsc() - t0;
            BbSections::main_xray.movemap_sub_cycles[idx].fetch_add(dt, std::memory_order_relaxed);
            BbSections::main_xray.movemap_sub_calls[idx].fetch_add(1ULL, std::memory_order_relaxed);
        }
    }
}

extern "C" {
extern void (PS4_SYSV_ABI *g_bb_sub_2293060_record)(std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t) noexcept;
extern void (PS4_SYSV_ABI *g_bb_gxpool_event)(std::uint32_t, std::uint64_t, std::uint32_t) noexcept;
extern void (PS4_SYSV_ABI *g_bb_gxpool_partask)(std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t) noexcept;
void PS4_SYSV_ABI BbSub2293060Record(std::uint64_t fn_va, std::uint64_t cycles, std::uint32_t kind,
                                     std::uint32_t count) noexcept;
void PS4_SYSV_ABI BbGxPoolEvent(std::uint32_t kind, std::uint64_t val, std::uint32_t extra) noexcept;
void PS4_SYSV_ABI BbGxPoolParTask(std::uint64_t fn_va, std::uint64_t cycles, std::uint32_t worker_id,
                                  std::uint32_t items) noexcept;
}

bool InstallMainTaskProfiler() {
    const char* env = std::getenv("BB_MAIN_XRAY");
    if (env && env[0] == '0') {
        return false;
    }
    const bool deep_xray = (env && env[0] == '1');
    // `FD4TaskExecutor::RunTask` (`0x103d3b0`):
    // - `0x103d3e5`: `e8 26 e9 ff ff` (`call 0x103bd10`, empty `ret`; `r12d`=group_id, `ebx`=thread_idx, `r15`=task_entry)
    // - `0x103d43d`: `e8 de e8 ff ff` (`call 0x103bd20`, empty `ret`; `r12d`=group_id, `ebx`=thread_idx)
    constexpr u64 beg_off = 0x103d3e5;
    constexpr u64 end_off = 0x103d43d;
    static constexpr std::array<u8, 5> beg_orig = {0xe8, 0x26, 0xe9, 0xff, 0xff};
    static constexpr std::array<u8, 5> end_orig = {0xe8, 0xde, 0xe8, 0xff, 0xff};

    const u64 beg_addr = ImageBase + beg_off;
    const u64 end_addr = ImageBase + end_off;
    if (std::memcmp(reinterpret_cast<const void*>(beg_addr), beg_orig.data(), beg_orig.size()) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(end_addr), end_orig.data(), end_orig.size()) != 0) {
        return false;
    }

    auto make_call_stub = [&](const void* fn, bool pass_r15) -> u64 {
        Emitter e;
        e.SaveVolatile();
        // SaveVolatile pushed the game's original r12 (group_id) at [r12]; ebx (thread_idx) & r15 (task_entry) are untouched.
        e.Bytes({0x41, 0x8b, 0x3c, 0x24}); // mov edi, DWORD PTR [r12]
        e.Bytes({0x89, 0xde});             // mov esi, ebx
        if (pass_r15) {
            e.Bytes({0x4c, 0x89, 0xfa});   // mov rdx, r15
        }
        e.CallAbs(fn);
        e.RestoreVolatile();
        e.Bytes({0xc3});                   // ret
        return PlaceStub(e);
    };

    const u64 s_beg = make_call_stub(reinterpret_cast<const void*>(&MainTaskGroupBeginHook), true);
    const u64 s_end = make_call_stub(reinterpret_cast<const void*>(&MainTaskGroupEndHook), false);
    std::uint32_t r_beg = 0, r_end = 0;
    if (!s_beg || !s_end ||
        !Rel32To(beg_addr + 5, s_beg, r_beg) || !Rel32To(end_addr + 5, s_end, r_end)) {
        return false;
    }

    WriteJumpOverTrap(beg_addr, 0xe8, r_beg);
    WriteJumpOverTrap(end_addr, 0xe8, r_end);

    if (deep_xray) {
        // Deep diagnostic probes (BB_MAIN_XRAY=1): 21 call sites inside `SceneSub` (`0x1ed82d0`),
        // `sub_2293060` callback breakdown, and `GXWorkerTaskPool` / parallel-for X-Ray.
        struct SceneSubSite {
            u64 call_off;
            u64 target_off;
            u32 bucket;
        };
        static constexpr std::array<SceneSubSite, 21> scene_sites = {{
            {0x1ed8326, 0x1ede680, 4u}, {0x1ed8357, 0x20b55b0, 4u}, {0x1ed83af, 0x0e47290, 4u},
            {0x1ed83b7, 0x0e47840, 4u}, {0x1ed83d6, 0x2194340, 0u}, {0x1ed83f0, 0x2293060, 0u},
            {0x1ed841a, 0x20b55b0, 4u}, {0x1ed8423, 0x1d97bc0, 4u}, {0x1ed85d7, 0x2192d20, 0u},
            {0x1ed85e7, 0x0f5d780, 3u}, {0x1ed8789, 0x0f5d780, 3u}, {0x1ed87a2, 0x1db6d70, 2u},
            {0x1ed87bf, 0x1f5c1b0, 1u}, {0x1ed897d, 0x0f5d780, 3u}, {0x1ed8999, 0x1db6d70, 2u},
            {0x1ed8b3b, 0x0f5d780, 3u}, {0x1ed8cdd, 0x0f5d780, 3u}, {0x1ed8e7f, 0x0f5d780, 3u},
            {0x1ed9021, 0x0f5d780, 3u}, {0x1ed91c3, 0x0f5d780, 3u}, {0x1ed91df, 0x1db6d70, 2u},
        }};
        bool all_scene_ok = true;
        for (const auto& s : scene_sites) {
            const auto* p = reinterpret_cast<const u8*>(ImageBase + s.call_off);
            if (p[0] != 0xe8) {
                all_scene_ok = false;
                break;
            }
            s32 rel = 0;
            std::memcpy(&rel, p + 1, sizeof(rel));
            if (s.call_off + 5ULL + static_cast<u64>(static_cast<s64>(rel)) != s.target_off) {
                all_scene_ok = false;
                break;
            }
        }
        if (all_scene_ok) {
            struct StubCacheEntry {
                u64 target_off = 0;
                u32 bucket = 0;
                u64 stub_addr = 0;
            };
            std::array<StubCacheEntry, 16> cache{};
            std::size_t cache_n = 0;
            std::array<std::uint32_t, scene_sites.size()> rels{};
            bool stubs_ok = true;
            for (std::size_t i = 0; i < scene_sites.size(); ++i) {
                const auto& s = scene_sites[i];
                u64 stub = 0;
                for (std::size_t c = 0; c < cache_n; ++c) {
                    if (cache[c].target_off == s.target_off && cache[c].bucket == s.bucket) {
                        stub = cache[c].stub_addr;
                        break;
                    }
                }
                if (!stub) {
                    Emitter e;
                    e.SaveVolatile();
                    e.Bytes({0xbf});
                    e.U32(s.bucket); // mov edi, bucket
                    e.CallAbs(reinterpret_cast<const void*>(&AdhocSubBeginHook));
                    e.RestoreVolatile();
                    e.Bytes({0x48, 0x83, 0xec, 0x08}); // sub rsp, 8 (16B align before call)
                    // Use r11 (pure scratch in SysV ABI) so rax/al is preserved for varargs (`0x20b55b0`).
                    e.Bytes({0x49, 0xbb}); // movabs r11, target
                    e.U64(ImageBase + s.target_off);
                    e.Bytes({0x41, 0xff, 0xd3});       // call r11
                    e.Bytes({0x48, 0x83, 0xc4, 0x08}); // add rsp, 8
                    e.SaveVolatile();
                    e.Bytes({0xbf});
                    e.U32(s.bucket); // mov edi, bucket
                    e.CallAbs(reinterpret_cast<const void*>(&AdhocSubEndHook));
                    e.RestoreVolatile();
                    e.Bytes({0xc3}); // ret
                    stub = PlaceStub(e);
                    if (!stub) {
                        stubs_ok = false;
                        break;
                    }
                    if (cache_n < cache.size()) {
                        cache[cache_n++] = {s.target_off, s.bucket, stub};
                    }
                }
                if (!Rel32To(ImageBase + s.call_off + 5ULL, stub, rels[i])) {
                    stubs_ok = false;
                    break;
                }
            }
            if (stubs_ok) {
                for (std::size_t i = 0; i < scene_sites.size(); ++i) {
                    WriteJumpOverTrap(ImageBase + scene_sites[i].call_off, 0xe8, rels[i]);
                }
                BbSections::main_xray.adhoc_sub_installed.store(true, std::memory_order_release);
            }
        }

        // Deep diagnostic probe for MoveMapStep state 13 (`0x0193ac10`) & WorldChrMan (`0x019173b0`):
        // instruments direct & indirect call sites so `BB_MAIN_XRAY=1` breaks down the entire
        // ~1.05 ms `MoveMapStep` budget by exact FromSoftware class + VMA (0 ns when unset).
        struct MoveMapSubSite {
            u64 call_off;
            u64 target_off; // for direct e8 calls; label tag for indirect calls
            const char* label;
            u8 orig_len; // 5 for direct e8; 6 or 8 for indirect call / mov+call
            std::array<u8, 8> orig_bytes;
        };
        static constexpr std::array<MoveMapSubSite, BbSections::MainXRay::MoveMapSubCount>
            movemap_sites = {{
                // Top-level MoveMapStep state 13 (`0x0193ac10`) hot callers (13 slots):
                {0x0193b5b3, 0x0154a680, "LuaEvent", 5, {}},
                {0x0193b859, 0x01918880, "Chr_1918880", 5, {}},
                {0x0193ba0c, 0x01939c80, "EventMan", 5, {}},
                {0x0193bacc, 0x01915320, "WCM_TOTAL", 5, {}},
                {0x0193bb04, 0x012df630, "WorldAi", 5, {}},
                {0x0193bb49, 0x01a011a0, "BulletMan", 5, {}},
                {0x0193be42, 0x014368b0, "ChrDbg_14368b0", 5, {}},
                {0x0193bfa5, 0x01918f80, "Chr_1918f80", 5, {}},
                {0x0193cd0e, 0x019e8190, "Chr_19e8190", 5, {}},
                {0x0193ce38, 0x018e9820, "Chr_18e9820", 5, {}},
                {0x0193ced0, 0x018eb000, "Chr_18eb000", 5, {}},
                {0x0193d7c9, 0x01640cf0, "RendMan", 5, {}},
                {0x0193dbc6, 0x01d12070, "WindWorld", 5, {}},
                // Internal sub-calls inside WorldChrMan::Update (`0x01915320`, 18 slots):
                {0x019154d8, 0x0190e3b0, "WCM_ChrSetPre", 5, {}},
                {0x0191550a, 0x018eb900, "WCM_18eb900", 5, {}},
                {0x019156f5, 0x019172b0, "WCM_19172b0", 5, {}},
                {0x01915b7b, 0x018ccc50, "WCM_18ccc50A", 5, {}},
                {0x01915c6a, 0x018ccc50, "WCM_18ccc50B", 5, {}},
                {0x019160e7, 0x01d16830, "WCM_1d16830", 5, {}},
                {0x019161cd, 0x0191c7c0, "WCM_191c7c0", 5, {}},
                {0x019164b1, 0x0153bf10, "WCM_153bf10", 5, {}},
                {0x01916aff, 0x018f0780, "WCM_18f0780", 5, {}},
                {0x01916b2f, 0x018eceb0, "WCM_18eceb0", 5, {}},
                {0x01916b3f, 0x019173b0, "WCM_19173b0", 5, {}},
                {0x01916b59, 0x0153b2f0, "WCM_153b2f0", 5, {}},
                {0x01916b61, 0x0153bb60, "WCM_153bb60", 5, {}},
                {0x01916b69, 0x0153e490, "WCM_153e490", 5, {}},
                {0x01916fb6, 0x019186e0, "WCM_19186e0", 5, {}},
                {0x01917008, 0x0188d0c0, "WCM_188d0c0", 5, {}},
                {0x01917026, 0x0188e900, "WCM_188e900", 5, {}},
                {0x019171a8, 0x018c68b0, "WCM_18c68b0", 5, {}},
                // FieldArea_1548740 (`0x01548740`, ~0.12-0.17 ms/f!) + remaining unprobed callees
                // (`0x019173b0` & `0x01e2bc10` are tracked natively via `Stage5WcmXRay` & `Stage5NvmXRay`):
                {0x0193b378, 0x01548740, "FieldArea_1548740", 5, {}},
                {0x0154880d, 0x0202b230, "FA_Bot_202b230", 5, {}},
                {0x01549110, 0x0191a1b0, "FA_191a1b0", 5, {}},
                {0x01549156, 0x0191a080, "FA_191a080", 5, {}},
                {0x0154969a, 0x015c8d40, "FA_15c8d40B", 5, {}},
                {0x015496bf, 0x015b8940, "FA_15b8940", 5, {}},
                {0x015497c1, 0x0204e900, "FA_Talk_204e900", 5, {}},
                {0x0154982f, 0x012e1e10, "FA_12e1e10", 5, {}},
                {0x0154988e, 0x01cb6600, "FA_1cb6600", 5, {}},
                {0x01549233, 0x1a8, "FA_vt1a8", 6, {0xff, 0x90, 0xa8, 0x01, 0x00, 0x00}},
                {0x01548f16, 0x015b93f0, "FA_15b93f0", 5, {}},
                {0x01548f25, 0x01596e30, "FA_Hit_1596e30", 5, {}},
                {0x01549077, 0x018db940, "FA_Loop_18db940", 5, {}},
                {0x01549326, 0x0155f790, "FA_Loop_155f790", 5, {}},
                {0x015493b5, 0x015b82b0, "FA_15b82b0", 5, {}},
                {0x01549425, 0x0188a150, "FA_Obj_188a150", 5, {}},
                {0x015494f4, 0x018bd320, "FA_Chr_18bd320A", 5, {}},
                {0x01549526, 0x015c5b60, "FA_15c5b60A", 5, {}},
                {0x0154953d, 0x015c8d40, "FA_15c8d40A", 5, {}},
                {0x01549571, 0x01596510, "FA_Hit_1596510", 5, {}},
                {0x01549645, 0x018bd320, "FA_Chr_18bd320B", 5, {}},
                {0x0154972c, 0x01e2bc10, "FA_Nvm_1e2bc10", 5, {}},
                {0x01549782, 0x013b2790, "FA_ObjAct_13b2790", 5, {}},
            }};
        bool all_mm_ok = true;
        for (const auto& s : movemap_sites) {
            const auto* p = reinterpret_cast<const u8*>(ImageBase + s.call_off);
            if (s.orig_len == 5) {
                if (p[0] != 0xe8) {
                    all_mm_ok = false;
                    break;
                }
                s32 rel = 0;
                std::memcpy(&rel, p + 1, sizeof(rel));
                if (s.call_off + 5ULL + static_cast<u64>(static_cast<s64>(rel)) != s.target_off) {
                    all_mm_ok = false;
                    break;
                }
            } else {
                if (std::memcmp(p, s.orig_bytes.data(), s.orig_len) != 0) {
                    all_mm_ok = false;
                    break;
                }
            }
        }
        if (all_mm_ok) {
            std::array<std::uint32_t, movemap_sites.size()> mm_rels{};
            bool mm_stubs_ok = true;
            for (std::size_t i = 0; i < movemap_sites.size(); ++i) {
                const auto& s = movemap_sites[i];
                BbSections::main_xray.movemap_sub_names[i] = s.label;
                BbSections::main_xray.movemap_sub_targets[i] = s.target_off;
                Emitter e;
                e.SaveVolatile();
                e.Bytes({0x48, 0x83, 0xec, 0x10, 0xf3, 0x0f, 0x7f, 0x04, 0x24}); // sub rsp,16; movdqu [rsp],xmm0
                e.Bytes({0xbf});
                e.U32(static_cast<u32>(i));
                e.CallAbs(reinterpret_cast<const void*>(&MoveMapSubBeginHook));
                e.Bytes({0xf3, 0x0f, 0x6f, 0x04, 0x24, 0x48, 0x83, 0xc4, 0x10}); // movdqu xmm0,[rsp]; add rsp,16
                e.RestoreVolatile();
                e.Bytes({0x48, 0x83, 0xec, 0x08});
                if (s.orig_len == 5) {
                    e.Bytes({0x49, 0xbb});
                    e.U64(ImageBase + s.target_off);
                    e.Bytes({0x41, 0xff, 0xd3});
                } else {
                    for (u8 b = 0; b < s.orig_len; ++b) {
                        e.Bytes({s.orig_bytes[b]});
                    }
                }
                e.Bytes({0x48, 0x83, 0xc4, 0x08});
                e.SaveVolatile();
                e.Bytes({0x48, 0x83, 0xec, 0x10, 0xf3, 0x0f, 0x7f, 0x04, 0x24}); // sub rsp,16; movdqu [rsp],xmm0
                e.Bytes({0xbf});
                e.U32(static_cast<u32>(i));
                e.CallAbs(reinterpret_cast<const void*>(&MoveMapSubEndHook));
                e.Bytes({0xf3, 0x0f, 0x6f, 0x04, 0x24, 0x48, 0x83, 0xc4, 0x10}); // movdqu xmm0,[rsp]; add rsp,16
                e.RestoreVolatile();
                e.Bytes({0xc3});
                const u64 stub = PlaceStub(e);
                if (!stub || !Rel32To(ImageBase + s.call_off + 5ULL, stub, mm_rels[i])) {
                    mm_stubs_ok = false;
                    break;
                }
            }
            if (mm_stubs_ok) {
                const long page_size = sysconf(_SC_PAGESIZE);
                for (std::size_t i = 0; i < movemap_sites.size(); ++i) {
                    const u64 addr = ImageBase + movemap_sites[i].call_off;
                    WriteJumpOverTrap(addr, 0xe8, mm_rels[i]);
                    if (movemap_sites[i].orig_len > 5) {
                        void* page = reinterpret_cast<void*>(addr & ~u64(page_size - 1));
                        const std::size_t span =
                            (addr + movemap_sites[i].orig_len) - reinterpret_cast<u64>(page);
                        mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
                        auto* p = reinterpret_cast<u8*>(addr);
                        for (u8 k = 5; k < movemap_sites[i].orig_len; ++k) {
                            p[k] = 0x90;
                        }
                        mprotect(page, span, Core::GuestCodeProtection());
                    }
                }
                BbSections::main_xray.movemap_sub_installed.store(true, std::memory_order_release);
            }
        }

        g_bb_sub_2293060_record = &BbSub2293060Record;
        BbSections::main_xray.deep_enabled.store(true, std::memory_order_release);
    }
    // Always attach low-overhead GXWorkerTaskPool & parallel-task telemetry (< 3 us/frame)
    // so normal game logs report GxPoolXRay/f, GxParTaskXRay/f, and AdhocOpt/f without flags.
    g_bb_gxpool_event = &BbGxPoolEvent;
    g_bb_gxpool_partask = &BbGxPoolParTask;
    BbSections::main_xray.installed.store(true, std::memory_order_release);
    return true;
}


void Install(RangeCallback on_gpu_range_allocated) {
    static std::atomic<bool> installed{false};
    if (installed.exchange(true)) {
        return;
    }
    struct sigaction action {};
    action.sa_sigaction = OnTrap;
    action.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTRAP, &action, &previous_action);
    // Only the PC memory model needs notifications about GPU allocations and resource copies.
    // The remaining hooks (including the loading/cutscene fixes) are shared by both models.
    const bool memory_hooks =
        on_gpu_range_allocated != nullptr && !std::getenv("BB_EXP_NO_MEMORY_HOOKS");
    int patched = 0;
    for (const auto& site : MemcpySites) {
        patched += memory_hooks && Patch(ImageBase + site.offset, site.code, sizeof(site.code));
    }
    on_range_allocated = on_gpu_range_allocated;
    const bool allocator =
        memory_hooks && Patch(ImageBase + AllocReturn, AllocReturnCode, sizeof(AllocReturnCode));
    // BB_HEAP_HOOKS=0 (bisecting): the heap's ranges are not reported.
    const char* heap_env = std::getenv("BB_HEAP_HOOKS");
    const bool heap_hooks = memory_hooks && (!heap_env || heap_env[0] != '0');
    const char* free_check_env = std::getenv("BB_FREE_CHECK");
    const bool native_v5_heaps =
        gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_NativeHeapsAndFixes) &&
        !(free_check_env && free_check_env[0] == '1');
    if (memory_hooks && BbStats::enabled && !native_v5_heaps) {
        Patch(ImageBase + CollectorEntry, CollectorEntryCode, sizeof(CollectorEntryCode));
    }
    int heap_sites = 0;
    for (const u64 site : HeapAllocReturns) {
        if (!heap_hooks) {
            break;
        }
        heap_sites += Patch(ImageBase + site, HeapAllocReturnCode, sizeof(HeapAllocReturnCode));
    }
    if (memory_hooks) {
        std::printf("Guest hooks: %d of %zu resource copy sites tell the GPU side of their writes\n",
                    patched, MemcpySites.size());
        std::printf("Guest hooks: GPU heap allocations seen at %d of %zu call sites\n", heap_sites,
                    HeapAllocReturns.size());
        std::printf("Guest hooks: GPU memory allocator %s\n",
                    allocator ? "tells the GPU side of new ranges" : "not found");
    } else {
        std::printf("Guest hooks: none for the GPU memory (this memory model keeps copies)\n");
    }
    // Native detours over the traps just placed (BB_GUEST_HOOK_TRAPS=1 keeps the traps).
    const char* traps_env = std::getenv("BB_GUEST_HOOK_TRAPS");
    if (!(traps_env && traps_env[0] == '1') && (stub_page = MapStubPage()) != nullptr) {
        int detours = 0;
        for (const auto& site : MemcpySites) {
            if (reinterpret_cast<const u8*>(ImageBase + site.offset)[0] == 0xcc) {
                detours += InstallCallDetour(site.offset);
            }
        }
        for (auto& site : native_sites) {
            if (reinterpret_cast<const u8*>(ImageBase + site.offset)[0] == 0xcc) {
                detours += InstallDetour(site);
            }
        }
        const int aspect_sites = InstallCameraAspectHooks();
        std::printf("Guest hooks: main-thread SprjTaskGroup X-Ray profiler %s\n",
                    InstallMainTaskProfiler() ? "on" : "off");
        std::printf("Guest hooks: render job slot leak fix %s\n",
                    InstallJobSlotFix() ? "on" : "not installed");
        std::printf("Guest hooks: job allocation failure probe %s\n",
                    InstallJobAllocationProbe() ? "on" : "not installed");
        std::printf("Guest hooks: render resource cache size fix %s\n",
                    gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_NativeHeapsAndFixes)
                        ? "native C++20 (V5.1)"
                        : (InstallResourceCacheSize() ? "on" : "not installed"));
        std::printf("Guest hooks: FX initialization context race fix %s\n",
                    InstallFxInitClear() ? "on" : "off (BB_FX_INIT_CLEAR=0 or unmatched code)");
        std::printf("Guest hooks: blur-kernel sample count clamp %s\n",
                    InstallKernelSampleClamp() ? "on" : "not installed");
        std::printf("Guest hooks: GParam integer lerp >30 FPS truncation fix %d/%zu\n",
                    InstallGParamIntLerpFix(), BbGParamLerpFix::HookTable().size());
        std::printf("Guest hooks: Enhanced dynamic light shadows %s\n",
                    InstallDynamicShadowHooks()
                        ? (g_dyn_preloop_installed.load(std::memory_order_relaxed)
                               ? "on (512px pool + Depth-PCSS + smart Torch/World promotion)"
                               : "on (512px pool + camera-invariant hysteresis LOD)")
                        : "not installed");
        std::printf("Guest hooks: Clustered light capture %s\n",
                    InstallClusteredLightCaptureHooks()
                        ? "on (0x22a5ccd + 0x22a6037, active when BB_GPU_CLUSTERED_LIGHTS!=0)"
                        : "not installed");
        std::printf("Guest hooks: Torch instant extinguish %s\n",
                    InstallTorchInstantExtinguishHooks()
                        ? "on (0x18b4b31 + 0x18b4ff1 + 0x18b50e2)"
                        : "off");
        std::printf("Guest hooks: Player/Lantern/Torch live light control %s\n",
                    InstallPlayerLightControlHook()
                        ? "on (0x0f1eff5, FXR 210/211..215/21051/21052)"
                        : "not installed");
        std::printf("Guest hooks: Organic fire flicker %s\n",
                    InstallOrganicFireFlickerHook()
                        ? "on (0x00ea2700, LightBlinkCtrl::Update)"
                        : "not installed");
        std::printf("Guest hooks: Visual-only Moon Phase override %s\n",
                    InstallVisualMoonPhaseHook()
                        ? "on (0x013CFD80, 8 visual sites + SetEntityDisp 0x013CA580 + SetObjEnable 0x013CABD0 + MapSfx 0x01315E50/FA0)"
                        : "not installed");
        std::printf("Guest hooks: Sun/Moon directional alignment (test toggle) %s\n",
                    InstallSunMoonAlignHooks()
                        ? "ready (0x22e0b03 LightSet + 0x229cf4d CSM, default Off)"
                        : "not installed");
        std::printf("Guest hooks: XeGTAO full-res bilateral upscale %s\n",
                    InstallXeGtaoUpscaleHook() ? "on (all zones, 0xe68639 + 0xe669a0)"
                                               : "not installed");
        std::printf("Guest hooks: game effects switched live %s\n",
                    InstallHotEffects()
                        ? (gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_NativePostFx)
                               ? "on (native C++20 PostFX + FD4 options, V5.1)"
                               : "on (no restart)")
                        : "off (startup patches)");
        if (InstallFreeCameraProbe()) {
            std::printf("Guest hooks: free camera probe on (the mouse drives it)\n");
        }
        const int marker_places = InstallMarkerHooks();
        if (const char* env = std::getenv("BB_HUD_ANCHOR"); env && env[0] == '0') hud_anchor_on = false;
        const bool hud_hooks = InstallViewportHook() && InstallHudHook();
        std::printf("Guest hooks: GX command heap guard %s\n",
                    gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_NativeHeapsAndFixes)
                        ? "native C++20 (V5.1)"
                        : (InstallGxNodeGuard() ? "in (#162)" : "not installed (other code there)"));
        std::printf("Guest hooks: the output's aspect ratio on the fly: the camera at %d of %zu places, "
                    "the HUD's markers at %d of %zu, its groups %s\n", aspect_sites, CameraParamStoreCount(),
                    marker_places, MarkerSiteCount(), hud_hooks ? "at the edges" : "in the middle (no hook)");
        // BB_NATIVE_MOUSE=0: the mouse drives the right stick instead (runtime_pad.c).
        if (const char* env = std::getenv("BB_NATIVE_MOUSE"); !(env && env[0] == '0')) {
            look_installed.store(InstallLookHook(), std::memory_order_release);
            std::printf("Guest hooks: native mouse look %s\n",
                        look_installed.load() ? "on (the mouse turns the camera itself)"
                                              : "not available (the mouse drives the right stick)");
        }
        g_re_camera_enabled = [] {
            const char* env = std::getenv("BB_RE_CAMERA");
            return env && env[0] == '1';
        }();
        const bool cam_fov_dist_ok = InstallCameraFovAndDistanceHooks();
        std::printf("Guest hooks: live camera FOV & distance %s (FOV %d deg, distance %d%%)\n",
                    cam_fov_dist_ok ? "on (30..90 deg / 75..150%, no restart)" : "off",
                    BbSettings::Get().camera_fov.load(std::memory_order_relaxed),
                    BbSettings::Get().camera_distance.load(std::memory_order_relaxed));
        const bool cam_follow_ok = InstallCameraFollowHooks();
        (void)InstallCameraAngleSnapHook();
        if (InstallUrnResidentFxHook()) {
            std::printf("Guest hooks: incense urns fix on (lore-accurate rising smoke + graceful break fade-out)\n");
        }
        std::printf("Guest hooks: 3-mode camera follow physics %s (default mode: %s)\n",
                    cam_follow_ok ? "on (Original PS4 / Balanced / Locked 1:1)"
                                  : "off",
                    BbSettings::CameraFollowModeName(
                        BbSettings::Get().camera_follow_mode.load(std::memory_order_relaxed)));
        const bool ladder_smooth_ok = InstallLadderSmoothHook();
        if (ladder_smooth_ok) {
            std::printf("Guest hooks: ladder visual Y-smoothing on (PLL slide + climb dead-stop bridge)\n");
        }
        if (const char* env = std::getenv("BB_RE_ADVANCE"); env && env[0] == '1') {
            std::printf("Guest hooks: UI advance probe %s\n", InstallEntryProbe(0x20f00) ? "on" : "not installed");
        }
        if (const char* env = std::getenv("BB_RE_ENTRY"); env && env[0]) {
            for (const char* p = env; *p;) {
                char* end = nullptr;
                const u64 offset = std::strtoull(p, &end, 16);
                if (end == p) break;
                std::printf("Guest hooks: entry probe at %#llx %s\n", (unsigned long long)offset,
                            InstallEntryProbe(offset) ? "on" : "not installed (other code there)");
                p = *end ? end + 1 : end;
            }
        }
        if (g_re_camera_enabled && !cam_follow_ok) {
            std::printf("Guest hooks: camera probe %s\n", InstallCameraProbe() ? "on" : "not installed");
        }
        if (const char* env = std::getenv("BB_RE_CAMSTICK"); env && env[0] == '1') {
            std::printf("Guest hooks: stick getter probe %s\n", InstallStickProbe() ? "on" : "not installed");
        }
        if (const char* env = std::getenv("BB_RE_ANALOG"); env && env[0] == '1') {
            std::printf("Guest hooks: analog getter probe %s\n",
                        InstallAnalogProbe() ? "on" : "not installed (other code there)");
        }
    }
    // Engine fixes from 0.7:
    // 1. High-FPS play-time millisecond remainder carry (0x19419de, vcvttss2si rcx, xmm0)
    // 2. Havok 96-byte hit collector cap (0xb84ce0, cap 65536 hits using heap-allocated TLS slot)
    // 3. Corrupted character ID (0x8000000000000000) guard before save serialization (0x1c43ee0)
    {
        static const auto enabled = [](const char* name) {
            const char* env = std::getenv(name);
            return !env || env[0] != '0';
        };
        constexpr u64 PlayTimeConvert = 0x19419de;
        constexpr std::array<u8, 5> PlayTimeConvertCode = {0xc4, 0xe1, 0xfa, 0x2c, 0xc8};
        constexpr u64 HitPushBack = 0xb84ce0;
        constexpr std::array<u8, 6> HitPushBackEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56};
        constexpr u64 CharaStep = 0x1c43ee0;
        constexpr std::array<u8, 6> CharaStepEntry = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};

        struct EngineFixHooks {
            static void PS4_SYSV_ABI PlayHook(u64, const Core::GuestRegisterSnapshot* r) {
                static double carry_ms = 0.0;
                auto* regs = const_cast<Core::GuestRegisterSnapshot*>(r);
                float ms = 0.0f;
                std::memcpy(&ms, regs->ymm[0].data(), sizeof(ms));
                const double total = double(ms) + carry_ms;
                if (!(total > 0.0) || total > 60000.0) {
                    carry_ms = 0.0;
                    return;
                }
                const double whole = double(u64(total));
                carry_ms = total - whole;
                const float out = float(whole);
                std::memcpy(regs->ymm[0].data(), &out, sizeof(out));
            }

            static u64 PS4_SYSV_ABI HitSlowRedirect(u64 raw_array) noexcept {
                const auto* array = reinterpret_cast<const u8*>(raw_array);
                std::int32_t size = 0;
                if (array) {
                    std::memcpy(&size, array + 0x28, sizeof(size));
                }
                struct alignas(16) HitScratchSlot {
                    alignas(16) std::array<u8, 96> hit{};
                    u8 head[0x20]{};
                    void* data = nullptr;
                    std::int32_t size = 0;
                    std::int32_t capacity = 1;
                };
                thread_local std::unique_ptr<HitScratchSlot> tls_slot;
                if (!tls_slot) {
                    tls_slot = std::make_unique<HitScratchSlot>();
                }
                tls_slot->data = tls_slot->hit.data();
                tls_slot->size = 0;
                tls_slot->capacity = 1;
                static std::atomic<u64> hits_dropped{0};
                if (hits_dropped.fetch_add(1, std::memory_order_relaxed) == 0) {
                    std::printf("Engine fixes: a hit collector reached %d hits: further hits dropped\n",
                                int(size));
                }
                return reinterpret_cast<u64>(&tls_slot->head[0]);
            }

            static void PS4_SYSV_ABI CharaHook(u64, const Core::GuestRegisterSnapshot*) {
                constexpr u64 GameDataMan = 0x553b130;
                u64 manager = 0, player = 0, id = 0;
                std::memcpy(&manager, reinterpret_cast<const void*>(ImageBase + GameDataMan), sizeof(manager));
                if (manager < 0x100000000ull) return;
                std::memcpy(&player, reinterpret_cast<const void*>(manager + 0x8), sizeof(player));
                if (player < 0x100000000ull) return;
                auto* field = reinterpret_cast<u8*>(player + 0x690);
                std::memcpy(&id, field, sizeof(id));
                if (id == 0x8000000000000000ull) {
                    const u64 none = 0;
                    std::memcpy(field, &none, sizeof(none));
                    static std::atomic<u64> cleared{0};
                    if (cleared.fetch_add(1, std::memory_order_relaxed) == 0) {
                        std::printf("Engine fixes: an invalid character id cleared before a save\n");
                    }
                }
            }
        };
        auto install_fast_hit_hook = [&]() -> bool {
            if (!stub_page) return false;
            const u64 address = ImageBase + HitPushBack;
            if (std::memcmp(reinterpret_cast<const void*>(address), HitPushBackEntry.data(),
                            HitPushBackEntry.size()) != 0) {
                return false;
            }
            const char* env = std::getenv("BB_HIT_COLLECTOR_CAP");
            const long v = env ? std::strtol(env, nullptr, 10) : 65536;
            const std::uint32_t cap = std::uint32_t(v > 0 ? v : 65536);
            Emitter e;
            // 0x00: cmp dword ptr [rdi + 0x28], cap (7 bytes)
            e.Bytes({0x81, 0x7f, 0x28});
            e.U32(cap);
            // 0x07: jge slow (+0x21 -> 0x2a) (2 bytes)
            e.Bytes({0x7d, 0x21});
            // 0x09: cmp qword ptr [rdi + 0x20], 0 (5 bytes)
            e.Bytes({0x48, 0x83, 0x7f, 0x20, 0x00});
            // 0x0e: je check_zero (+0x14 -> 0x24) (2 bytes)
            e.Bytes({0x74, 0x14});
            // 0x10 (fast_ok): push rbp; mov rbp, rsp; push r14; jmp [rip+0] (20 bytes)
            for (const u8 b : HitPushBackEntry) e.Bytes({b});
            e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00});
            e.U64(address + HitPushBackEntry.size());
            // 0x24 (check_zero): cmp dword ptr [rdi + 0x28], 0; je fast_ok (-26 -> 0x10) (6 bytes)
            e.Bytes({0x83, 0x7f, 0x28, 0x00, 0x74, 0xe6});
            // 0x2a (slow): push rsi; movabs rax, fn; call rax; mov rdi, rax; pop rsi; jmp fast_ok (19 bytes)
            e.Bytes({0x56, 0x48, 0xb8});
            e.U64(reinterpret_cast<u64>(&EngineFixHooks::HitSlowRedirect));
            e.Bytes({0xff, 0xd0, 0x48, 0x89, 0xc7, 0x5e, 0xeb, 0xd3});
            const u64 stub = PlaceStub(e);
            std::uint32_t rel = 0;
            if (!stub || !Rel32To(address + 5, stub, rel)) return false;
            const long page_size = sysconf(_SC_PAGESIZE);
            void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
            mprotect(page, (address + 6) - reinterpret_cast<u64>(page), PROT_READ | PROT_WRITE | PROT_EXEC);
            reinterpret_cast<u8*>(address)[0] = 0xcc;
            reinterpret_cast<u8*>(address)[5] = 0x90;
            mprotect(page, (address + 6) - reinterpret_cast<u64>(page), Core::GuestCodeProtection());
            WriteJumpOverTrap(address, 0xe9, rel);
            return true;
        };

        const bool play_ok = enabled("BB_FIX_PLAY_TIME") &&
            Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + PlayTimeConvert),
                                       PlayTimeConvertCode, PlayTimeConvert, &EngineFixHooks::PlayHook);
        const bool hits_ok = enabled("BB_FIX_HIT_COLLECTOR") && install_fast_hit_hook();
        const bool chara_ok = enabled("BB_FIX_CHARA_ID") &&
            Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + CharaStep),
                                       CharaStepEntry, CharaStep, &EngineFixHooks::CharaHook);

        // Opt-in diagnostic/testing hook on PaintTarget::ScheduleCmd (0x2210920):
        // BB_BLOOD_BOOST=N replays each blood hit sequentially across N frames (keeping the
        // engine's 1-PaintTarget-per-frame serialization so rt_pool is never contended);
        // BB_BLOOD_DRENCH=1..3 splashes from 16*N 360-degree spherical angles (8 horizontal +
        // 4 top-down + 4 bottom-up) on each hit so 1 hit drenches the entire Hunter head-to-toe;
        // BB_BLOOD_TRACE=1 logs every PaintTarget command & sub-targets.
        // Zero overhead & untouched guest code when none of these env vars are set.
        const int blood_boost = [] {
            const char* env = std::getenv("BB_BLOOD_BOOST");
            return (env && *env) ? std::clamp(std::atoi(env), 1, 16) : 1;
        }();
        const int blood_drench = [] {
            const char* env = std::getenv("BB_BLOOD_DRENCH");
            return (env && *env) ? std::clamp(std::atoi(env), 0, 3) : 0;
        }();
        const bool blood_trace = [] {
            const char* env = std::getenv("BB_BLOOD_TRACE");
            return env && env[0] == '1';
        }();
        if ((blood_boost > 1 || blood_drench > 0 || blood_trace) && stub_page) {
            using PaintScheduleFn = void (PS4_SYSV_ABI*)(void*, void*, u32, u32, const void*);
            struct ReplayEntry {
                u64 key = 0;
                int step = 0;
                int total = 0;
            };
            struct DecalBaseEntry {
                u32 handle = 0;
                float base_pos[3]{};
            };
            struct BloodBoostData {
                PaintScheduleFn orig_fn = nullptr;
                int boost = 1;
                int drench = 0;
                bool trace = false;
                std::mutex mu;
                std::array<ReplayEntry, 128> replays{};
                u32 replay_pos = 0;
                std::array<DecalBaseEntry, 32> bases{};
                u32 base_pos_idx = 0;
            };
            struct BloodBoostState {
                static BloodBoostData& Get() noexcept {
                    static BloodBoostData d;
                    return d;
                }

                static void PS4_SYSV_ABI Hook(void* pTarget, void* pRenderCtx, u32 decalHandle,
                                              u32 cmdType, const void* param0) noexcept {
                    auto& st = Get();
                    u8* pDecal = nullptr;
                    u8* pMgr = nullptr;
                    auto* tgt = reinterpret_cast<u8*>(pTarget);
                    if (tgt && cmdType == 0u && decalHandle != 0u && decalHandle != 0xFFFFFFFFu) {
                        pMgr = *reinterpret_cast<u8**>(tgt + 0x18);
                        if (pMgr) {
                            auto** slotTbl = *reinterpret_cast<u8***>(pMgr + 0x850);
                            auto* genTbl = *reinterpret_cast<const u16**>(pMgr + 0x858);
                            const u32 idx = decalHandle & 0xFFFFu;
                            const u16 gen = static_cast<u16>(decalHandle >> 16);
                            if (slotTbl && genTbl && genTbl[idx] == gen) {
                                pDecal = slotTbl[idx];
                            }
                        }
                    }

                    const int total_steps =
                        (st.drench > 0) ? (16 * st.drench) : st.boost;
                    int cur_step = 0;
                    bool should_requeue = false;
                    float base_pos[3]{};
                    if (total_steps > 1 && cmdType == 0u && pDecal != nullptr && pMgr != nullptr) {
                        const u64 key = (reinterpret_cast<u64>(pTarget) * 0x9e3779b97f4a7c15ull) ^
                                        (u64(decalHandle) << 17);
                        std::lock_guard<std::mutex> lk(st.mu);
                        // Capture original hit center once per decalHandle before any rotation.
                        DecalBaseEntry* bslot = nullptr;
                        for (auto& b : st.bases) {
                            if (b.handle == decalHandle) {
                                bslot = &b;
                                break;
                            }
                        }
                        if (!bslot) {
                            bslot = &st.bases[st.base_pos_idx++ & 31u];
                            bslot->handle = decalHandle;
                            std::memcpy(bslot->base_pos, pDecal + 0x18, sizeof(bslot->base_pos));
                        }
                        std::memcpy(base_pos, bslot->base_pos, sizeof(base_pos));

                        ReplayEntry* slot = nullptr;
                        for (auto& e : st.replays) {
                            if (e.key == key) {
                                slot = &e;
                                break;
                            }
                        }
                        if (!slot) {
                            slot = &st.replays[st.replay_pos++ & 127u];
                            slot->key = key;
                            slot->step = 0;
                            slot->total = total_steps;
                        }
                        cur_step = slot->step;
                        if (slot->step + 1 < slot->total) {
                            ++slot->step;
                            should_requeue = true;
                        }
                    }

                    // BB_BLOOD_DRENCH: sweep 16 deterministic spherical directions around the
                    // hit center (8 horizontal 45-deg steps, 4 top-down 45-deg, 4 bottom-up 35-deg)
                    // with a 4.0m x 4.0m x 6.5m projector box covering the entire Hunter.
                    if (st.drench > 0 && cmdType == 0u && pDecal != nullptr) {
                        static constexpr float kDirs[16][3] = {
                            // 8 horizontal angles around 360 deg
                            { 1.000000f,  0.000000f,  0.000000f},
                            { 0.707107f,  0.000000f,  0.707107f},
                            { 0.000000f,  0.000000f,  1.000000f},
                            {-0.707107f,  0.000000f,  0.707107f},
                            {-1.000000f,  0.000000f,  0.000000f},
                            {-0.707107f,  0.000000f, -0.707107f},
                            { 0.000000f,  0.000000f, -1.000000f},
                            { 0.707107f,  0.000000f, -0.707107f},
                            // 4 top-down diagonal angles (-45 deg pitch -> hood, shoulders, cape)
                            { 0.500000f, -0.707107f,  0.500000f},
                            {-0.500000f, -0.707107f,  0.500000f},
                            {-0.500000f, -0.707107f, -0.500000f},
                            { 0.500000f, -0.707107f, -0.500000f},
                            // 4 bottom-up diagonal angles (+35 deg pitch -> lower coat hem, boots)
                            { 0.819152f,  0.573576f,  0.000000f},
                            { 0.000000f,  0.573576f,  0.819152f},
                            {-0.819152f,  0.573576f,  0.000000f},
                            { 0.000000f,  0.573576f, -0.819152f},
                        };
                        const float* d = kDirs[cur_step & 15];
                        // right = normalize(cross((0,1,0), d)) = normalize(dz, 0, -dx)
                        const float hlen = std::sqrt(d[0] * d[0] + d[2] * d[2]);
                        const float inv_h = (hlen > 1e-4f) ? (1.0f / hlen) : 1.0f;
                        const float rx = d[2] * inv_h;
                        const float ry = 0.0f;
                        const float rz = -d[0] * inv_h;
                        constexpr float kDist = 2.5f;
                        const float px = base_pos[0] - d[0] * kDist;
                        const float py = base_pos[1] - d[1] * kDist;
                        const float pz = base_pos[2] - d[2] * kDist;
                        *reinterpret_cast<float*>(pDecal + 0x18) = px;
                        *reinterpret_cast<float*>(pDecal + 0x1c) = py;
                        *reinterpret_cast<float*>(pDecal + 0x20) = pz;
                        *reinterpret_cast<float*>(pDecal + 0x24) = d[0];
                        *reinterpret_cast<float*>(pDecal + 0x28) = d[1];
                        *reinterpret_cast<float*>(pDecal + 0x2c) = d[2];
                        *reinterpret_cast<float*>(pDecal + 0x30) = rx;
                        *reinterpret_cast<float*>(pDecal + 0x34) = ry;
                        *reinterpret_cast<float*>(pDecal + 0x38) = rz;
                        *reinterpret_cast<float*>(pDecal + 0x3c) = 4.0f;
                        *reinterpret_cast<float*>(pDecal + 0x44) = 6.5f;
                        *reinterpret_cast<float*>(pDecal + 0x48) = 4.0f;
                    }

                    if (st.trace) {
                        void* subs[4]{};
                        u8 b78 = 0, b79 = 0;
                        if (tgt) {
                            std::memcpy(subs, tgt + 0x20, sizeof(subs));
                            b78 = tgt[0x78];
                            b79 = tgt[0x79];
                        }
                        if (pDecal) {
                            float pos[3]{}, sz[3]{};
                            std::memcpy(pos, pDecal + 0x18, sizeof(pos));
                            sz[0] = *reinterpret_cast<const float*>(pDecal + 0x3c);
                            sz[1] = *reinterpret_cast<const float*>(pDecal + 0x48);
                            sz[2] = *reinterpret_cast<const float*>(pDecal + 0x44);
                            const u32 layer = *reinterpret_cast<const u32*>(pDecal + 0x58);
                            const u32 flags = *reinterpret_cast<const u32*>(pDecal + 0x54);
                            const u64 p88 = *reinterpret_cast<const u64*>(pDecal + 0x88);
                            std::printf("[BLOOD-CMD] tgt=%p cmd=%u step=%d h=0x%08x dec=%p pos=(%.2f,%.2f,%.2f) "
                                        "sz=(%.2f,%.2f,%.2f) layer=%u flg=%u p88=%d t78=%u t79=%u "
                                        "subs=[%p,%p,%p,%p]\n",
                                        pTarget, cmdType, cur_step, decalHandle, static_cast<void*>(pDecal),
                                        pos[0], pos[1], pos[2], sz[0], sz[1], sz[2], layer, flags,
                                        p88 != 0 ? 1 : 0, b78, b79, subs[0], subs[1], subs[2],
                                        subs[3]);
                        } else {
                            std::printf("[BLOOD-CMD] tgt=%p cmd=%u h=0x%08x dec=null t78=%u t79=%u "
                                        "subs=[%p,%p,%p,%p]\n",
                                        pTarget, cmdType, decalHandle, b78, b79, subs[0], subs[1],
                                        subs[2], subs[3]);
                        }
                    }
                    // Execute once (strictly 1 PaintTarget/frame parity).
                    st.orig_fn(pTarget, pRenderCtx, decalHandle, cmdType, param0);

                    // Safe cross-frame replay: re-append this 40-byte GXPaintDecalCommand to the
                    // back of GXDecalManager::m_paintCommandQueue only when spare capacity exists
                    // (never reallocates the vector while 0x220afa0 iterates it).
                    if (should_requeue && pMgr != nullptr) {
                        auto* q_begin = *reinterpret_cast<u8**>(pMgr + 0x20);
                        auto* q_end = *reinterpret_cast<u8**>(pMgr + 0x28);
                        auto* q_cap = *reinterpret_cast<u8**>(pMgr + 0x30);
                        constexpr size_t kCmdSize = 40u;
                        if (q_begin && q_end && q_cap && q_begin < q_end &&
                            q_end + kCmdSize <= q_cap &&
                            size_t(q_end - q_begin) < 64u * kCmdSize) {
                            void* q0_tgt = *reinterpret_cast<void**>(q_begin + 0x00);
                            u32 q0_h = *reinterpret_cast<const u32*>(q_begin + 0x08);
                            u32 q0_cmd = *reinterpret_cast<const u32*>(q_begin + 0x0c);
                            if (q0_tgt == pTarget && q0_h == decalHandle && q0_cmd == 0u) {
                                std::memcpy(q_end, q_begin, kCmdSize);
                                *reinterpret_cast<u8**>(pMgr + 0x28) = q_end + kCmdSize;
                            }
                        }
                    }
                }
            };
            constexpr u64 PaintSchedVma = 0x2210920ull;
            constexpr std::array<u8, 6> PaintSchedPrologue = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
            const u64 address = ImageBase + PaintSchedVma;
            if (std::memcmp(reinterpret_cast<const void*>(address), PaintSchedPrologue.data(),
                            PaintSchedPrologue.size()) == 0) {
                Emitter orig_e;
                for (u8 b : PaintSchedPrologue) orig_e.Bytes({b});
                orig_e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00});
                orig_e.U64(address + PaintSchedPrologue.size());
                const u64 orig_stub = PlaceStub(orig_e);

                Emitter entry_e;
                entry_e.Bytes({0x48, 0xb8});
                entry_e.U64(reinterpret_cast<u64>(&BloodBoostState::Hook));
                entry_e.Bytes({0xff, 0xe0});
                const u64 entry_stub = PlaceStub(entry_e);

                std::uint32_t rel = 0;
                if (orig_stub && entry_stub && Rel32To(address + 5, entry_stub, rel)) {
                    auto& st = BloodBoostState::Get();
                    st.orig_fn = reinterpret_cast<PaintScheduleFn>(orig_stub);
                    st.boost = blood_boost;
                    st.drench = blood_drench;
                    st.trace = blood_trace;
                    const long page_size = sysconf(_SC_PAGESIZE);
                    void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
                    mprotect(page, (address + 6) - reinterpret_cast<u64>(page),
                             PROT_READ | PROT_WRITE | PROT_EXEC);
                    reinterpret_cast<u8*>(address)[0] = 0xcc;
                    reinterpret_cast<u8*>(address)[5] = 0x90;
                    mprotect(page, (address + 6) - reinterpret_cast<u64>(page),
                             Core::GuestCodeProtection());
                    WriteJumpOverTrap(address, 0xe9, rel);
                    std::printf("Blood diagnostic hook active (BB_BLOOD_BOOST=%d, BB_BLOOD_DRENCH=%d, BB_BLOOD_TRACE=%d)\n",
                                blood_boost, blood_drench, blood_trace ? 1 : 0);
                }
            }
        }
        // Expand Bloodborne's retail Profile-1 MAIN heap (Heap#4097) from 524 MiB to 768 MiB (+244 MiB)
        // in the static heap-size table (`0x4736d40 + 1*128 + 0*8 = 0x4736dc0`).
        // Stock Profile 1 uses 4589.1 MiB out of the retail 5056 MiB direct-memory pool, leaving
        // 466.9 MiB unused; +244 MiB stays 222 MiB below 5056 MiB while preventing MAIN OOM /
        // fragmentation crashes (e.g. `c5000.anibnd` / `eboot.bin+0x518c6d` in Cathedral Ward co-op).
        // DevKit Profile 0 uses 984 MiB for the same heap.
        std::uint64_t main_heap_mb_applied = 0;
        {
            constexpr u64 MainHeapProfile1Vma = 0x4736dc0ull;
            constexpr u64 StockMainHeapBytes  = 524ull << 20; // 0x20c00000
            u64 target_mb = 768ull;
            if (const char* env = std::getenv("BB_MAIN_HEAP_MB"); env && *env) {
                char* endp = nullptr;
                const unsigned long long parsed = std::strtoull(env, &endp, 10);
                if (endp != env) {
                    target_mb = (parsed == 0ull) ? 524ull : std::clamp<u64>(u64(parsed), 524ull, 960ull);
                }
            }
            target_mb &= ~1ull; // 2 MiB alignment
            const u64 slot_addr = ImageBase + MainHeapProfile1Vma;
            if (target_mb > 524ull &&
                *reinterpret_cast<const u64*>(slot_addr) == StockMainHeapBytes) {
                const long page_size = sysconf(_SC_PAGESIZE);
                void* page = reinterpret_cast<void*>(slot_addr & ~u64(page_size - 1));
                const std::size_t span = (slot_addr + sizeof(u64)) - reinterpret_cast<u64>(page);
                if (mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
                    *reinterpret_cast<u64*>(slot_addr) = target_mb << 20;
                    mprotect(page, span, Core::GuestCodeProtection());
                    main_heap_mb_applied = target_mb;
                }
            }
        }
        // Adaptive 4x4 LightGrid + 1x1 Job Split (M6-1): patch Light Grid Div (`0x513ae80`/`0x513ae84`,
        // stock 3x3 -> 1x1) and GraphicsManager ctor immediates (`0x2295cb6`/`0x2295cc0`, stock 128x128).
        bool light_grid_patched = false;
        u32 init_lg_w = 0x80u, init_lg_h = 0x80u;
        if (ComputeAdaptiveLightGridImpl(init_lg_w, init_lg_h)) {
            constexpr u64 LightGridDivVma = 0x513ae80ull;
            auto* div_xy = reinterpret_cast<u32*>(ImageBase + LightGridDivVma);
            if (div_xy[0] == 3u && div_xy[1] == 3u) {
                div_xy[0] = 1u;
                div_xy[1] = 1u;
                light_grid_patched = true;
            }
            constexpr std::array<u8, 10> kCtorW = {0xc7, 0x83, 0xa8, 0x78, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00};
            constexpr std::array<u8, 10> kCtorH = {0xc7, 0x83, 0xac, 0x78, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00};
            const u64 ctor_w = ImageBase + 0x2295cb6ull;
            const u64 ctor_h = ImageBase + 0x2295cc0ull;
            if (std::memcmp(reinterpret_cast<const void*>(ctor_w), kCtorW.data(), kCtorW.size()) == 0 &&
                std::memcmp(reinterpret_cast<const void*>(ctor_h), kCtorH.data(), kCtorH.size()) == 0) {
                const long page_size = sysconf(_SC_PAGESIZE);
                void* page = reinterpret_cast<void*>(ctor_w & ~u64(page_size - 1));
                const std::size_t span = (ctor_h + 10ull) - reinterpret_cast<u64>(page);
                if (mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
                    std::memcpy(reinterpret_cast<void*>(ctor_w + 6ull), &init_lg_w, 4u);
                    std::memcpy(reinterpret_cast<void*>(ctor_h + 6ull), &init_lg_h, 4u);
                    mprotect(page, span, Core::GuestCodeProtection());
                }
            }
        }
        if (stub_page) {
            mprotect(stub_page, StubPageSize, PROT_READ | PROT_EXEC);
        }
        BbPortraitRemaster::Install(ImageBase);
        std::printf("Engine fixes: high frame rate play time %s, hit collector cap %s, save character id guard %s",
                    play_ok ? "on" : "off", hits_ok ? "on (fast native stub)" : "off", chara_ok ? "on" : "off");
        if (light_grid_patched) {
            std::printf(", LightGrid %ux%u (Div 1x1)", init_lg_w, init_lg_h);
        }
        if (main_heap_mb_applied > 524ull) {
            std::printf(", MAIN heap 524 -> %llu MiB",
                        static_cast<unsigned long long>(main_heap_mb_applied));
        }
        std::printf("\n");
    }
    BbHeapSites::Install();
    if (!gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_AsyncFramePipeline)) {
        if (const char* env = std::getenv("BB_HEAP_SITES"); env && env[0] == '1') {
            Patch(ImageBase + ReleaseCheck, ReleaseCheckCode, sizeof(ReleaseCheckCode));
        }
    }
}
void ApplyGameEffects() {
    ApplyHotEffects(false);
}

void SyncFrameModelLod(std::uint64_t frame_draws) noexcept {
    // Clear stale world location if returning to Title / Menu screens (no camera ticks).
    if (frame_draws < 40ull && g_loc_packed_map.load(std::memory_order_relaxed) != 0u) {
        const u64 last_ms = g_loc_last_ms.load(std::memory_order_relaxed);
        if (last_ms == 0ull || SteadyNowMsLoc() - last_ms > 1500ull) {
            g_loc_packed_map.store(0u, std::memory_order_relaxed);
            g_loc_has_pos.store(false, std::memory_order_relaxed);
        }
    }
    if (!hot_effects_installed.load(std::memory_order_acquire)) {
        return;
    }
    // Only clamp Model LOD to High (<= 0) while a Load Game portrait (Profile00..09) is actively
    // baking. Character Creation and Status previews intentionally reflect the player's live
    // Model Detail setting from Insert -> Graphics!
    const bool clamp_menu = BbPortraitRemaster::HasActiveProfileBake();
    const std::int32_t want_lod =
        std::clamp(BbSettings::Get().model_lod.load(std::memory_order_relaxed), -2, 2);
    const std::int32_t eff_lod = clamp_menu ? std::min(want_lod, 0) : want_lod;
    menu_lod_clamp_active.store(clamp_menu, std::memory_order_relaxed);
    auto* lod_ptr = reinterpret_cast<std::int32_t*>(ImageBase + 0x5587d20);
    if (__atomic_load_n(lod_ptr, __ATOMIC_RELAXED) != eff_lod) {
        __atomic_store_n(lod_ptr, eff_lod, __ATOMIC_RELAXED);
    }
}


} // namespace BbGuestHooks

extern "C" void PS4_SYSV_ABI BbSub2293060Record(std::uint64_t fn_va, std::uint64_t cycles, std::uint32_t kind,
                                                std::uint32_t count) noexcept {
    auto& mx = BbSections::main_xray;
    if (count > 0) {
        mx.pass_last_items.store(count, std::memory_order_relaxed);
    }
    const std::uint64_t off =
        (fn_va >= 0x800000000ULL && fn_va < 0x806000000ULL) ? (fn_va - 0x800000000ULL) : fn_va;
    std::uint32_t cnt = mx.pass_count.load(std::memory_order_acquire);
    for (std::uint32_t i = 0; i < cnt && i < BbSections::MainXRay::MaxPassCallbacks; ++i) {
        if (mx.pass_fn_off[i] == off && mx.pass_kind[i] == kind) {
            mx.pass_cycles[i].fetch_add(cycles, std::memory_order_relaxed);
            mx.pass_calls[i].fetch_add(1ULL, std::memory_order_relaxed);
            return;
        }
    }
    static std::mutex s_pass_mu;
    std::lock_guard<std::mutex> lk(s_pass_mu);
    cnt = mx.pass_count.load(std::memory_order_relaxed);
    for (std::uint32_t i = 0; i < cnt && i < BbSections::MainXRay::MaxPassCallbacks; ++i) {
        if (mx.pass_fn_off[i] == off && mx.pass_kind[i] == kind) {
            mx.pass_cycles[i].fetch_add(cycles, std::memory_order_relaxed);
            mx.pass_calls[i].fetch_add(1ULL, std::memory_order_relaxed);
            return;
        }
    }
    if (cnt < BbSections::MainXRay::MaxPassCallbacks) {
        mx.pass_fn_off[cnt] = off;
        mx.pass_kind[cnt] = kind;
        mx.pass_cycles[cnt].store(cycles, std::memory_order_relaxed);
        mx.pass_calls[cnt].store(1ULL, std::memory_order_relaxed);
        mx.pass_count.store(cnt + 1u, std::memory_order_release);
    }
}

extern "C" void PS4_SYSV_ABI BbGxPoolEvent(std::uint32_t kind, std::uint64_t val, std::uint32_t extra) noexcept {
    auto& mx = BbSections::main_xray;
    if (extra > 0) {
        mx.gxpool_workers.store(extra, std::memory_order_relaxed);
    }
    if (kind < mx.gxpool_stats.size()) {
        mx.gxpool_stats[kind].fetch_add(val, std::memory_order_relaxed);
    }
}

extern "C" void PS4_SYSV_ABI BbGxPoolParTask(std::uint64_t fn_va, std::uint64_t cycles, std::uint32_t worker_id,
                                             std::uint32_t items) noexcept {
    auto& mx = BbSections::main_xray;
    const std::uint64_t off =
        (fn_va >= 0x800000000ULL && fn_va < 0x806000000ULL) ? (fn_va - 0x800000000ULL) : fn_va;
    auto update_max = [](std::atomic<std::uint64_t>& dst, std::uint64_t v) noexcept {
        std::uint64_t cur = dst.load(std::memory_order_relaxed);
        while (v > cur && !dst.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
        }
    };
    std::uint32_t cnt = mx.par_count.load(std::memory_order_acquire);
    for (std::uint32_t i = 0; i < cnt && i < BbSections::MainXRay::MaxParTasks; ++i) {
        if (mx.par_fn_off[i] == off) {
            mx.par_tot_cycles[i].fetch_add(cycles, std::memory_order_relaxed);
            if (worker_id == 0) {
                mx.par_t0_cycles[i].fetch_add(cycles, std::memory_order_relaxed);
            }
            mx.par_calls[i].fetch_add(1ULL, std::memory_order_relaxed);
            mx.par_items[i].fetch_add(items, std::memory_order_relaxed);
            update_max(mx.par_max_cycles[i], cycles);
            return;
        }
    }
    static std::mutex s_par_mu;
    std::lock_guard<std::mutex> lk(s_par_mu);
    cnt = mx.par_count.load(std::memory_order_relaxed);
    for (std::uint32_t i = 0; i < cnt && i < BbSections::MainXRay::MaxParTasks; ++i) {
        if (mx.par_fn_off[i] == off) {
            mx.par_tot_cycles[i].fetch_add(cycles, std::memory_order_relaxed);
            if (worker_id == 0) {
                mx.par_t0_cycles[i].fetch_add(cycles, std::memory_order_relaxed);
            }
            mx.par_calls[i].fetch_add(1ULL, std::memory_order_relaxed);
            mx.par_items[i].fetch_add(items, std::memory_order_relaxed);
            update_max(mx.par_max_cycles[i], cycles);
            return;
        }
    }
    if (cnt < BbSections::MainXRay::MaxParTasks) {
        mx.par_fn_off[cnt] = off;
        mx.par_tot_cycles[cnt].store(cycles, std::memory_order_relaxed);
        mx.par_t0_cycles[cnt].store(worker_id == 0 ? cycles : 0ULL, std::memory_order_relaxed);
        mx.par_calls[cnt].store(1ULL, std::memory_order_relaxed);
        mx.par_items[cnt].store(items, std::memory_order_relaxed);
        mx.par_max_cycles[cnt].store(cycles, std::memory_order_relaxed);
        mx.par_count.store(cnt + 1u, std::memory_order_release);
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later
#include "common/types.h"
#include "bbport_guest_hooks.h"
#include "bbport_settings.h"
#include "bbport_sections.h"
#include "bbport_guest_code.h"
#include "bbport_heap_sites.h"
#include "bbport_toggles.h"
#include "bbport_fx_init_clear.h"
#include "bbport_gparam_lerp_fix.h"
#include "bbport_effect_flags.h"
#include "bbport_camera_follow.h"
#include "bbport_ladder_smooth.h"
#include "bbport_frame_rate.h"
#include "bbport_crash_blackbox.h"
#include "bbport_portrait_remaster.h"
#include "platform/gnm/gnm.h"
#include "upscale/ui_composition.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

#include <algorithm>
#include <array>
#include <bit>
#include <atomic>
#include "bbport_guest_code_hooks.h"
#include <cmath>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <sys/mman.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>
#include <utility>

extern "C" void runtime_memory_note_write(uintptr_t address, uint64_t size);
extern "C" bool BbLookupMappedEnd(uint64_t address, uintptr_t& out_end);
extern "C" void runtime_re_watch(uint64_t address);
extern "C" int runtime_pad_prompt_device(void);

namespace BbGuestHooks {
namespace {
using u64 = std::uint64_t;
using u8 = std::uint8_t;
constexpr u64 ImageBase = 0x800000000ull;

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

using BbGuestCode::Emitter;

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
extern "C" int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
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
            int want = (flag.effect == 4)
                           ? (BbSettings::GuestGameAaWanted() ? 1 : 0)
                           : (settings.effects[flag.effect].load(std::memory_order_relaxed) ? 1 : 0);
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

/// The free camera (the community patch "Restore Debug Camera", Lance McDonald's: hold Cross and
/// press L3). Its code (0x1de3329..) keeps the mode in the camera manager (r12): byte +0xc4 is 1
/// while the free camera is on (+0x150 of r13: the player is locked in the first mode, free in
/// the second). The probe copies r12 out at the check that runs every update of that code
/// (0x1de344c: cmp byte [r12 + 0xc4], 1); the mouse then drives the free camera's right stick
/// instead of the follow camera's own turn. Only installed where the patch is in place.
alignas(8) std::atomic<u64> free_camera_manager{0};

bool InstallFreeCameraProbe() {
    constexpr u64 offset = 0x1de344c;
    static constexpr std::array<u8, 9> code = {0x41, 0x80, 0xbc, 0x24, 0xc4, 0x00, 0x00, 0x00, 0x01};
    const u64 address = ImageBase + offset;
    if (std::memcmp(reinterpret_cast<const void*>(address), code.data(), code.size())) {
        return false; // the patch is off (or other code there)
    }
    Emitter e;
    e.Bytes({0x9c, 0x50});                         // pushfq; push rax
    e.Bytes({0x48, 0xb8});                         // movabs rax, &free_camera_manager
    e.U64(reinterpret_cast<u64>(&free_camera_manager));
    e.Bytes({0x4c, 0x89, 0x20});                   // mov [rax], r12
    e.Bytes({0x58, 0x9d});                         // pop rax; popfq
    for (const u8 b : code) {
        e.Bytes({b});                              // the check itself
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

/// Aspect ratio on the fly. The camera manager (0x1436b..) copies the active camera's projection
/// parameters into the current camera every frame (+0x50 vertical field of view, +0x54 aspect
/// ratio, +0x58 near, +0x5c far: four plain copies, and a blend of two cameras, one of them per
/// update); the projection (0x1d16830), the culling and the HUD's markers read them there. After the
/// copy the output's aspect ratio replaces the game's 1.777 when one is set (SetDisplayAspect): a
/// wider output sees more to the sides at the same height; a taller one keeps the width and sees
/// more above and below (the field of view widened: 2 atan(tan(fov / 2) * 16:9 / aspect), x87).
/// Nothing of the game's own code is changed but the jump.
alignas(8) std::atomic<std::uint32_t> camera_aspect_bits{0}; ///< float bits; 0: the game's
alignas(8) std::atomic<u64> camera_state{0};                   ///< the current camera (rbx there)
struct alignas(8) FovScale {
    std::atomic<std::uint32_t> bits{0}; ///< float: the tangent's factor; 0: the game's field of view
    float half = 0.5f;
};
FovScale camera_fov_scale;
struct ParamStore {
    u64 offset;
    std::array<u8, 5> code; ///< the store the jump covers (no RIP-relative operand)
};
constexpr std::array<ParamStore, 5> CameraParamStores = {{
    {0x1436c2c, {0xc5, 0xfa, 0x11, 0x43, 0x5c}}, // vmovss %xmm0, 0x5c(%rbx): the follow camera
    {0x1436d8a, {0xc5, 0xfa, 0x11, 0x43, 0x5c}},
    {0x1436e68, {0xc5, 0xf8, 0x11, 0x4b, 0x50}}, // vmovups %xmm1, 0x50(%rbx): a blend of two
    {0x1436eec, {0xc5, 0xfa, 0x11, 0x43, 0x5c}},
    {0x1436f4b, {0xc5, 0xfa, 0x11, 0x43, 0x5c}},
}};

int InstallCameraAspectHooks() {
    int installed = 0;
    for (const auto& site : CameraParamStores) {
        const u64 address = ImageBase + site.offset;
        if (std::memcmp(reinterpret_cast<const void*>(address), site.code.data(), site.code.size())) {
            continue;
        }
        Emitter e;
        for (const u8 b : site.code) {
            e.Bytes({b});
        }
        e.Bytes({0x9c, 0x50});                         // pushfq; push rax
        e.Bytes({0x48, 0xb8});                         // movabs rax, &camera_state
        e.U64(reinterpret_cast<u64>(&camera_state));
        e.Bytes({0x48, 0x89, 0x18});                   // mov [rax], rbx
        e.Bytes({0x48, 0xb8});                         // movabs rax, &camera_aspect_bits
        e.U64(reinterpret_cast<u64>(&camera_aspect_bits));
        e.Bytes({0x8b, 0x00});                         // mov eax, [rax]
        e.Bytes({0x85, 0xc0, 0x74, 0x03});             // test eax, eax; je over the store
        e.Bytes({0x89, 0x43, 0x54});                   // mov [rbx + 0x54], eax
        e.Bytes({0x48, 0xb8});                         // movabs rax, &camera_fov_scale
        e.U64(reinterpret_cast<u64>(&camera_fov_scale));
        e.Bytes({0x83, 0x38, 0x00, 0x74, 0x15});       // cmp dword [rax], 0; je over the x87 part
        e.Bytes({0xd9, 0x43, 0x50});                   // fld dword [rbx + 0x50]: fov
        e.Bytes({0xd8, 0x48, 0x04});                   // fmul dword [rax + 4]: fov / 2
        e.Bytes({0xd9, 0xf2, 0xdd, 0xd8});             // fptan; fstp st0 (its 1.0)
        e.Bytes({0xd8, 0x08});                         // fmul dword [rax]: tan * factor
        e.Bytes({0xd9, 0xe8, 0xd9, 0xf3});             // fld1; fpatan: atan(tan * factor)
        e.Bytes({0xd8, 0xc0});                         // fadd st0, st0
        e.Bytes({0xd9, 0x5b, 0x50});                   // fstp dword [rbx + 0x50]
        e.Bytes({0x58, 0x9d});                         // pop rax; popfq
        e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
        e.U64(address + site.code.size());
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

/// The HUD's markers over characters (lock-on, enemies' health bars, damage numbers): projected
/// with the current camera, then placed in the game's 1920x1080 UI by `* (0.5, -0.5, ..) +
/// (0.5, 0.5, ..)` (three places), and drawn with the UI. The port puts the UI in the middle of a
/// wider (taller) output at its height (width): there a marker's 0.5 becomes 0.5 * output aspect /
/// 16:9 (16:9 / aspect for y), so it lands where its character is. The detour multiplies by the
/// port's vector instead of the game's constant; a marker past the UI's edges is hidden by the
/// game itself, as off screen.
struct MarkerSite {
    u64 offset;
    u64 scale, bias; ///< the constants the two instructions read
};
constexpr std::array<MarkerSite, 3> MarkerSites = {{
    {0x1644379, 0x48f9a00, 0x48f9a10},
    {0x1644c45, 0x48f9a60, 0x48f9a70},
    {0x16452b7, 0x48f9ad0, 0x48f9ae0},
}};
struct alignas(16) MarkerScale {
    float game[4];                     ///< the game's constant
    std::atomic<std::uint32_t> now[4]; ///< what the detour multiplies by
};
std::array<MarkerScale, MarkerSites.size()> marker_scales{};
std::atomic<int> marker_sites{0};
std::atomic<float> marker_kx{1.0f}, marker_ky{1.0f}; ///< SetDisplayAspect's, kept for a later install

void UpdateMarkerScales() {
    const float kx = marker_kx.load(std::memory_order_relaxed), ky = marker_ky.load(std::memory_order_relaxed);
    for (MarkerScale& m : marker_scales) {
        const float now[4] = {m.game[0] * kx, m.game[1] * ky, m.game[2], m.game[3]};
        for (int c = 0; c < 4; ++c) {
            std::uint32_t v;
            std::memcpy(&v, &now[c], 4);
            m.now[c].store(v, std::memory_order_relaxed);
        }
    }
}

/// `vmulps disp(%rip), %xmm0, %xmm0; vaddps disp(%rip), %xmm0, %xmm0` reading `scale`, `bias`.
bool MarkerCodeAt(u64 offset, u64 scale, u64 bias) {
    const auto* p = reinterpret_cast<const u8*>(ImageBase + offset);
    const auto reads = [&](int at, u8 opcode, u64 target) {
        std::int32_t disp;
        std::memcpy(&disp, p + at + 4, 4);
        return p[at] == 0xc5 && p[at + 1] == 0xf8 && p[at + 2] == opcode && p[at + 3] == 0x05 &&
               offset + at + 8 + disp == target;
    };
    return reads(0, 0x59, scale) && reads(8, 0x58, bias);
}

int InstallMarkerHooks() {
    int installed = 0;
    for (std::size_t i = 0; i < MarkerSites.size(); ++i) {
        const MarkerSite& site = MarkerSites[i];
        if (!MarkerCodeAt(site.offset, site.scale, site.bias)) {
            continue;
        }
        MarkerScale& m = marker_scales[i];
        std::memcpy(m.game, reinterpret_cast<const void*>(ImageBase + site.scale), sizeof(m.game));
        UpdateMarkerScales();
        const u64 address = ImageBase + site.offset;
        Emitter e;
        e.Bytes({0x50});                               // push rax
        e.Bytes({0x48, 0xb8});                         // movabs rax, &now
        e.U64(reinterpret_cast<u64>(&m.now));
        e.Bytes({0xc5, 0xf8, 0x59, 0x00});             // vmulps xmm0, xmm0, [rax]
        e.Bytes({0x48, 0xb8});                         // movabs rax, the game's bias
        e.U64(ImageBase + site.bias);
        e.Bytes({0xc5, 0xf8, 0x58, 0x00});             // vaddps xmm0, xmm0, [rax]
        e.Bytes({0x58});                               // pop rax
        e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
        e.U64(address + 16);
        const u64 stub = PlaceStub(e);
        std::uint32_t rel = 0;
        if (!stub || !Rel32To(address + 5, stub, rel)) {
            continue;
        }
        // The rest of the two instructions: traps (the jump returns past them).
        const long page_size = sysconf(_SC_PAGESIZE);
        void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
        mprotect(page, (address + 16) - reinterpret_cast<u64>(page), PROT_READ | PROT_WRITE | PROT_EXEC);
        auto* code = reinterpret_cast<u8*>(address);
        code[0] = 0xcc;
        std::memset(code + 5, 0xcc, 11);
        mprotect(page, (address + 16) - reinterpret_cast<u64>(page), Core::GuestCodeProtection());
        WriteJumpOverTrap(address, 0xe9, rel);
        ++installed;
    }
    marker_sites.store(installed, std::memory_order_relaxed);
    return installed;
}

/// The HUD anchored to the output's edges. The game lays its HUD (menu/fe.gfx, Scaleform) out for
/// 1920x1080: on a wider output the port draws that screen in the middle, and its edges would stay
/// there. The HUD's groups are moved instead, as the game moves its own clips: through the
/// movie's members (GFx::Value, ObjectInterface::SetMember "x"/"y") from the thread the HUD lives
/// on. The bars, items and gauges (PlayerHUD) go to the left edge, blood echoes and insight
/// (PlayerHUD.Soul, .HeroPoint) and the autosave icon to the right; on a taller output the top
/// ones go up and the boss bar down. BB_HUD_ANCHOR=0 keeps them in the 16:9 middle.
/// GFx::Value as this build has it (the game's own copies: 0x1adb830, its path lookup 0x1f68aa5).
/// A managed value is linked into its ObjectInterface's list (AddRef 0x2f15b0, Release 0x2f1640).
struct GfxValue {
    u64 links[2] = {~u64(0), ~u64(0)};
    void* object_interface = nullptr;
    std::uint32_t type = 0, pad = 0;
    union {
        double number;
        void* data;
    } value{};
    u64 aux = 0;
};
static_assert(sizeof(GfxValue) == 0x30);
constexpr std::uint32_t GfxManaged = 0x40, GfxNumber = 5, GfxDisplayObject = 10;
/// ObjectInterface's methods in Scaleform 4's order: AddRef, Release, HasMember, GetMember
/// (the slot the game's path lookup calls), SetMember.
constexpr std::size_t SlotAddRef = 0x10, SlotRelease = 0x18, SlotGetMember = 0x28, SlotSetMember = 0x30;
using GfxRefFn = void (PS4_SYSV_ABI*)(void* oi, GfxValue* value, void* data);
using GfxGetFn = bool (PS4_SYSV_ABI*)(void* oi, void* data, const char* name, GfxValue* out, bool isdobj);
using GfxSetFn = bool (PS4_SYSV_ABI*)(void* oi, void* data, const char* name, const GfxValue* value, bool isdobj);
template <typename F>
F GfxMethod(void* oi, std::size_t slot) {
    return *reinterpret_cast<F*>(*reinterpret_cast<u8**>(oi) + slot);
}
bool GfxIsObject(const GfxValue& v) {
    return v.object_interface && (v.type & 0x8c) == 8;
}
void GfxRelease(GfxValue& v) {
    if (v.object_interface && (v.type & GfxManaged)) {
        GfxMethod<GfxRefFn>(v.object_interface, SlotRelease)(v.object_interface, &v, v.value.data);
    }
    v = GfxValue{};
}
/// `object`'s member `name` into `out` (released by the caller), false if none.
bool GfxGet(const GfxValue& object, const char* name, GfxValue& out) {
    out = GfxValue{};
    if (!GfxIsObject(object)) return false;
    const bool isdobj = (object.type & 0x8f) == GfxDisplayObject;
    return GfxMethod<GfxGetFn>(object.object_interface, SlotGetMember)(object.object_interface,
                                                                       object.value.data, name, &out, isdobj);
}
bool GfxGetNumber(const GfxValue& object, const char* name, double& number) {
    GfxValue v;
    const bool ok = GfxGet(object, name, v) && (v.type & 0x8f) == GfxNumber;
    if (ok) number = v.value.number;
    GfxRelease(v);
    return ok;
}
bool GfxSetNumber(const GfxValue& object, const char* name, double number) {
    if (!GfxIsObject(object)) return false;
    GfxValue v;
    v.type = GfxNumber;
    v.value.number = number;
    const bool isdobj = (object.type & 0x8f) == GfxDisplayObject;
    return GfxMethod<GfxSetFn>(object.object_interface, SlotSetMember)(object.object_interface,
                                                                       object.value.data, name, &v, isdobj);
}

/// The game's in-game screen (vtable 0x539c988) updates once a frame (0x1bf9e10: rdi the screen,
/// xmm0 the frame time) and makes its HUD there on first use: the HUD (a value wrapper, its
/// movie's root GFx::Value at +0x30) at screen + 0xa80. The groups are moved from that update,
/// through values got and released within it: nothing of a movie is kept past its frame (the HUD
/// movie is unloaded with areas, and its ObjectInterface with it).
constexpr u64 HudFrameSite = 0x1bf9e10;
constexpr unsigned char HudFrameCode[6] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57}; // push rbp; mov rbp, rsp; push r15
constexpr u64 ScreenHudOffset = 0xa80;
constexpr u64 HudWrapperVtable = 0x539a070; ///< the value wrapper's (0x539a060 + 0x10)
std::atomic<float> hud_dx{0.0f}, hud_dy{0.0f}; ///< the shift for an edge, in the HUD's pixels
std::atomic<bool> hud_anchor_on{true};
std::atomic<bool> hud_dx_env_override{false};
/// A HUD group: its parent (0 root, 1 PlayerHUD), name and how it follows the edges (x by dx,
/// y by dy), and where the game put it.
struct HudItem {
    int parent;
    const char* name;
    float fx, fy;
    double base_x = 0, base_y = 0;
    double set_x = 0, set_y = 0; ///< what the port set last
    bool known = false;
};
std::array<HudItem, 5> hud_items = {{
    {0, "PlayerHUD", -1.0f, -1.0f},
    {1, "Soul", 2.0f, 0.0f}, // in PlayerHUD: twice, for its move to the left
    {1, "HeroPoint", 2.0f, 0.0f},
    {0, "AutoSaveIcon", 1.0f, -1.0f},
    {0, "BossTop", 0.0f, 1.0f},
}};

/// Each frame, from the game's screen update: the HUD groups where the output's edges are.
void PS4_SYSV_ABI HudFrame(u64 screen) {
    const u64 hud = screen ? *reinterpret_cast<const u64*>(screen + ScreenHudOffset) : 0;
    if (!hud) {
        return;
    }
    if (*reinterpret_cast<const u64*>(hud) != ImageBase + HudWrapperVtable) {
        static bool told = false;
        if (!told) {
            told = true;
            std::printf("HUD: unexpected object at the screen's HUD: not anchored\n");
        }
        return;
    }
    const GfxValue& root = *reinterpret_cast<const GfxValue*>(hud + 0x30);
    static u64 last_hud = 0;
    static unsigned frames = 0;
    static float applied_dx = 0.0f, applied_dy = 0.0f;
    static bool mod_probed = false;
    static bool mod_preshifted_x = false;
    static bool mod_preshifted_y = false;
    if (hud != last_hud) {
        last_hud = hud; // a new HUD (another area): where the game put its groups is read again
        for (HudItem& item : hud_items) item.known = false;
        mod_probed = false;
        mod_preshifted_x = false;
        mod_preshifted_y = false;
        static bool told = false;
        if (!told) {
            told = true;
            std::printf("HUD: anchored to the output's edges%s\n", hud_anchor_on ? "" : " off (BB_HUD_ANCHOR=0)");
        }
    }
    const bool dx_override = hud_dx_env_override.load(std::memory_order_relaxed);
    const float raw_dx = hud_anchor_on ? hud_dx.load(std::memory_order_relaxed) : 0.0f;
    const float raw_dy = hud_anchor_on ? hud_dy.load(std::memory_order_relaxed) : 0.0f;
    float dx = (mod_preshifted_x && !dx_override) ? 0.0f : raw_dx;
    float dy = mod_preshifted_y ? 0.0f : raw_dy;
    bool all_known = mod_probed;
    for (const HudItem& item : hud_items) all_known = all_known && item.known;
    // Rechecked every half second: the game may put a group back itself.
    if (dx == applied_dx && dy == applied_dy && all_known && ++frames % 32 != 0) {
        return;
    }
    if (!GfxIsObject(root)) {
        return;
    }
    GfxValue player;
    GfxGet(root, "PlayerHUD", player);
    if (!mod_probed && GfxIsObject(player)) {
        double px = 0.0, py = 0.0;
        if (GfxGetNumber(player, "x", px) && GfxGetNumber(player, "y", py)) {
            double hpx = 0.0, sx = 0.0, by = 0.0;
            bool has_hp = false, has_soul = false, has_boss = false;
            GfxValue hp_clip, soul_clip, boss_clip;
            if (GfxGet(player, "HP", hp_clip) && GfxIsObject(hp_clip)) {
                has_hp = GfxGetNumber(hp_clip, "x", hpx);
            }
            GfxRelease(hp_clip);
            if (GfxGet(player, "Soul", soul_clip) && GfxIsObject(soul_clip)) {
                has_soul = GfxGetNumber(soul_clip, "x", sx);
            }
            GfxRelease(soul_clip);
            if (GfxGet(root, "BossTop", boss_clip) && GfxIsObject(boss_clip)) {
                has_boss = GfxGetNumber(boss_clip, "y", by);
            }
            GfxRelease(boss_clip);

            const auto probe = Vulkan::UiComposition::DetectPreShiftedHud(
                px, py, has_hp, hpx, has_soul, sx, has_boss, by);
            mod_probed = true;
            mod_preshifted_x = probe.preshifted_x;
            mod_preshifted_y = probe.preshifted_y;
            if ((mod_preshifted_x && raw_dx > 0.5f && !dx_override) ||
                (mod_preshifted_y && raw_dy > 0.5f)) {
                static bool told_mod = false;
                if (!told_mod) {
                    told_mod = true;
                    std::printf("HUD: pre-shifted ultrawide fe.gfx detected (PlayerHUD.x=%.1f, "
                                "baked shift L=%.0f R=%.0f) - skipping duplicate edge anchor\n",
                                px, probe.left_shift, probe.right_shift);
                }
            }
            dx = (mod_preshifted_x && !dx_override) ? 0.0f : raw_dx;
            dy = mod_preshifted_y ? 0.0f : raw_dy;
        }
    }
    for (HudItem& item : hud_items) {
        GfxValue clip;
        if (!GfxGet(item.parent ? player : root, item.name, clip) || !GfxIsObject(clip)) {
            GfxRelease(clip);
            continue;
        }
        double x = 0, y = 0;
        if (GfxGetNumber(clip, "x", x) && GfxGetNumber(clip, "y", y)) {
            // Positions are in twips (1/20 pixel): a read back is that close.
            const auto moved = [](double a, double b) { return std::abs(a - b) > 0.06; };
            if (!item.known || moved(x, item.set_x) || moved(y, item.set_y)) {
                item.base_x = x; // first seen, or moved by the game since
                item.base_y = y;
                item.known = true;
            }
            const double nx = item.base_x + item.fx * dx, ny = item.base_y + item.fy * dy;
            if (moved(nx, x)) GfxSetNumber(clip, "x", nx);
            if (moved(ny, y)) GfxSetNumber(clip, "y", ny);
            double check_x = nx, check_y = ny;
            GfxGetNumber(clip, "x", check_x);
            GfxGetNumber(clip, "y", check_y);
            item.set_x = check_x;
            item.set_y = check_y;
            if (moved(check_x, nx) || moved(check_y, ny)) {
                static bool told = false;
                if (!told) {
                    told = true;
                    std::printf("HUD: %s did not take its place (%.1f, %.1f instead of %.1f, %.1f)\n",
                                item.name, check_x, check_y, nx, ny);
                }
            }
        }
        GfxRelease(clip);
    }
    GfxRelease(player);
    applied_dx = dx;
    applied_dy = dy;
}

/// The game's UI (Scaleform movies) for the output's aspect ratio. The menu system sets each movie's
/// viewport every frame (0x1f59100 -> MovieImpl::SetViewport 0x1f510, a GFx::Viewport on its
/// stack: buffer 1920x1080, the movie's view mode ShowAll, centred). Given the output's pixel
/// aspect ratio (Viewport::AspectRatio: (output width / height) / 16:9), a movie shows its 16:9
/// screen in the middle of a wider (taller) view, squeezed into the 1920x1080 frame, which the
/// output stretches back (UiComposition::Scale): what lies past the game's screen (the HUD's
/// groups at the edges) is drawn, not culled. BB_RE_VIEWPORT=1 logs the calls.
constexpr u64 SetViewportSite = 0x1f510;
std::atomic<float> gfx_pixel_aspect{1.0f};
void PS4_SYSV_ABI ViewportAdjust(u64 movie, u64 viewport, u64 caller) {
    auto* v = reinterpret_cast<std::int32_t*>(viewport);
    static const bool trace = [] {
        const char* env = std::getenv("BB_RE_VIEWPORT");
        return env && env[0] == '1';
    }();
    if (trace) {
        static std::atomic<int> calls{0};
        float scale, aspect;
        std::memcpy(&scale, v + 11, 4);
        std::memcpy(&aspect, v + 12, 4);
        if (++calls <= 24) {
            std::printf("Viewport: movie %#llx from %#llx: buffer %dx%d at %d,%d %dx%d scissor %d,%d %dx%d "
                        "flags %#x scale %.3f aspect %.3f; mode %d align %d\n",
                        (unsigned long long)movie, (unsigned long long)(caller - ImageBase), v[0], v[1], v[2],
                        v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], double(scale), double(aspect),
                        *reinterpret_cast<const int*>(movie + 0xe8), *reinterpret_cast<const int*>(movie + 0xec));
        }
    }
    // The game's full-screen movies (1920x1080 in a 1920x1080 frame) only.
    if (v[0] == 1920 && v[1] == 1080 && v[2] == 0 && v[3] == 0 && v[4] == 1920 && v[5] == 1080) {
        const float aspect = gfx_pixel_aspect.load(std::memory_order_relaxed);
        std::memcpy(v + 12, &aspect, 4);
    }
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

bool InstallViewportHook() {
    const u64 address = ImageBase + SetViewportSite;
    if (std::memcmp(reinterpret_cast<const void*>(address), HudFrameCode, sizeof(HudFrameCode))) {
        return false;
    }
    Emitter e;
    e.SaveVolatile();
    e.SaveXmm();
    e.Bytes({0x49, 0x8b, 0x54, 0x24, 0x50}); // mov rdx, [r12 + 80]: the return address
    e.CallAbs(reinterpret_cast<const void*>(&ViewportAdjust));
    e.RestoreXmm();
    e.RestoreVolatile();
    for (const unsigned char b : HudFrameCode) e.Bytes({b});
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00});
    e.U64(address + sizeof(HudFrameCode));
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) return false;
    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
    mprotect(page, (address + 6) - reinterpret_cast<u64>(page), PROT_READ | PROT_WRITE | PROT_EXEC);
    reinterpret_cast<u8*>(address)[0] = 0xcc;
    reinterpret_cast<u8*>(address)[5] = 0xcc;
    mprotect(page, (address + 6) - reinterpret_cast<u64>(page), Core::GuestCodeProtection());
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// The detour at the screen update's entry: the registers (xmm0: its frame time) kept around
/// the call, then its first instructions and a jump back.
bool InstallHudHook() {
    const u64 address = ImageBase + HudFrameSite;
    if (std::memcmp(reinterpret_cast<const void*>(address), HudFrameCode, sizeof(HudFrameCode))) {
        return false;
    }
    Emitter e;
    e.SaveVolatile(); // rdi (the screen) is kept as it is
    e.SaveXmm();
    e.CallAbs(reinterpret_cast<const void*>(&HudFrame));
    e.RestoreXmm();
    e.RestoreVolatile();
    for (const unsigned char b : HudFrameCode) e.Bytes({b});
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(address + sizeof(HudFrameCode));
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) return false;
    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
    mprotect(page, (address + 6) - reinterpret_cast<u64>(page), PROT_READ | PROT_WRITE | PROT_EXEC);
    reinterpret_cast<u8*>(address)[0] = 0xcc;
    reinterpret_cast<u8*>(address)[5] = 0xcc;
    mprotect(page, (address + 6) - reinterpret_cast<u64>(page), Core::GuestCodeProtection());
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// Native mouse look. The follow camera's update (0x143ac60, rdi the camera) derives its angles
/// from where the camera is around the player each frame, pitch at +0x140 and yaw at +0x144; in
/// its normal mode 0x143cde0..0x143cdf0 makes xmm1 = camera stick * turn speed * frame time, the
/// increment 0x143cdf0 adds to (pitch, yaw) before the game wraps the yaw and clamps the pitch,
/// and the camera is then placed from them. The detour adds the mouse's turn since the last update
/// (radians, taken and cleared atomically) to that increment: the mouse turns the camera as far as
/// it moved, with none of the stick's dead zone, response curve, acceleration or top speed.
constexpr u64 LookSite = 0x143cde0;
constexpr unsigned char LookSiteCode[16] = {0xc5, 0xa8, 0x59, 0xc9,                         // vmulps xmm1, xmm10, xmm1
                                            0xc5, 0xf8, 0x28, 0x95, 0x10, 0xfc, 0xff, 0xff, // vmovaps xmm2, [rbp - 0x3f0]
                                            0xc5, 0xe8, 0x59, 0xc9};                        // vmulps xmm1, xmm2, xmm1
alignas(8) std::atomic<u64> look_delta{0}; ///< (pitch, yaw) as two floats, taken by the detour
std::atomic<bool> look_installed{false};
std::atomic<long long> look_since_ms{0}; ///< when look_delta last went from empty to not

bool InstallLookHook() {
    const u64 address = ImageBase + LookSite;
    if (std::memcmp(reinterpret_cast<const void*>(address), LookSiteCode, sizeof(LookSiteCode))) {
        return false;
    }
    Emitter e;
    for (const u8 b : LookSiteCode) {
        e.Bytes({b}); // the three instructions the jump covers (no RIP-relative operand)
    }
    e.Bytes({0x50, 0x51});                         // push rax; push rcx
    e.Bytes({0x48, 0xb8});                         // movabs rax, &look_delta
    e.U64(reinterpret_cast<u64>(&look_delta));
    e.Bytes({0x31, 0xc9});                         // xor ecx, ecx
    e.Bytes({0x48, 0x87, 0x08});                   // xchg [rax], rcx: taken and cleared
    // A turn counts as camera input, as the stick does (0x143b8cc): else the update pulls the
    // pitch back to its rest angle (+0x150) at once, and the rest angle follows the new pitch.
    e.Bytes({0x48, 0x85, 0xc9});                   // test rcx, rcx
    e.Bytes({0x74, 0x1d});                         // je past the three stores (29 bytes)
    e.Bytes({0xc7, 0x85, 0x3c, 0xfc, 0xff, 0xff, 0x01, 0x00, 0x00, 0x00}); // mov dword [rbp - 0x3c4], 1
    e.Bytes({0x41, 0xc6, 0x85, 0x5c, 0x01, 0x00, 0x00, 0x01});             // mov byte [r13 + 0x15c], 1
    e.Bytes({0x41, 0xc7, 0x85, 0x54, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}); // mov dword [r13 + 0x154], 0
    e.Bytes({0xc4, 0xe1, 0xf9, 0x6e, 0xd1});       // vmovq xmm2, rcx (xmm2 is dead here)
    e.Bytes({0xc5, 0xf0, 0x58, 0xca});             // vaddps xmm1, xmm1, xmm2
    e.Bytes({0x59, 0x58});                         // pop rcx; pop rax
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(address + sizeof(LookSiteCode));
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// BB_RE_ANALOG=1 (reverse engineering): the pad device's analog getter (0x26917d0: rdi the
/// device, esi the axis, the value at [rdi + 0x1e4 + 4 * axis]) goes through AnalogProbe, which
/// counts who asks for the right stick (axes 2 and 3) by return address, every 5 s.
constexpr u64 AnalogGetter = 0x26917d0;
constexpr unsigned char AnalogGetterCode[6] = {0xc5, 0xf8, 0x57, 0xc0, 0x83, 0xfe};
struct ProbeSlot {
    std::atomic<u64> key{0}, count{0};
};
std::array<ProbeSlot, 256> probe_slots;
std::atomic<long long> probe_printed{0};

std::atomic<u64> probe_virtual[4]{}; // axis 2/3 at 0x2698deb: r13 (the virtual index), the array
std::atomic<u64> probe_calls{0};

float PS4_SYSV_ABI AnalogProbe(const u8* device, int axis, u64 ret, u64 caller_r13) {
    static std::atomic<u64> targets[2]{}; // bit set of the virtual indices (< 64 + 64) per axis
    static std::atomic<u64> targets_high[2]{};
    if (ret == ImageBase + 0x2698deb && (axis == 2 || axis == 3)) {
        const u64 index = caller_r13 & 0xffffffff;
        if (index < 64) {
            targets[axis - 2].fetch_or(u64(1) << index, std::memory_order_relaxed);
        } else if (index < 128) {
            targets_high[axis - 2].fetch_or(u64(1) << (index - 64), std::memory_order_relaxed);
        }
        probe_virtual[(axis - 2) * 2].store(caller_r13 & 0xffffffff, std::memory_order_relaxed);
        probe_virtual[(axis - 2) * 2 + 1].store(*reinterpret_cast<const u64*>(device + 0x100),
                                                std::memory_order_relaxed);
        // BB_RE_WATCH_VIRTUAL=1: the runtime's watchpoint on the virtual right stick X.
        static const bool watch_virtual = [] {
            const char* env = std::getenv("BB_RE_WATCH_VIRTUAL");
            return env && env[0] == '1';
        }();
        static const u64 watch_index = [] {
            const char* env = std::getenv("BB_RE_WATCH_INDEX");
            return env ? std::strtoull(env, nullptr, 0) : 62ull;
        }();
        if (watch_virtual && axis == 2 && (caller_r13 & 0xffffffff) == watch_index &&
            probe_calls.fetch_add(1) == 3000) {
            runtime_re_watch(*reinterpret_cast<const u64*>(device + 0x100) + 4 * (caller_r13 & 0xffffffff));
        }
    }
    const float value = unsigned(axis) <= 0x15 ? *reinterpret_cast<const float*>(device + 0x1e4 + 4 * axis)
                                                : 0.0f;
    if (axis == 2 || axis == 3) {
        const u64 key = (ret << 2) | u64(axis);
        for (std::size_t i = 0; i < probe_slots.size(); ++i) {
            auto& slot = probe_slots[((key * 0x9E3779B97F4A7C15ull >> 56) + i) & 255];
            u64 expected = 0;
            if (slot.key.load(std::memory_order_relaxed) == key ||
                slot.key.compare_exchange_strong(expected, key)) {
                slot.count.fetch_add(1, std::memory_order_relaxed);
                break;
            }
        }
    }
    const long long now = time(nullptr);
    long long printed = probe_printed.load(std::memory_order_relaxed);
    if (now - printed >= 5 && probe_printed.compare_exchange_strong(printed, now)) {
        std::printf("RE analog: right stick readers (return - image, axis: count):");
        for (auto& slot : probe_slots) {
            if (const u64 key = slot.key.load(); key != 0) {
                std::printf(" %#llx/%llu:%llu", (unsigned long long)((key >> 2) - ImageBase),
                            (unsigned long long)(key & 3),
                            (unsigned long long)slot.count.exchange(0));
            }
        }
        std::printf("; targets RX %#llx:%#llx RY %#llx:%#llx",
                    (unsigned long long)targets_high[0].load(), (unsigned long long)targets[0].load(),
                    (unsigned long long)targets_high[1].load(), (unsigned long long)targets[1].load());
        std::printf("; virtual: RX index %llu in %#llx, RY index %llu in %#llx\n",
                    (unsigned long long)probe_virtual[0].load(), (unsigned long long)probe_virtual[1].load(),
                    (unsigned long long)probe_virtual[2].load(), (unsigned long long)probe_virtual[3].load());
    }
    // BB_RE_ZERO_VIRTUAL=1: the virtual inputs fed from the right stick's X at 0x2698deb get 0.
    static const bool zero_virtual = [] {
        const char* env = std::getenv("BB_RE_ZERO_VIRTUAL");
        return env && env[0] == '1';
    }();
    if (zero_virtual && axis == 2 && ret == ImageBase + 0x2698deb) {
        return 0.0f;
    }
    return value;
}

/// The getter's first bytes become a jump to `mov rdx, [rsp]; mov rcx, r13; jmp AnalogProbe`
/// (a tail call).
bool InstallAnalogProbe() {
    const u64 address = ImageBase + AnalogGetter;
    if (std::memcmp(reinterpret_cast<const void*>(address), AnalogGetterCode, sizeof(AnalogGetterCode))) {
        return false;
    }
    Emitter e;
    e.Bytes({0x48, 0x8b, 0x14, 0x24});             // mov rdx, [rsp]
    e.Bytes({0x4c, 0x89, 0xe9});                   // mov rcx, r13 (the caller's)
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00}); // jmp [rip]
    e.U64(reinterpret_cast<u64>(&AnalogProbe));
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// BB_RE_CAMSTICK=1 (reverse engineering): who calls the shared stick getter 0x1fdcc90 (vtable
/// slot 0x38 of the input manipulators: two dead zones from 0x49292f0, then 0xf92690), by return
/// address, every 5 s.
constexpr u64 StickThunk = 0x1fdcc90;
constexpr unsigned char StickThunkCode[4] = {0xc5, 0xfa, 0x10, 0x05};
std::array<ProbeSlot, 64> stick_slots;
std::atomic<long long> stick_printed{0};
thread_local u64 stick_ids = 0; // the call's action pair (esi | edx << 32)
std::atomic<u64> stick_seen[4]{}; // pair, last result, pair, last result (the first two pairs)
void PS4_SYSV_ABI StickCaller(u64 ret, u64 first, u64 second, u64 caller_r12) {
    stick_ids = (first & 0xffffffff) | (second << 32);
    // BB_RE_WATCH_CAMIN=1: the runtime's watchpoint on the camera input the manipulator keeps
    // (0x1526750 stores the camera stick at r12 + 0x40 after the call returning to 0x15283e4).
    static const bool watch_camera_input = [] {
        const char* env = std::getenv("BB_RE_WATCH_CAMIN");
        return env && env[0] == '1';
    }();
    static std::atomic<u64> camera_calls{0};
    if (watch_camera_input && ret == ImageBase + 0x15283e4 && camera_calls.fetch_add(1) == 1000) {
        runtime_re_watch(caller_r12 + 0x40);
    }
    for (std::size_t i = 0; i < stick_slots.size(); ++i) {
        auto& slot = stick_slots[((ret * 0x9E3779B97F4A7C15ull >> 58) + i) & 63];
        u64 expected = 0;
        if (slot.key.load(std::memory_order_relaxed) == ret || slot.key.compare_exchange_strong(expected, ret)) {
            slot.count.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    const long long now = time(nullptr);
    long long printed = stick_printed.load(std::memory_order_relaxed);
    if (now - printed >= 5 && stick_printed.compare_exchange_strong(printed, now)) {
        for (int i = 0; i < 4; i += 2) {
            const u64 ids = stick_seen[i].load();
            const u64 v = stick_seen[i + 1].load();
            float x, y;
            const std::uint32_t lo = std::uint32_t(v), hi = std::uint32_t(v >> 32);
            std::memcpy(&x, &lo, 4);
            std::memcpy(&y, &hi, 4);
            std::printf("RE stick (%#llx, %#llx): %.3f %.3f\n", (unsigned long long)(ids & 0xffffffff),
                        (unsigned long long)(ids >> 32), x, y);
        }
        std::printf("RE stick getter callers (return - image: count):");
        for (auto& slot : stick_slots) {
            if (const u64 key = slot.key.load(); key != 0) {
                std::printf(" %#llx:%llu", (unsigned long long)(key - ImageBase),
                            (unsigned long long)slot.count.exchange(0));
            }
        }
        std::printf("\n");
    }
}

/// The getter's result (x, y in rax): noted per action pair, returned (to be changed later).
u64 PS4_SYSV_ABI StickResult(u64 result) {
    const u64 ids = stick_ids;
    for (int i = 0; i < 4; i += 2) {
        u64 expected = 0;
        if (stick_seen[i].load() == ids || stick_seen[i].compare_exchange_strong(expected, ids)) {
            if (result != 0 || stick_seen[i + 1].load() == 0) {
                stick_seen[i + 1].store(result);
            }
            break;
        }
    }
    return result;
}

bool InstallStickProbe() {
    const u64 address = ImageBase + StickThunk;
    if (std::memcmp(reinterpret_cast<const void*>(address), StickThunkCode, sizeof(StickThunkCode))) {
        return false;
    }
    std::uint32_t inner, outer;
    std::memcpy(&inner, reinterpret_cast<const void*>(ImageBase + 0x49292f0), 4);
    std::memcpy(&outer, reinterpret_cast<const void*>(ImageBase + 0x49292f4), 4);
    Emitter e;
    e.SaveVolatile();
    e.Bytes({0x49, 0x8b, 0x7c, 0x24, 0x50}); // mov rdi, [r12 + 0x50]: the return address (rsi, rdx: the pair)
    e.Bytes({0x49, 0x8b, 0x0c, 0x24});       // mov rcx, [r12]: the caller's r12
    e.CallAbs(reinterpret_cast<const void*>(&StickCaller));
    e.RestoreVolatile();
    e.Bytes({0xb8}); e.U32(inner);              // mov eax, inner
    e.Bytes({0xc5, 0xf9, 0x6e, 0xc0});          // vmovd xmm0, eax
    e.Bytes({0xb8}); e.U32(outer);              // mov eax, outer
    e.Bytes({0xc5, 0xf9, 0x6e, 0xc8});          // vmovd xmm1, eax
    e.Bytes({0x48, 0x83, 0xec, 0x08});          // sub rsp, 8 (the callee's alignment)
    e.CallAbs(reinterpret_cast<const void*>(ImageBase + 0xf92690));
    e.Bytes({0x48, 0x83, 0xc4, 0x08});          // add rsp, 8
    e.SaveVolatile();
    e.Bytes({0x48, 0x89, 0xc7});                // mov rdi, rax
    e.CallAbs(reinterpret_cast<const void*>(&StickResult));
    e.Bytes({0x49, 0x89, 0x44, 0x24, 0x48});    // mov [r12 + 0x48], rax: the saved rax
    e.RestoreVolatile();
    e.Bytes({0xc3});                            // ret
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

/// The follow camera's update (0x143ac60: rdi the camera; its angles at +0x140 and +0x144, from
/// the camera stick's x and y, in radians within [-pi, pi]). BB_RE_CAMERA=1 hooks its entry:
/// BB_RE_WATCH_CAMANGLE=1 watches +0x140 (who writes it), BB_RE_CAM_ADD=<radians> turns the camera
/// by that much each update (does writing the angle turn it?).
constexpr u64 CameraUpdate = 0x143ac60;
constexpr unsigned char CameraUpdateCode[6] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
constexpr u64 CameraDistTargetSite = BbCameraFollow::kDistTargetSiteVma;
constexpr unsigned char CameraDistTargetCode[9] = {0xc4, 0xc1, 0x7a, 0x10, 0x95, 0x88, 0x01, 0x00, 0x00};
constexpr u64 CameraFovTargetSite = BbCameraFollow::kFovTargetSiteVma;
constexpr unsigned char CameraFovTargetCode[6] = {0xc4, 0xc1, 0x7a, 0x10, 0x55, 0x50};
constexpr u64 CameraPivotSite = BbCameraFollow::kPivotSiteVma;
constexpr u64 CameraPivotResume = BbCameraFollow::kPivotResumeVma;
constexpr unsigned char CameraPivotCode[9] = {0xc4, 0xc1, 0x78, 0x29, 0x85, 0x90, 0x00, 0x00, 0x00};

BbCameraFollow::RuntimeState g_cam_follow_state{};
bool g_re_camera_enabled = false;

void PS4_SYSV_ABI CameraEntry(u8* camera) {
    static const bool watch_angle = [] {
        const char* env = std::getenv("BB_RE_WATCH_CAMANGLE");
        return env && env[0] == '1';
    }();
    static const float add = [] {
        const char* env = std::getenv("BB_RE_CAM_ADD");
        return env ? std::strtof(env, nullptr) : 0.0f;
    }();
    static std::atomic<u64> calls{0};
    const u64 n = calls.fetch_add(1, std::memory_order_relaxed);
    if (watch_angle && n == 1000) {
        runtime_re_watch(reinterpret_cast<u64>(camera) + 0x140);
    }
    if (add != 0.0f) {
        float& yaw = *reinterpret_cast<float*>(camera + 0x140);
        yaw += add;
        if (yaw > 3.14159265f) {
            yaw -= 6.28318531f;
        }
    }
    if (n % 2000 == 0) {
        std::printf("RE camera %p: angles %.3f %.3f\n", static_cast<void*>(camera),
                    *reinterpret_cast<float*>(camera + 0x140), *reinterpret_cast<float*>(camera + 0x144));
    }
}

BbLadderSmooth::RuntimeState g_ladder_smoother;

void PS4_SYSV_ABI LadderVisualYHook(u8* chr_ctrl, float* pos_xyz) {
    if (!chr_ctrl || !pos_xyz) {
        return;
    }
    const float dt = BbFrameRate::CurrentFramesPer30() * (1.0f / 30.0f);
    const float offset_y =
        g_ladder_smoother.UpdateAndGetOffset(chr_ctrl, pos_xyz[1], dt, BbFrameRate::FrameSeq());
    if (offset_y != 0.0f) {
        pos_xyz[1] += offset_y;
    }
}

bool InstallLadderSmoothHook() {
    if (!BbLadderSmooth::Enabled()) {
        return false;
    }
    const u64 site_addr = ImageBase + BbLadderSmooth::kWorldMatPosSiteVma;
    if (std::memcmp(reinterpret_cast<const void*>(site_addr),
                    BbLadderSmooth::kWorldMatPosCode,
                    sizeof(BbLadderSmooth::kWorldMatPosCode)) != 0) {
        return false;
    }
    Emitter e;
    // Execute the displaced store: vmovaps [rbp - 0xb0], xmm1
    e.Bytes({0xc5, 0xf8, 0x29, 0x8d, 0x50, 0xff, 0xff, 0xff});
    e.SaveVolatile();
    e.SaveXmm();
    e.Bytes({0x4c, 0x89, 0xf7});                         // mov rdi, r14 (ChrCtrl*)
    e.Bytes({0x48, 0x8d, 0xb5, 0x50, 0xff, 0xff, 0xff}); // lea rsi, [rbp - 0xb0] (visual pos xyz)
    e.CallAbs(reinterpret_cast<const void*>(&LadderVisualYHook));
    e.RestoreXmm();
    e.RestoreVolatile();
    e.JmpAbs(site_addr + sizeof(BbLadderSmooth::kWorldMatPosCode));

    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(site_addr + 5, stub, rel)) {
        return false;
    }

    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(site_addr & ~u64(page_size - 1));
    const std::size_t span =
        (site_addr + sizeof(BbLadderSmooth::kWorldMatPosCode)) - reinterpret_cast<u64>(page);
    mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
    reinterpret_cast<u8*>(site_addr)[0] = 0xcc;
    for (std::size_t i = 5; i < sizeof(BbLadderSmooth::kWorldMatPosCode); ++i) {
        reinterpret_cast<u8*>(site_addr)[i] = 0x90;
    }
    mprotect(page, span, Core::GuestCodeProtection());
    WriteJumpOverTrap(site_addr, 0xe9, rel);
    return true;
}

void PS4_SYSV_ABI CameraFollowEntryHook(u8* camera, u8* chr, float dt) {
    if (g_re_camera_enabled) {
        CameraEntry(camera);
    }
    g_ladder_smoother.NotePlayerChr(chr);
    const bool mouse_look_setting = BbSettings::Get().mouse_look.load(std::memory_order_relaxed);
    // Keep passive movement camera rotation (eye_shift_follow_ratio = 0.30f, matching PS4)
    // whenever the player is actively using a PlayStation (0) or Xbox/other (1) gamepad, even if
    // mouse_look remains enabled by default. Suppress it (1.0f) only while Mouse+KB (2) is active
    // so camera auto-tracking never fights manual mouse aim (refs #48).
    const int active_dev = runtime_pad_prompt_device();
    const bool mouse_look_active = mouse_look_setting && (active_dev == 2 || active_dev < 0);
    const int mode = BbSettings::Get().camera_follow_mode.load(std::memory_order_relaxed);
    g_cam_follow_state.PreUpdate(camera, dt, mouse_look_active, mode);
}

std::atomic<bool> g_in_moonside_lake{false};
std::atomic<u32> g_loc_packed_map{0u};
std::atomic<float> g_loc_px{0.0f};
std::atomic<float> g_loc_py{0.0f};
std::atomic<float> g_loc_pz{0.0f};
std::atomic<bool> g_loc_has_pos{false};
std::atomic<float> g_loc_cam_yaw_deg{0.0f};
std::atomic<float> g_loc_cam_pitch_deg{0.0f};
std::atomic<bool> g_loc_has_cam{false};
std::atomic<u64> g_loc_last_ms{0ull};

inline u64 SteadyNowMsLoc() noexcept {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

inline bool IsReadableGuestRange(u64 addr, u64 size) noexcept {
    if (addr < 0x10000ull || addr + size < addr) {
        return false;
    }
    if (addr >= ImageBase && (addr - ImageBase) + size <= 0x5800000ull) {
        return true;
    }
    return runtime_memory_is_mapped(addr, size) != 0;
}

u32 ReadCurrentPackedMapForHooks() noexcept {
    constexpr u64 kCurrentMapListPtr = 0x0553B148ull;
    constexpr u64 kMapEntryStride = 0xA0ull;
    const u64 map_list = *reinterpret_cast<const volatile u64*>(ImageBase + kCurrentMapListPtr);
    if (!IsReadableGuestRange(map_list, 0x28u)) {
        return 0u;
    }
    const std::int32_t index = *reinterpret_cast<const volatile std::int32_t*>(map_list + 0x20u);
    const u64 map_array = *reinterpret_cast<const volatile u64*>(map_list + 0x10u);
    if (index < 0 || !IsReadableGuestRange(map_array, 0x28u)) {
        return 0u;
    }
    const std::int32_t count = *reinterpret_cast<const volatile std::int32_t*>(map_array + 0x18u);
    const u64 entries = *reinterpret_cast<const volatile u64*>(map_array + 0x20u);
    if (index >= count || entries < 0x10000ull) {
        return 0u;
    }
    const u64 entry_addr = entries + static_cast<u64>(index) * kMapEntryStride;
    if (entry_addr < entries || !IsReadableGuestRange(entry_addr, 0x10u)) {
        return 0u;
    }
    return *reinterpret_cast<const volatile u32*>(entry_addr + sizeof(u64));
}

bool ReadLocalPlayerPhysicsPosForHooks(float& out_x, float& out_y, float& out_z) noexcept {
    constexpr u64 kWorldChrManPtr = 0x0553E878ull;
    const u64 chr_man = *reinterpret_cast<const volatile u64*>(ImageBase + kWorldChrManPtr);
    if (!IsReadableGuestRange(chr_man, 0x68u)) {
        return false;
    }
    const u64 player = *reinterpret_cast<const volatile u64*>(chr_man + 0x60u);
    if (!IsReadableGuestRange(player, 0x3B8u)) {
        return false;
    }
    const u64 modules = *reinterpret_cast<const volatile u64*>(player + 0x3B0u);
    if (!IsReadableGuestRange(modules, 0x70u)) {
        return false;
    }
    const u64 physics = *reinterpret_cast<const volatile u64*>(modules + 0x68u);
    if (!IsReadableGuestRange(physics, 0x1ECu)) {
        return false;
    }
    const float x = *reinterpret_cast<const volatile float*>(physics + 0x1E0u);
    const float y = *reinterpret_cast<const volatile float*>(physics + 0x1E4u);
    const float z = *reinterpret_cast<const volatile float*>(physics + 0x1E8u);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
        return false;
    }
    out_x = x;
    out_y = y;
    out_z = z;
    return true;
}

void PS4_SYSV_ABI CameraFollowPivotHook(u8* camera, const float* prev_pivot_rebased, float* xmm_area) {
    if (xmm_area) {
        BbCrashBlackBox::UpdatePlayerPosition(xmm_area[0], xmm_area[1], xmm_area[2]);
        // Moonside Lake (m32_00_00_00 = 0x20000000) sits at Y = -219.4 m (Upper Byrgenwerth >= +4.7 m).
        // Short-circuit on Y >= -120 m so 99.9% of the game incurs zero pointer reads.
        const bool in_moonside =
            (xmm_area[1] < -120.0f) && (ReadCurrentPackedMapForHooks() == 0x20000000u);
        g_in_moonside_lake.store(in_moonside, std::memory_order_relaxed);
        static u32 loc_tick_div = 0;
        if ((loc_tick_div++ & 15u) == 0u ||
            g_loc_packed_map.load(std::memory_order_relaxed) == 0u) {
            const u32 packed = ReadCurrentPackedMapForHooks();
            g_loc_packed_map.store(packed, std::memory_order_relaxed);
            float px = 0.0f, py = 0.0f, pz = 0.0f;
            if (packed != 0u && ReadLocalPlayerPhysicsPosForHooks(px, py, pz)) {
                g_loc_px.store(px, std::memory_order_relaxed);
                g_loc_py.store(py, std::memory_order_relaxed);
                g_loc_pz.store(pz, std::memory_order_relaxed);
                g_loc_has_pos.store(true, std::memory_order_relaxed);
            } else {
                g_loc_has_pos.store(false, std::memory_order_relaxed);
            }
            if (camera && IsReadableGuestRange(reinterpret_cast<u64>(camera), 0x148u)) {
                const auto* cam_layout =
                    reinterpret_cast<const BbCameraFollow::ChrExFollowCamLayout*>(camera);
                const float pitch_rad = cam_layout->angle_pitch;
                const float yaw_rad = cam_layout->angle_yaw;
                if (std::isfinite(pitch_rad) && std::isfinite(yaw_rad)) {
                    constexpr float kRadToDeg = 57.2957795f;
                    g_loc_cam_pitch_deg.store(pitch_rad * kRadToDeg, std::memory_order_relaxed);
                    g_loc_cam_yaw_deg.store(yaw_rad * kRadToDeg, std::memory_order_relaxed);
                    g_loc_has_cam.store(true, std::memory_order_relaxed);
                } else {
                    g_loc_has_cam.store(false, std::memory_order_relaxed);
                }
            } else {
                g_loc_has_cam.store(false, std::memory_order_relaxed);
            }
            g_loc_last_ms.store(SteadyNowMsLoc(), std::memory_order_relaxed);
        }
        const float ladder_vis_off_y = g_ladder_smoother.CurrentOffsetY();
        if (ladder_vis_off_y != 0.0f) {
            xmm_area[1] += ladder_vis_off_y;
        }
    }
    const int mode = BbSettings::Get().camera_follow_mode.load(std::memory_order_relaxed);
    g_cam_follow_state.ComputePivot(camera, prev_pivot_rebased, xmm_area, mode);
}

void PS4_SYSV_ABI CameraDistanceTargetHook(u8* raw_cam, float* xmm_area) {
    if (!raw_cam || !xmm_area) {
        return;
    }
    const int dist_pct = BbSettings::Get().camera_distance.load(std::memory_order_relaxed);
    if (dist_pct == BbSettings::Values::CameraDistanceDefault) {
        return;
    }
    const float target_dist = BbCameraFollow::ComputeTargetDistance(xmm_area[4], dist_pct);
    xmm_area[4] = target_dist;
    auto* cam = reinterpret_cast<BbCameraFollow::ChrExFollowCamLayout*>(raw_cam);
    if (cam->reset_cut_flag != 0) {
        cam->arm_length_target = target_dist;
        cam->arm_length_cur = target_dist;
    }
}

void PS4_SYSV_ABI CameraFovTargetHook(u8* raw_cam, float* xmm_area) {
    if (!raw_cam || !xmm_area) {
        return;
    }
    const int fov_deg = BbSettings::Get().camera_fov.load(std::memory_order_relaxed);
    if (fov_deg == BbCameraFollow::kDefaultFovDeg) {
        return;
    }
    const float target_fov_rad = BbCameraFollow::ComputeTargetFovRad(xmm_area[4], fov_deg);
    xmm_area[4] = target_fov_rad;
    auto* cam = reinterpret_cast<BbCameraFollow::ChrExFollowCamLayout*>(raw_cam);
    if (cam->reset_cut_flag != 0) {
        cam->fov_rad = target_fov_rad;
    }
}

bool InstallCameraFovAndDistanceHooks() {
    const u64 dist_addr = ImageBase + CameraDistTargetSite;
    const u64 fov_addr = ImageBase + CameraFovTargetSite;
    if (std::memcmp(reinterpret_cast<const void*>(dist_addr), CameraDistTargetCode,
                    sizeof(CameraDistTargetCode)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(fov_addr), CameraFovTargetCode,
                    sizeof(CameraFovTargetCode)) != 0) {
        return false;
    }

    // 1. Live LockCamParam target arm distance hook at 0x143ae6c (before blend into +0x188).
    Emitter e_dist;
    e_dist.SaveVolatile();
    e_dist.SaveXmm();
    e_dist.Bytes({0x4c, 0x89, 0xef}); // mov rdi, r13 (ChrExFollowCam*)
    e_dist.Bytes({0x48, 0x89, 0xe6}); // mov rsi, rsp (SaveXmm area: [4] = xmm1.x)
    e_dist.CallAbs(reinterpret_cast<const void*>(&CameraDistanceTargetHook));
    e_dist.RestoreXmm();
    e_dist.RestoreVolatile();
    for (const u8 b : CameraDistTargetCode) {
        e_dist.Bytes({b});
    }
    e_dist.JmpAbs(dist_addr + sizeof(CameraDistTargetCode));

    // 2. Live LockCamParam target vertical FOV hook at 0x143af5e (after [38,48] clamp, before blend into +0x50).
    Emitter e_fov;
    e_fov.SaveVolatile();
    e_fov.SaveXmm();
    e_fov.Bytes({0x4c, 0x89, 0xef}); // mov rdi, r13 (ChrExFollowCam*)
    e_fov.Bytes({0x48, 0x89, 0xe6}); // mov rsi, rsp (SaveXmm area: [4] = xmm1.x)
    e_fov.CallAbs(reinterpret_cast<const void*>(&CameraFovTargetHook));
    e_fov.RestoreXmm();
    e_fov.RestoreVolatile();
    for (const u8 b : CameraFovTargetCode) {
        e_fov.Bytes({b});
    }
    e_fov.JmpAbs(fov_addr + sizeof(CameraFovTargetCode));

    const u64 dist_stub = PlaceStub(e_dist);
    const u64 fov_stub = PlaceStub(e_fov);
    std::uint32_t dist_rel = 0;
    std::uint32_t fov_rel = 0;
    if (!dist_stub || !fov_stub ||
        !Rel32To(dist_addr + 5, dist_stub, dist_rel) ||
        !Rel32To(fov_addr + 5, fov_stub, fov_rel)) {
        return false;
    }

    const long page_size = sysconf(_SC_PAGESIZE);
    {
        void* page = reinterpret_cast<void*>(dist_addr & ~u64(page_size - 1));
        const std::size_t span = (dist_addr + sizeof(CameraDistTargetCode)) - reinterpret_cast<u64>(page);
        mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
        reinterpret_cast<u8*>(dist_addr)[0] = 0xcc;
        for (std::size_t i = 5; i < sizeof(CameraDistTargetCode); ++i) {
            reinterpret_cast<u8*>(dist_addr)[i] = 0x90;
        }
        mprotect(page, span, Core::GuestCodeProtection());
        WriteJumpOverTrap(dist_addr, 0xe9, dist_rel);
    }
    {
        void* page = reinterpret_cast<void*>(fov_addr & ~u64(page_size - 1));
        const std::size_t span = (fov_addr + sizeof(CameraFovTargetCode)) - reinterpret_cast<u64>(page);
        mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
        reinterpret_cast<u8*>(fov_addr)[0] = 0xcc;
        reinterpret_cast<u8*>(fov_addr)[5] = 0x90;
        mprotect(page, span, Core::GuestCodeProtection());
        WriteJumpOverTrap(fov_addr, 0xe9, fov_rel);
    }
    return true;
}

bool InstallCameraFollowHooks() {
    if (const char* env = std::getenv("BB_CAMERA_FOLLOW_HOOK"); env && env[0] == '0') {
        return false;
    }
    const u64 entry_addr = ImageBase + CameraUpdate;
    const u64 pivot_addr = ImageBase + CameraPivotSite;
    if (std::memcmp(reinterpret_cast<const void*>(entry_addr), CameraUpdateCode, sizeof(CameraUpdateCode)) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(pivot_addr), CameraPivotCode, sizeof(CameraPivotCode)) != 0) {
        return false;
    }

    // 1. Entry detour at 0x143ac60 (rdi = cam, rsi = chr, xmm0 = dt)
    Emitter e_entry;
    e_entry.SaveVolatile();
    e_entry.SaveXmm();
    e_entry.CallAbs(reinterpret_cast<const void*>(&CameraFollowEntryHook));
    e_entry.RestoreXmm();
    e_entry.RestoreVolatile();
    e_entry.Bytes({0x55, 0x48, 0x89, 0xe5, 0x41, 0x57}); // push rbp; mov rbp, rsp; push r15
    e_entry.JmpAbs(entry_addr + sizeof(CameraUpdateCode));

    // 2. Pivot smoothing detour at 0x143ba73 -> 0x143bab1 (62-byte block)
    Emitter e_pivot;
    e_pivot.SaveVolatile();
    e_pivot.SaveXmm();
    e_pivot.Bytes({0x4c, 0x89, 0xef});                         // mov rdi, r13 (cam)
    e_pivot.Bytes({0x48, 0x8d, 0xb5, 0xa0, 0xfd, 0xff, 0xff}); // lea rsi, [rbp - 0x260] (rebased prev pivot)
    e_pivot.Bytes({0x48, 0x89, 0xe2});                         // mov rdx, rsp (SaveXmm area: [0]=xmm0, [64]=xmm4)
    e_pivot.CallAbs(reinterpret_cast<const void*>(&CameraFollowPivotHook));
    e_pivot.RestoreXmm();
    e_pivot.RestoreVolatile();
    e_pivot.Bytes({0x41, 0x8a, 0x9d, 0x3c, 0x01, 0x00, 0x00}); // mov bl, byte [r13 + 0x13c] (live at 0x143bcd0)
    e_pivot.JmpAbs(ImageBase + CameraPivotResume);

    const u64 entry_stub = PlaceStub(e_entry);
    const u64 pivot_stub = PlaceStub(e_pivot);
    std::uint32_t entry_rel = 0;
    std::uint32_t pivot_rel = 0;
    if (!entry_stub || !pivot_stub ||
        !Rel32To(entry_addr + 5, entry_stub, entry_rel) ||
        !Rel32To(pivot_addr + 5, pivot_stub, pivot_rel)) {
        return false;
    }

    const long page_size = sysconf(_SC_PAGESIZE);
    {
        void* page = reinterpret_cast<void*>(entry_addr & ~u64(page_size - 1));
        const std::size_t span = (entry_addr + sizeof(CameraUpdateCode)) - reinterpret_cast<u64>(page);
        mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
        reinterpret_cast<u8*>(entry_addr)[0] = 0xcc;
        reinterpret_cast<u8*>(entry_addr)[5] = 0x90;
        mprotect(page, span, Core::GuestCodeProtection());
        WriteJumpOverTrap(entry_addr, 0xe9, entry_rel);
    }
    {
        void* page = reinterpret_cast<void*>(pivot_addr & ~u64(page_size - 1));
        const std::size_t span = (pivot_addr + sizeof(CameraPivotCode)) - reinterpret_cast<u64>(page);
        mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
        reinterpret_cast<u8*>(pivot_addr)[0] = 0xcc;
        for (std::size_t i = 5; i < sizeof(CameraPivotCode); ++i) {
            reinterpret_cast<u8*>(pivot_addr)[i] = 0x90;
        }
        mprotect(page, span, Core::GuestCodeProtection());
        WriteJumpOverTrap(pivot_addr, 0xe9, pivot_rel);
    }
    return true;
}

bool InstallCameraProbe() {
    const u64 address = ImageBase + CameraUpdate;
    if (std::memcmp(reinterpret_cast<const void*>(address), CameraUpdateCode, sizeof(CameraUpdateCode))) {
        return false;
    }
    Emitter e;
    e.SaveVolatile();
    e.CallAbs(reinterpret_cast<const void*>(&CameraEntry)); // rdi: the camera, unchanged
    e.RestoreVolatile();
    e.Bytes({0x55, 0x48, 0x89, 0xe5, 0x41, 0x57});         // the instructions the jump covers
    e.Bytes({0xff, 0x25, 0x00, 0x00, 0x00, 0x00});         // jmp [rip]
    e.U64(address + sizeof(CameraUpdateCode));
    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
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
} // namespace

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
    const s32 slot = FindOrAllocMainGroupSlot(group_id);
    const bool deep = BbSections::main_xray.deep_enabled.load(std::memory_order_relaxed);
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
    if (idx < BbSections::MainXRay::AdhocSubCount) {
        g_adhoc_sub_t0[idx] = __rdtsc();
    }
}

void PS4_SYSV_ABI AdhocSubEndHook(u32 idx) noexcept {
    if (idx < BbSections::MainXRay::AdhocSubCount) {
        const u64 dt = __rdtsc() - g_adhoc_sub_t0[idx];
        BbSections::main_xray.adhoc_sub_cycles[idx].fetch_add(dt, std::memory_order_relaxed);
    }
}

u64 g_movemap_sub_t0[BbSections::MainXRay::MoveMapSubCount]{};

void PS4_SYSV_ABI MoveMapSubBeginHook(u32 idx) noexcept {
    if (idx < BbSections::MainXRay::MoveMapSubCount) {
        g_movemap_sub_t0[idx] = __rdtsc();
    }
}

void PS4_SYSV_ABI MoveMapSubEndHook(u32 idx) noexcept {
    if (idx < BbSections::MainXRay::MoveMapSubCount) {
        const u64 dt = __rdtsc() - g_movemap_sub_t0[idx];
        BbSections::main_xray.movemap_sub_cycles[idx].fetch_add(dt, std::memory_order_relaxed);
        BbSections::main_xray.movemap_sub_calls[idx].fetch_add(1ULL, std::memory_order_relaxed);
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
                // Internal sub-calls inside `0x019173b0` (23 slots = 100% phase accounting):
                {0x019176d8, 0x128, "C_Build_vt128", 6, {0xff, 0x92, 0x28, 0x01, 0x00, 0x00}},
                {0x01917c65, 0x0191d7a0, "C_Sort_191d7a0", 5, {}},
                {0x01917d30, 0x01917d30, "C_Wait0", 8, {0xbe, 0xff, 0xff, 0xff, 0xff, 0xff, 0x50, 0x18}},
                {0x01917de4, 0xc8, "C_Act_vtc8", 6, {0xff, 0x90, 0xc8, 0x00, 0x00, 0x00}},
                {0x01917e41, 0x01a64e80, "C_Act_Push1", 5, {}},
                {0x01917e9a, 0x02032200, "C_Kick1", 5, {}},
                {0x01917ec5, 0x01917ec5, "C_Wait1", 8, {0xbe, 0xff, 0xff, 0xff, 0xff, 0xff, 0x50, 0x18}},
                {0x01917f24, 0xd8, "C_Act_vtd8", 6, {0xff, 0x90, 0xd8, 0x00, 0x00, 0x00}},
                {0x01917f73, 0x01a653e0, "C_P2_Begin", 5, {}},
                {0x01917fb5, 0x100, "C_Lod_vt100", 6, {0xff, 0x90, 0x00, 0x01, 0x00, 0x00}},
                {0x01918011, 0x01a651c0, "C_Lod_Push", 5, {}},
                {0x01918065, 0x100, "C_Dorm_vt100", 6, {0xff, 0x90, 0x00, 0x01, 0x00, 0x00}},
                {0x019180c1, 0x01a652d0, "C_Dorm_Push", 5, {}},
                {0x01918152, 0x0094c490, "C_HkBeh_94c490", 5, {}},
                {0x019181ee, 0x00420880, "C_HkBeh_420880", 5, {}},
                {0x01918208, 0x01dddcb0, "C_HkBeh_1dddcb0", 5, {}},
                {0x0191827d, 0x0191827d, "C_Wait2", 8, {0xbe, 0xff, 0xff, 0xff, 0xff, 0xff, 0x50, 0x18}},
                {0x019182ee, 0xe0, "C_Act_vte0", 6, {0xff, 0x90, 0xe0, 0x00, 0x00, 0x00}},
                {0x01918341, 0x01a65020, "C_Act_Push4", 5, {}},
                {0x0191839a, 0x02032200, "C_Kick4", 5, {}},
                {0x019183c5, 0x019183c5, "C_Wait3", 8, {0xbe, 0xff, 0xff, 0xff, 0xff, 0xff, 0x50, 0x18}},
                {0x01918624, 0xf8, "C_Act_vtf8", 6, {0xff, 0x90, 0xf8, 0x00, 0x00, 0x00}},
                {0x01918654, 0x110, "C_Lod_vt110", 6, {0xff, 0x90, 0x10, 0x01, 0x00, 0x00}},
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
                    "the HUD's markers at %d of %zu, its groups %s\n", aspect_sites, CameraParamStores.size(),
                    marker_places, MarkerSites.size(), hud_hooks ? "at the edges" : "in the middle (no hook)");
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
        if (stub_page) {
            mprotect(stub_page, StubPageSize, PROT_READ | PROT_EXEC);
        }
        BbPortraitRemaster::Install(ImageBase);
        std::printf("Engine fixes: high frame rate play time %s, hit collector cap %s, save character id guard %s",
                    play_ok ? "on" : "off", hits_ok ? "on (fast native stub)" : "off", chara_ok ? "on" : "off");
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

bool FreeCameraActive() {
    const u64 manager = free_camera_manager.load(std::memory_order_relaxed);
    return manager != 0 && *reinterpret_cast<const volatile u8*>(manager + 0xc4) == 1;
}
bool InMoonsideLake() noexcept {
    return g_in_moonside_lake.load(std::memory_order_relaxed);
}

std::string FormatLocationLabel(std::uint32_t packed_map, bool has_pos, float px, float py,
                                float pz, bool in_moonside_lake) {
    if (packed_map == 0u) {
        return "Title / Menu";
    }
    const u32 area = (packed_map >> 24) & 0xFFu;
    const u32 block = (packed_map >> 16) & 0xFFu;
    const u32 map_key = packed_map & 0xFFFF0000u;
    char code[16]{};
    std::snprintf(code, sizeof(code), "m%02u_%02u", area, block);
    if (area == 29u) {
        return std::string("Chalice Dungeon [") + code + "]";
    }
    if (map_key == 0x20000000u && in_moonside_lake) {
        return std::string("Moonside Lake [") + code + "]";
    }

    struct AreaEntry {
        u32 key;
        const char* name;
    };
    static constexpr std::array<AreaEntry, 16> kAreas{{
        {0x15000000u, "Hunter's Dream"},
        {0x15010000u, "Abandoned Old Workshop"},
        {0x16000000u, "Hemwick Charnel Lane"},
        {0x17000000u, "Old Yharnam"},
        {0x18000000u, "Cathedral Ward"},
        {0x18010000u, "Central Yharnam"},
        {0x18020000u, "Upper Cathedral Ward"},
        {0x19000000u, "Forsaken Cainhurst Castle"},
        {0x1A000000u, "Nightmare of Mensis"},
        {0x1B000000u, "Forbidden Woods"},
        {0x1C000000u, "Yahar'gul, Unseen Village"},
        {0x20000000u, "Byrgenwerth"},
        {0x21000000u, "Nightmare Frontier"},
        {0x22000000u, "Hunter's Nightmare"},
        {0x23000000u, "Research Hall"},
        {0x24000000u, "Fishing Hamlet"},
    }};
    const char* area_name = nullptr;
    for (const auto& a : kAreas) {
        if (a.key == map_key) {
            area_name = a.name;
            break;
        }
    }
    if (!area_name) {
        return std::string(code);
    }

    // Nearest lamp/landmark sub-zone from verified v1.09 MSB coordinates (bloodborne_lamp_points.h).
    struct LampRef {
        u32 key;
        float x, y, z;
        const char* sub;
    };
    static constexpr std::array<LampRef, 44> kSubZones{{
        {0x16000000u, -172.0f, -22.05f, 485.5f, nullptr},
        {0x16000000u, -336.3f, 2.5f, 733.0f, "Witch's Abode"},
        {0x17000000u, 126.4f, -65.25f, 36.0f, nullptr},
        {0x17000000u, -139.98f, -126.75f, 57.36f, "Church of the Good Chalice"},
        {0x17000000u, 115.25f, -120.8f, -66.5f, "Graveyard of the Darkbeast"},
        {0x18000000u, 17.58f, -9.5f, 102.65f, nullptr},
        {0x18000000u, 67.85f, 35.71f, 339.75f, "Grand Cathedral"},
        {0x18010000u, -199.74f, -50.76f, 179.42f, "Iosefka's Clinic"},
        {0x18010000u, -195.6f, -40.53f, 220.33f, "Iosefka's Clinic"},
        {0x18010000u, -193.4f, -28.65f, 68.5f, nullptr},
        {0x18010000u, -124.8f, -26.88f, 64.3f, "Great Bridge"},
        {0x18010000u, -36.85f, -40.75f, 84.3f, "Tomb of Oedon"},
        {0x18020000u, -24.64f, 40.79f, 250.26f, nullptr},
        {0x18020000u, 45.28f, 51.39f, 300.37f, "Lumenflower Gardens"},
        {0x18020000u, 114.86f, 4.43f, 425.02f, "Altar of Despair"},
        {0x19000000u, -4.55f, 33.87f, -187.96f, nullptr},
        {0x19000000u, 47.83f, 111.87f, -350.42f, "Logarius' Seat"},
        {0x19000000u, 122.45f, 129.2f, -454.97f, "Vileblood Queen's Chamber"},
        {0x1A000000u, -56.79f, 974.05f, 18.92f, nullptr},
        {0x1A000000u, 84.58f, 986.69f, -0.37f, "Mergo's Loft: Base"},
        {0x1A000000u, 136.69f, 1061.26f, -14.86f, "Mergo's Loft: Middle"},
        {0x1A000000u, 140.72f, 1124.31f, -37.98f, "Wet Nurse's Lunarium"},
        {0x1B000000u, -190.12f, -76.30f, 252.22f, nullptr},
        {0x1B000000u, -334.92f, -186.54f, 479.0f, "Forbidden Grave"},
        {0x1C000000u, 257.4f, -51.41f, 69.9f, nullptr},
        {0x1C000000u, 260.44f, -88.04f, -55.59f, "Yahar'gul Chapel"},
        {0x1C000000u, 219.64f, -97.7f, -78.88f, "Hypogean Gaol"},
        {0x1C000000u, 418.8f, -123.66f, -253.4f, "Advent Plaza"},
        {0x20000000u, -400.47f, -180.84f, 414.6f, nullptr},
        {0x20000000u, -472.37f, -185.25f, 594.9f, "Lecture Building"},
        {0x20000000u, -444.22f, -177.25f, 514.19f, "Lecture Building 2F"},
        {0x20000000u, -508.98f, -271.24f, 371.03f, "Moonside Lake"},
        {0x21000000u, 0.35f, 1500.0f, 0.0f, nullptr},
        {0x21000000u, -104.65f, 1462.3f, -42.65f, "Amygdala's Chamber"},
        {0x22000000u, -481.68f, 1490.49f, -497.73f, nullptr},
        {0x22000000u, -434.08f, 1503.18f, -594.52f, "Nightmare Church"},
        {0x22000000u, -406.81f, 1503.79f, -743.0f, "Underground Corpse Pile"},
        {0x22000000u, -433.09f, 1535.71f, -261.57f, "Nightmare Grand Cathedral"},
        {0x23000000u, -318.67f, 1553.02f, -824.22f, nullptr},
        {0x23000000u, -432.15f, 1592.89f, -824.37f, "Lumenwood Garden"},
        {0x23000000u, -454.88f, 1595.57f, -824.44f, "Astral Clocktower"},
        {0x24000000u, -619.2f, 1594.66f, -817.2f, nullptr},
        {0x24000000u, -645.2f, 1614.6f, -867.2f, "Lighthouse Hut"},
        {0x24000000u, -695.2f, 1577.28f, -943.2f, "Coast"},
    }};

    const char* sub_name = nullptr;
    if (has_pos) {
        float best_d2 = 1e30f;
        for (const auto& r : kSubZones) {
            if (r.key != map_key) continue;
            const float dx = px - r.x;
            const float dy = (py - r.y) * 1.5f; // Weight vertical floor separation slightly higher.
            const float dz = pz - r.z;
            const float d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < best_d2) {
                best_d2 = d2;
                sub_name = r.sub;
            }
        }
    }

    if (sub_name) {
        // Standalone sub-areas (e.g. Lecture Building, Moonside Lake) don't need Byrgenwerth prefix.
        if (map_key == 0x20000000u) {
            return std::string(sub_name) + " [" + code + "]";
        }
        return std::string(area_name) + " - " + sub_name + " [" + code + "]";
    }
    return std::string(area_name) + " [" + code + "]";
}

std::string CurrentLocationLabel() {
    const u32 packed = g_loc_packed_map.load(std::memory_order_relaxed);
    const bool has_pos = g_loc_has_pos.load(std::memory_order_relaxed);
    const float px = g_loc_px.load(std::memory_order_relaxed);
    const float py = g_loc_py.load(std::memory_order_relaxed);
    const float pz = g_loc_pz.load(std::memory_order_relaxed);
    return FormatLocationLabel(packed, has_pos, px, py, pz, InMoonsideLake());
}

std::string CurrentLocationTelemetrySuffix() {
    if (g_loc_packed_map.load(std::memory_order_relaxed) == 0u) {
        return {};
    }
    const bool has_pos = g_loc_has_pos.load(std::memory_order_relaxed);
    const bool has_cam = g_loc_has_cam.load(std::memory_order_relaxed);
    if (!has_pos && !has_cam) {
        return {};
    }
    char buf[128]{};
    if (has_pos && has_cam) {
        std::snprintf(buf, sizeof(buf), " | Pos=(%.1f, %.1f, %.1f) Cam=(yaw=%.1f, pitch=%+.1f)",
                      g_loc_px.load(std::memory_order_relaxed),
                      g_loc_py.load(std::memory_order_relaxed),
                      g_loc_pz.load(std::memory_order_relaxed),
                      g_loc_cam_yaw_deg.load(std::memory_order_relaxed),
                      g_loc_cam_pitch_deg.load(std::memory_order_relaxed));
    } else if (has_pos) {
        std::snprintf(buf, sizeof(buf), " | Pos=(%.1f, %.1f, %.1f)",
                      g_loc_px.load(std::memory_order_relaxed),
                      g_loc_py.load(std::memory_order_relaxed),
                      g_loc_pz.load(std::memory_order_relaxed));
    } else {
        std::snprintf(buf, sizeof(buf), " | Cam=(yaw=%.1f, pitch=%+.1f)",
                      g_loc_cam_yaw_deg.load(std::memory_order_relaxed),
                      g_loc_cam_pitch_deg.load(std::memory_order_relaxed));
    }
    return buf;
}
std::uint64_t CameraState() {
    return camera_state.load(std::memory_order_relaxed);
}

bool HudEdgeAnchor() {
    return hud_anchor_on.load(std::memory_order_relaxed);
}

void HudEdgeShift(float& dx, float& dy) {
    if (!hud_anchor_on.load(std::memory_order_relaxed)) {
        dx = 0.0f;
        dy = 0.0f;
        return;
    }
    dx = hud_dx.load(std::memory_order_relaxed);
    dy = hud_dy.load(std::memory_order_relaxed);
}

void SetDisplayAspect(float aspect) {
    constexpr float game = 16.0f / 9.0f;
    const bool other = aspect > 0.5f && aspect < 8.0f && std::abs(aspect - game) > 0.001f;
    std::uint32_t bits = 0, fov = 0;
    float kx = 1.0f, ky = 1.0f; // the markers' scale: the UI is as high (wide) as the output
    if (other) {
        std::memcpy(&bits, &aspect, 4);
        if (aspect < game) {
            ky = game / aspect;
            std::memcpy(&fov, &ky, 4);
        } else {
            kx = aspect / game;
        }
    }
    camera_aspect_bits.store(bits, std::memory_order_relaxed);
    camera_fov_scale.bits.store(fov, std::memory_order_relaxed);
    // The HUD's groups: as far as the output's edge is from the 16:9 middle (the HUD's pixels).
    hud_dx.store(960.0f * (kx - 1.0f), std::memory_order_relaxed);
    hud_dy.store(540.0f * (ky - 1.0f), std::memory_order_relaxed);
    if (const char* env = std::getenv("BB_HUD_DX")) { // diagnostics: another shift
        hud_dx.store(std::strtof(env, nullptr), std::memory_order_relaxed);
        hud_dx_env_override.store(true, std::memory_order_relaxed);
    } else {
        hud_dx_env_override.store(false, std::memory_order_relaxed);
    }
    gfx_pixel_aspect.store(other ? aspect / game : 1.0f, std::memory_order_relaxed);
    marker_kx.store(kx, std::memory_order_relaxed);
    marker_ky.store(ky, std::memory_order_relaxed);
    UpdateMarkerScales();
    std::printf("Display: aspect ratio %.3f (%s): camera %s, HUD markers at %d places\n", double(aspect),
                other ? (aspect > game ? "wider than 16:9" : "taller than 16:9") : "the game's",
                other ? (aspect > game ? "sees more to the sides" : "sees more above and below")
                      : "as the game has it",
                marker_sites.load(std::memory_order_relaxed));
}

bool CameraLookAvailable() {
    return look_installed.load(std::memory_order_acquire);
}

bool CameraLookAdd(float pitch, float yaw) {
    if (!CameraLookAvailable()) {
        return false;
    }
    // Whether the camera takes the turns: a turn it has not taken for 100 ms (lock-on, menus,
    // cutscenes: its normal update does not run) means not, until it takes one again. Meanwhile
    // the caller drives the stick (lock-on switches targets with the stick) and the turn waiting
    // here is replaced rather than applied all at once later.
    static std::atomic<bool> active{true}, stored{false};
    const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    u64 old = look_delta.load(std::memory_order_acquire);
    if (stored.load(std::memory_order_relaxed)) {
        if (old == 0) {
            active.store(true, std::memory_order_relaxed);
        } else if (now - look_since_ms.load(std::memory_order_relaxed) > 100) {
            active.store(false, std::memory_order_relaxed);
        }
    }
    const bool taking = active.load(std::memory_order_relaxed);
    if (pitch == 0.0f && yaw == 0.0f) {
        return taking;
    }
    for (;;) {
        float p = 0.0f, y = 0.0f;
        if (old != 0 && taking) {
            const std::uint32_t lo = std::uint32_t(old), hi = std::uint32_t(old >> 32);
            std::memcpy(&p, &lo, 4);
            std::memcpy(&y, &hi, 4);
        }
        p += pitch;
        y += yaw;
        std::uint32_t lo, hi;
        std::memcpy(&lo, &p, 4);
        std::memcpy(&hi, &y, 4);
        const u64 next = u64(lo) | (u64(hi) << 32);
        if (look_delta.compare_exchange_weak(old, next, std::memory_order_acq_rel)) {
            if (old == 0 || !taking) {
                look_since_ms.store(now, std::memory_order_relaxed);
            }
            stored.store(true, std::memory_order_relaxed);
            return taking;
        }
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

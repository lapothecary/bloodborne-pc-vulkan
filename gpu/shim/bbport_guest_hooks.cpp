// SPDX-License-Identifier: GPL-2.0-or-later
#include "common/types.h"
#include "bbport_guest_hooks.h"
#include "bb_golden_engine.h"
#include "bbport_settings.h"
#include "bbport_sections.h"
#include "bbport_guest_code.h"
#include "bbport_heap_sites.h"
#include "bbport_toggles.h"
#include "bbport_fx_init_clear.h"
#include "bbport_gparam_lerp_fix.h"
#include "bbport_effect_flags.h"
#include "bbport_dyn_shadow_policy.h"
#include "bbport_camera_follow.h"
#include "bbport_ladder_smooth.h"
#include "bbport_frame_rate.h"
#include "bbport_crash_blackbox.h"
#include "bbport_portrait_remaster.h"
#include "bbport_moon_phase.h"
#include "bbport_cheats.h"
#include "platform/gnm/gnm.h"
#include "upscale/ui_composition.h"
#include "render/runtime.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_fire_heat_haze.h"
#include "render/vk_static_mesh_registry.h"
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
            int want = 0;
            if (flag.effect == 4) {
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
std::atomic<float> g_loc_char_rot_deg{0.0f};
std::atomic<bool> g_loc_has_rot{false};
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

bool ReadLocalPlayerPhysicsPosForHooks(float& out_x, float& out_y, float& out_z,
                                       float* out_rot_deg = nullptr,
                                       bool* out_has_rot = nullptr) noexcept {
    if (out_has_rot) {
        *out_has_rot = false;
    }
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
    if (out_rot_deg && out_has_rot) {
        const float rot_y = *reinterpret_cast<const volatile float*>(physics + 0x1D4u);
        if (std::isfinite(rot_y)) {
            *out_rot_deg = std::remainder(rot_y * BbCameraFollow::kRadToDeg, 360.0f);
            *out_has_rot = true;
        }
    }
    out_x = x;
    out_y = y;
    out_z = z;
    return true;
}

/// Reads the local PlayerIns root `SprjFD4ModelDispEntity*` (vtable `0x053a0820`):
/// `WorldChrMan (*(u64*)(ImageBase + 0x0553E878)) -> +0x60 (PlayerIns) -> +0x48 (ChrModelHolder)
///  -> +0x18 (SprjFD4ModelDispEntity*)` (verified at `0x18f3ec0` in CUSA03173 v1.09 `eboot.bin`).
u64 ReadLocalPlayerDispEntityForHooks() noexcept {
    constexpr u64 kWorldChrManPtr = 0x0553E878ull;
    constexpr u64 kVtblSprjModelDispEntity = 0x053a0820ull;
    const u64 chr_man = *reinterpret_cast<const volatile u64*>(ImageBase + kWorldChrManPtr);
    if (!IsReadableGuestRange(chr_man, 0x68u)) {
        return 0ull;
    }
    const u64 player = *reinterpret_cast<const volatile u64*>(chr_man + 0x60u);
    if (!IsReadableGuestRange(player, 0x50u)) {
        return 0ull;
    }
    const u64 model_holder = *reinterpret_cast<const volatile u64*>(player + 0x48u);
    if (!IsReadableGuestRange(model_holder, 0x20u)) {
        return 0ull;
    }
    const u64 disp_ent = *reinterpret_cast<const volatile u64*>(model_holder + 0x18u);
    if (!IsReadableGuestRange(disp_ent, 0x220u)) {
        return 0ull;
    }
    const u64 vtbl = *reinterpret_cast<const volatile u64*>(disp_ent);
    if (vtbl != (ImageBase + kVtblSprjModelDispEntity)) {
        return 0ull;
    }
    return disp_ent;
}

struct NearbyNpcLanternCandidate {
    float chr_pos[3]{0.0f, 0.0f, 0.0f};
    u64 disp_entity = 0ull;
};

/// Collects nearby live, enabled, non-boss humanoid ChrIns instances from WorldChrMan (0x0553E878)
/// within `kNpcLanternMaxPlayerDistM` (~30 m) of `ref_pos` so waist-mounted NPC Hand Lanterns
/// (e.g. Simon the Harrowed) can exclude self-shadowing from their own lantern cubemap.
size_t CollectNearbyHumanoidNpcsForHooks(const float ref_pos[3],
                                         NearbyNpcLanternCandidate* out,
                                         size_t cap) noexcept {
    if (!ref_pos || !out || cap == 0u) {
        return 0u;
    }
    constexpr u64 kWorldChrManPtr = 0x0553E878ull;
    constexpr u64 kEnemyInsVtable = 0x0538EBC0ull;
    constexpr u64 kVtblSprjModelDispEntity = 0x053a0820ull;
    constexpr float kMaxDistSq =
        BbDynShadow::kNpcLanternMaxPlayerDistM * BbDynShadow::kNpcLanternMaxPlayerDistM;

    const u64 chr_man = *reinterpret_cast<const volatile u64*>(ImageBase + kWorldChrManPtr);
    if (!IsReadableGuestRange(chr_man, 0x68u)) {
        return 0u;
    }
    const u64 local_player = *reinterpret_cast<const volatile u64*>(chr_man + 0x60u);
    const std::int32_t block_count =
        *reinterpret_cast<const volatile std::int32_t*>(chr_man + 0x20u);
    const u64 blocks = *reinterpret_cast<const volatile u64*>(chr_man + 0x28u);
    if (block_count <= 0 || block_count > 256 || !IsReadableGuestRange(blocks, 0x160u)) {
        return 0u;
    }

    const u64 enemy_vtbl = ImageBase + kEnemyInsVtable;
    const u64 disp_vtbl = ImageBase + kVtblSprjModelDispEntity;
    size_t count = 0u;

    for (std::int32_t b = 0; b < block_count && count < cap; ++b) {
        const u64 block = blocks + static_cast<u64>(b) * 0x160u;
        if (!IsReadableGuestRange(block, 0xC8u)) {
            continue;
        }
        const std::int32_t chr_count =
            *reinterpret_cast<const volatile std::int32_t*>(block + 0xB8u);
        const u64 entries = *reinterpret_cast<const volatile u64*>(block + 0xC0u);
        if (chr_count <= 0 || chr_count > 16384 || !IsReadableGuestRange(entries, 0x38u)) {
            continue;
        }
        for (std::int32_t i = 0; i < chr_count && count < cap; ++i) {
            const u64 slot_addr = entries + static_cast<u64>(i) * 0x38u;
            if (!IsReadableGuestRange(slot_addr, 8u)) {
                break;
            }
            const u64 chr = *reinterpret_cast<const volatile u64*>(slot_addr);
            if (chr == 0ull || chr == local_player || !IsReadableGuestRange(chr, 0x3D0u)) {
                continue;
            }
            // Skip EMEVD-disabled characters.
            const u64 entry_ptr = *reinterpret_cast<const volatile u64*>(chr + 0x18u);
            if (!IsReadableGuestRange(entry_ptr, 0x24u)) {
                continue;
            }
            const u8 entry_flags = *reinterpret_cast<const volatile u8*>(entry_ptr + 0x20u);
            if ((entry_flags & 0x01u) != 0u) {
                continue;
            }
            // Skip bosses (EnemyIns npc_type == 1).
            const u64 chr_vtbl = *reinterpret_cast<const volatile u64*>(chr);
            if (chr_vtbl == enemy_vtbl) {
                const u64 npc_holder = *reinterpret_cast<const volatile u64*>(chr + 0x3C8u);
                if (IsReadableGuestRange(npc_holder, 0x10u)) {
                    const u64 npc_param =
                        *reinterpret_cast<const volatile u64*>(npc_holder + 0x08u);
                    if (IsReadableGuestRange(npc_param, 0x130u)) {
                        const u8 npc_type =
                            *reinterpret_cast<const volatile u8*>(npc_param + 0x12Eu);
                        if (npc_type == 1u) {
                            continue;
                        }
                    }
                }
            }
            // Verify alive (hp > 0) and read world position from physics module.
            const u64 modules = *reinterpret_cast<const volatile u64*>(chr + 0x3B0u);
            if (!IsReadableGuestRange(modules, 0x70u)) {
                continue;
            }
            const u64 chr_data = *reinterpret_cast<const volatile u64*>(modules + 0x20u);
            if (!IsReadableGuestRange(chr_data, 0x100u)) {
                continue;
            }
            const std::int32_t hp =
                *reinterpret_cast<const volatile std::int32_t*>(chr_data + 0xF8u);
            if (hp <= 0) {
                continue;
            }
            const u64 physics = *reinterpret_cast<const volatile u64*>(modules + 0x68u);
            if (!IsReadableGuestRange(physics, 0x1ECu)) {
                continue;
            }
            const float x = *reinterpret_cast<const volatile float*>(physics + 0x1E0u);
            const float y = *reinterpret_cast<const volatile float*>(physics + 0x1E4u);
            const float z = *reinterpret_cast<const volatile float*>(physics + 0x1E8u);
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
                continue;
            }
            const float dx = x - ref_pos[0];
            const float dy = y - ref_pos[1];
            const float dz = z - ref_pos[2];
            if ((dx * dx + dy * dy + dz * dz) > kMaxDistSq) {
                continue;
            }
            // Resolve SprjFD4ModelDispEntity* (+0x48 -> +0x18, vtable 0x053a0820).
            u64 disp_ent = 0ull;
            const u64 model_holder = *reinterpret_cast<const volatile u64*>(chr + 0x48u);
            if (IsReadableGuestRange(model_holder, 0x20u)) {
                const u64 cand_disp = *reinterpret_cast<const volatile u64*>(model_holder + 0x18u);
                if (IsReadableGuestRange(cand_disp, 0x220u) &&
                    *reinterpret_cast<const volatile u64*>(cand_disp) == disp_vtbl) {
                    disp_ent = cand_disp;
                }
            }
            NearbyNpcLanternCandidate& dst = out[count++];
            dst.chr_pos[0] = x;
            dst.chr_pos[1] = y;
            dst.chr_pos[2] = z;
            dst.disp_entity = disp_ent;
        }
    }
    return count;
}

// Exact camera angle snap armed by offline Coordinate Teleport (`Insert -> Travel`).
// Consumed inside `ChrExFollowCam::Update` at 0x143ce67 (zero overhead when `g_cam_snap_frames == 0`).
std::atomic<int> g_cam_snap_frames{0};
std::atomic<u64> g_cam_snap_deadline_ms{0};
std::atomic<float> g_cam_snap_yaw_rad{0.0f};
std::atomic<float> g_cam_snap_pitch_rad{0.0f};
std::atomic<int> g_pivot_snap_frames{0};
std::atomic<u64> g_pivot_snap_deadline_ms{0};

void PS4_SYSV_ABI CameraAngleSnapHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    const int rem = g_cam_snap_frames.load(std::memory_order_acquire);
    if (rem <= 0 || !r || r->r13 < 0x10000ull || r->rbp < 0x10000ull) {
        return;
    }
    if (!IsReadableGuestRange(r->r13, 0x200u)) {
        return;
    }
    float yaw = g_cam_snap_yaw_rad.load(std::memory_order_relaxed);
    float pitch = g_cam_snap_pitch_rad.load(std::memory_order_relaxed);
    if (!std::isfinite(yaw) || !std::isfinite(pitch)) {
        g_cam_snap_frames.store(0, std::memory_order_release);
        return;
    }
    constexpr float kTwoPi = 6.28318530717958647692f;
    yaw = std::remainder(yaw, kTwoPi);
    float min_pitch = -1.45f;
    float max_pitch = 1.45f;
    std::memcpy(&max_pitch, reinterpret_cast<const void*>(r->r13 + 0x1ecull), sizeof(max_pitch));
    std::memcpy(&min_pitch, reinterpret_cast<const void*>(r->r13 + 0x1f0ull), sizeof(min_pitch));
    if (!std::isfinite(min_pitch) || !std::isfinite(max_pitch) || min_pitch >= max_pitch) {
        min_pitch = -1.45f;
        max_pitch = 1.45f;
    }
    pitch = std::clamp(pitch, min_pitch, max_pitch);

    auto* cam = reinterpret_cast<BbCameraFollow::ChrExFollowCamLayout*>(r->r13);
    cam->angle_pitch = pitch;
    cam->angle_yaw = yaw;
    std::memcpy(reinterpret_cast<void*>(r->r13 + 0x150ull), &pitch, sizeof(pitch));
    cam->rigidity_blend = 1.0f;
    cam->has_manual_look = 1u;
    const float zero_f = 0.0f;
    std::memcpy(reinterpret_cast<void*>(r->r13 + 0x154ull), &zero_f, sizeof(zero_f));
    const u32 manual_flag = 1u;
    std::memcpy(reinterpret_cast<void*>(r->rbp - 0x3c4ull), &manual_flag, sizeof(manual_flag));
    // Also update xmm0 lane 0 so the very next instruction `0x143ce71: vmovss [r13+0x150], xmm0`
    // stores the snapped pitch into rest_pitch rather than the pre-snap angle.
    std::memcpy(const_cast<Core::GuestRegisterSnapshot*>(r)->ymm[0].data(), &pitch, sizeof(pitch));

    g_loc_cam_pitch_deg.store(pitch * BbCameraFollow::kRadToDeg, std::memory_order_relaxed);
    g_loc_cam_yaw_deg.store(yaw * BbCameraFollow::kRadToDeg, std::memory_order_relaxed);
    g_loc_has_cam.store(true, std::memory_order_relaxed);

    int expected = rem;
    while (expected > 0 &&
           !g_cam_snap_frames.compare_exchange_weak(expected, expected - 1,
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_relaxed)) {
    }
}

bool InstallCameraAngleSnapHook() {
    // 0x143ce67: mov eax, [rbp-0x3c4]; test al, al (immediately after [r13+0x140]/[r13+0x144] write)
    constexpr std::array<u8, 8> code{0x8b, 0x85, 0x3c, 0xfc, 0xff, 0xff, 0x84, 0xc0};
    return Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x143ce67ull), code, 0,
                                      CameraAngleSnapHook);
}

// Optional Built-in Patch: Incense Urns Fix (urn_incense_fix=1 / BB_URN_INCENSE_FIX=1, default OFF).
// Bare-lid destructible urns (o240035 / o240036) are the ONLY parts with ResidentFx 24000,
// exactly 1 unique dummy poly (dmy=706), and 1 instance (sfx=924094). When enabled:
//   1. 0x1d5610d: swaps bare-lid floating candle flame (924094) -> silent/lightless incense (924100).
//   2. 0x2ac9370: removes 924100's baked +1.50m plaza-pedestal Y-offset & 40-deg wall-tilt and
//      transplants FromSoftware's 924101 indoor incense curves (6.67s, 0.10s fade-in, 0.28x0.12->1.85m).
//   3. 0x1d563bc: on urn destruction while in the same live map, converts HardKill (0x2) -> native
//      StopEmit (0x1) so new smoke stops while existing wisps drift smoothly upward and dissolve.
// When disabled (default), ZERO hooks are installed and 100% vanilla PS4 behavior is preserved.
struct TrackedUrnFxHelper {
    u64 helper_ptr = 0;
    u32 packed_map = 0;
};
std::atomic<u32> g_urn_fx_swapped_count{0};
std::mutex g_urn_fx_helpers_mtx;
std::array<TrackedUrnFxHelper, 256> g_urn_fx_helpers{};
u32 g_urn_fx_helpers_cnt = 0;

void TrackUrnFxHelper(u64 helper_ptr, u32 packed_map) {
    if (helper_ptr < 0x10000ull) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_urn_fx_helpers_mtx);
    for (u32 i = 0; i < g_urn_fx_helpers_cnt; ++i) {
        if (g_urn_fx_helpers[i].helper_ptr == helper_ptr) {
            g_urn_fx_helpers[i].packed_map = packed_map;
            return;
        }
    }
    if (g_urn_fx_helpers_cnt < g_urn_fx_helpers.size()) {
        g_urn_fx_helpers[g_urn_fx_helpers_cnt++] = {helper_ptr, packed_map};
    }
}

bool UntrackUrnFxHelper(u64 helper_ptr, u32& out_packed_map) {
    if (helper_ptr < 0x10000ull) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_urn_fx_helpers_mtx);
    for (u32 i = 0; i < g_urn_fx_helpers_cnt; ++i) {
        if (g_urn_fx_helpers[i].helper_ptr == helper_ptr) {
            out_packed_map = g_urn_fx_helpers[i].packed_map;
            g_urn_fx_helpers[i] = g_urn_fx_helpers[--g_urn_fx_helpers_cnt];
            return true;
        }
    }
    return false;
}

void PS4_SYSV_ABI UrnResidentFxHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!BbSettings::Get().urn_incense_fix.load(std::memory_order_relaxed)) {
        return;
    }
    if (!r || r->rbp < 0x10068ull || r->r8 < 0x10000ull) {
        return;
    }
    // Note: [rbp-0x68]/[rbp-0x60] live on the calling thread's stack (NOT tracked by
    // runtime_memory_is_mapped), and [r8+0x04] was just read by guest code at 0x1d560ac.
    const u32 inst_cnt = static_cast<u32>(r->rbx & 0xFFFFFFFFull);
    const u32 dmy_id = *reinterpret_cast<const u32*>(r->rbp - 0x68ull);
    auto* sfx_id_ptr = reinterpret_cast<u32*>(r->rbp - 0x60ull);
    const u32 unique_cnt = *reinterpret_cast<const u32*>(r->r8 + 0x04ull);
    if (dmy_id != 706u || *sfx_id_ptr != 924094u || inst_cnt != 1u || unique_cnt != 1u) {
        return;
    }
    *sfx_id_ptr = 924100u; // vanilla m24 silent/lightless incense smoke (tuned at load by UrnFxrTuneHook)
    TrackUrnFxHelper(r->r14, ReadCurrentPackedMapForHooks());
    const u32 n = g_urn_fx_swapped_count.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n == 1u) {
        std::printf("Incense urns fix: active (bare-lid dmy=706 urn flames -> rising incense smoke)\n");
    }
}

void PS4_SYSV_ABI UrnResidentFxBreakHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rax < 0x10000ull || r->r12 < 0x10000ull) {
        return;
    }
    u32 spawned_map = 0;
    if (!UntrackUrnFxHelper(r->r12, spawned_map)) {
        return;
    }
    // Only convert HardKill (0x2) -> graceful StopEmit (0x1) while still live inside the map
    // where the urn spawned; during map unload/warp away, allow the vanilla immediate kill (0x2).
    const u32 cur_map = ReadCurrentPackedMapForHooks();
    if (cur_map == 0u || (spawned_map != 0u && cur_map != spawned_map)) {
        return;
    }
    auto* fx_flags = reinterpret_cast<u8*>(r->rax + 0x10ull);
    *fx_flags = static_cast<u8>((*fx_flags & ~0x02u) | 0x01u);
}

inline bool TorchInstantExtinguishEnabled() noexcept {
    static const bool v = []() noexcept -> bool {
        if (const char* env = std::getenv("BB_TORCH_INSTANT_EXTINGUISH"); env && env[0] == '0') {
            return false;
        }
        return true;
    }();
    return v;
}

inline u32 TorchFadeOutFrames() noexcept {
    static const u32 v = []() noexcept -> u32 {
        if (const char* env = std::getenv("BB_TORCH_FADEOUT_FRAMES"); env && env[0] != '\0') {
            char* end = nullptr;
            const long parsed = std::strtol(env, &end, 10);
            if (end != env && parsed >= 0 && parsed <= 30) {
                return static_cast<u32>(parsed);
            }
        }
        // Vanilla f000021051.fxr prop[29] = 30 frames (1.00 s linear fade-out) vs 0.50 s equip fade-in.
        // 10 frames (0.333 s linear) perceptually matches the 0.50 s sRGB fade-in curve cleanly without
        // either hanging in mid-air or snapping off like an electric bulb.
        return 10u;
    }();
    return v;
}

std::atomic<bool> g_fxr_load_hook_installed{false};
std::atomic<bool> g_torch_fxr_fade_logged{false};

void PS4_SYSV_ABI FxrLoadTuneHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rdi < 0x10000ull) {
        return;
    }
    const u32 sz = static_cast<u32>(r->rsi & 0xFFFFFFFFull);
    auto* buf = reinterpret_cast<u8*>(r->rdi);

    // 1. Matched Torch PointLight fade-out (f000021051.fxr, 62,872 B):
    //    PointLight action prop[29] (@0x44b0, tid=1 int const at +8 = 0x44b8) is loaded into
    //    FFXPointLightAction::m_fadeOutFrames (+0xac) and passed to LightManager::FadeOutAndReleaseLight
    //    (0x2301fa0 -> 0xee5920) as `frames * (1/30 s)` on dtor (0xf1e5e0 / 0xf1e630).
    //    Vanilla sets 30 frames (1.00 s) — 2x slower than the 0.50 s equip fade-in (prop[0]/[1]).
    //    Tuning prop[29] to 10 frames (0.333 s) matches the perceived equip fade-in curve smoothly
    //    without hanging in mid-air or snapping off like a light switch.
    if (sz == 62872u && TorchInstantExtinguishEnabled()) {
        const u32 magic = *reinterpret_cast<const u32*>(buf + 0x00u);
        const u32 fxr_id = *reinterpret_cast<const u32*>(buf + 0x38u);
        const u32 p29_tid = *reinterpret_cast<const u32*>(buf + 0x44b0u);
        auto* p29_val = reinterpret_cast<u32*>(buf + 0x44b8u);
        if (magic == 0x00525846u && fxr_id == 21051u && p29_tid == 1u && *p29_val == 30u) {
            const u32 target_frames = TorchFadeOutFrames();
            *p29_val = target_frames;
            if (!g_torch_fxr_fade_logged.exchange(true, std::memory_order_relaxed)) {
                std::printf("[TorchFx] Patched f000021051.fxr PointLight fadeOutFrames 30 -> %u "
                            "(%.2fs smooth extinguish)\n",
                            target_frames, double(target_frames) / 30.0);
            }
        }
        return;
    }

    // 2. Optional Built-in Patch: Incense Urns Fix (f000924100.fxr, 16,600 B, default OFF).
    if (sz != 16600u || !BbSettings::Get().urn_incense_fix.load(std::memory_order_relaxed)) {
        return;
    }
    const u32 magic = *reinterpret_cast<const u32*>(buf + 0x00u);
    const u32 fxr_id = *reinterpret_cast<const u32*>(buf + 0x38u);
    const float life0 = *reinterpret_cast<const float*>(buf + 0x21b0u);
    if (magic != 0x00525846u || fxr_id != 924100u || life0 != 15.0f) {
        return;
    }
    auto write_f = [buf](u32 off, float v) {
        *reinterpret_cast<float*>(buf + off) = v;
    };
    // Transplant FromSoftware's exact indoor incense smoke curves from f000924101.fxr
    // into silent/lightless f000924100.fxr AND remove 924100's baked +1.50m plaza-pedestal
    // Y-offset & 40-degree sideways wall-tilt so wisps curl straight out of each urn lid.
    write_f(0x1740u, 0.0f);   // outer transform Y (+1.50m -> 0.0m, flush on urn lid)
    write_f(0x1760u, 0.0f);   // outer transform X-angle (40 deg -> 0 deg, straight up)
    write_f(0x1f94u, 0.0f);   // baked outer Pos.y (+1.50m -> 0.0m)
    write_f(0x1fa0u, 0.0f);   // baked outer Quat.x (-0.3420 -> 0.0)
    write_f(0x1facu, 1.0f);   // baked outer Quat.w (0.9397 -> 1.0, identity rotation)
    write_f(0x19a8u, 0.0f);   // inner transform Y (-0.20m -> 0.0m)
    write_f(0x19b8u, 0.0f);   // inner transform Z (+0.20m -> 0.0m)
    write_f(0x1fc4u, 0.0f);   // baked inner Pos.y (-0.20m -> 0.0m)
    write_f(0x1fc8u, 0.0f);   // baked inner Pos.z (+0.20m -> 0.0m)
    // Lifetime (c85 @ 0x21a8 -> floats at +8/+12 = 0x21b0/0x21b4): 15.0 s -> 6.667 s
    write_f(0x21b0u, 6.667f);
    write_f(0x21b4u, 6.667f);
    // Flipbook timing (c5 @ 0x2018): [0, 1, 10, 15] -> [0, 0.1, 5.0, 6.667]
    write_f(0x201cu, 0.10f);
    write_f(0x2020u, 5.00f);
    write_f(0x2024u, 6.667f);
    // Size X curve (c13 #1 @ 0x2038): [0, 1, 6.667] -> [0.28, 0.48, 1.85]
    write_f(0x2040u, 6.667f);
    write_f(0x2044u, 0.28f);
    write_f(0x2048u, 0.48f);
    write_f(0x204cu, 1.85f);
    write_f(0x205cu, 0.7854f);
    // Size Y curve (c13 #2 @ 0x2068): [0, 1, 6.667] -> [0.12, 0.28, 1.85]
    write_f(0x2070u, 6.667f);
    write_f(0x2074u, 0.12f);
    write_f(0x2078u, 0.28f);
    write_f(0x207cu, 1.85f);
    write_f(0x208cu, 0.7854f);
    // Alpha fade-in curve (c21 @ 0x2098): [0, 1.0, 10.0, 15.0] -> [0, 0.10, 4.5, 6.667]
    write_f(0x209cu, 0.10f);
    write_f(0x20a0u, 4.50f);
    write_f(0x20a4u, 6.667f);
    // Upward velocity Y (@ 0x2114/0x211c/0x2124): 0.45 m/s -> 0.32 m/s
    write_f(0x2114u, 0.32f);
    write_f(0x211cu, 0.32f);
    write_f(0x2124u, 0.32f);
}

bool EnsureFxrLoadTuneHookInstalled() {
    if (g_fxr_load_hook_installed.load(std::memory_order_acquire)) {
        return true;
    }
    // 0x2ac9370 (FXR_Load): push rbp; mov rbp, rsp; push r15 (6 bytes, zero rel branches)
    constexpr std::array<u8, 6> fxr_load_code{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    const bool ok = Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x2ac9370ull),
                                               fxr_load_code, 0, FxrLoadTuneHook);
    if (ok) {
        g_fxr_load_hook_installed.store(true, std::memory_order_release);
    }
    return ok;
}

bool InstallUrnResidentFxHook() {
    if (!BbSettings::Get().urn_incense_fix.load(std::memory_order_relaxed)) {
        return false; // default OFF: zero urn hooks installed, 100% vanilla PS4 urns
    }
    // 0x1d5610d (ResidentFxHelper::AttachResidentFx): cmp ebx, 0x7fffffff
    constexpr std::array<u8, 6> attach_code{0x81, 0xfb, 0xff, 0xff, 0xff, 0x7f};
    const bool ok_attach = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x1d5610dull), attach_code, 0, UrnResidentFxHook);
    if (ok_attach) {
        // 0x1d563bc (ResidentFxHelper::~ResidentFxHelper): mov rdi, [rbx]; test rdi, rdi
        // Runs immediately after 0x1d563b8 (or BYTE PTR [rax+0x10], 0x2) with zero relative branches.
        constexpr std::array<u8, 6> break_code{0x48, 0x8b, 0x3b, 0x48, 0x85, 0xff};
        (void)Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x1d563bcull),
                                         break_code, 0, UrnResidentFxBreakHook);
        (void)EnsureFxrLoadTuneHookInstalled();
    }
    return ok_attach;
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
            float px = 0.0f, py = 0.0f, pz = 0.0f, rot_deg = 0.0f;
            bool has_rot = false;
            if (packed != 0u && ReadLocalPlayerPhysicsPosForHooks(px, py, pz, &rot_deg, &has_rot)) {
                g_loc_px.store(px, std::memory_order_relaxed);
                g_loc_py.store(py, std::memory_order_relaxed);
                g_loc_pz.store(pz, std::memory_order_relaxed);
                g_loc_has_pos.store(true, std::memory_order_relaxed);
                if (has_rot) {
                    g_loc_char_rot_deg.store(rot_deg, std::memory_order_relaxed);
                }
                g_loc_has_rot.store(has_rot, std::memory_order_relaxed);
            } else {
                g_loc_has_pos.store(false, std::memory_order_relaxed);
                g_loc_has_rot.store(false, std::memory_order_relaxed);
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
        // Keep live camera yaw/pitch fresh every frame (2 L1-hot float reads) so Copy/Use in
        // `Insert -> Travel` always captures the exact frame angle with zero 16-frame staleness.
        // Note: NEVER set `cam_layout->reset_cut_flag = 1` here — that forces Bloodborne's
        // camera-cut reset branch at 0x143bcd0 which skips 0x143cde0 (mouse look) and 0x143ce67!
        if (g_cam_snap_frames.load(std::memory_order_acquire) > 0 &&
            SteadyNowMsLoc() > g_cam_snap_deadline_ms.load(std::memory_order_relaxed)) {
            g_cam_snap_frames.store(0, std::memory_order_release);
        }
        bool force_snap_pivot = false;
        int piv_rem = g_pivot_snap_frames.load(std::memory_order_acquire);
        if (piv_rem > 0) {
            if (SteadyNowMsLoc() > g_pivot_snap_deadline_ms.load(std::memory_order_relaxed)) {
                g_pivot_snap_frames.store(0, std::memory_order_release);
            } else {
                force_snap_pivot = true;
                while (piv_rem > 0 &&
                       !g_pivot_snap_frames.compare_exchange_weak(
                           piv_rem, piv_rem - 1, std::memory_order_acq_rel,
                           std::memory_order_relaxed)) {
                }
            }
        }
        if (camera && IsReadableGuestRange(reinterpret_cast<u64>(camera), 0x148u)) {
            const auto* cam_layout =
                reinterpret_cast<const BbCameraFollow::ChrExFollowCamLayout*>(camera);
            const float pitch_rad = cam_layout->angle_pitch;
            const float yaw_rad = cam_layout->angle_yaw;
            if (std::isfinite(pitch_rad) && std::isfinite(yaw_rad)) {
                g_loc_cam_pitch_deg.store(pitch_rad * BbCameraFollow::kRadToDeg,
                                          std::memory_order_relaxed);
                g_loc_cam_yaw_deg.store(yaw_rad * BbCameraFollow::kRadToDeg,
                                        std::memory_order_relaxed);
                g_loc_has_cam.store(true, std::memory_order_relaxed);
            }
        }
        const float ladder_vis_off_y = g_ladder_smoother.CurrentOffsetY();
        if (ladder_vis_off_y != 0.0f) {
            xmm_area[1] += ladder_vis_off_y;
        }
        const int mode = BbSettings::Get().camera_follow_mode.load(std::memory_order_relaxed);
        g_cam_follow_state.ComputePivot(camera, prev_pivot_rebased, xmm_area, mode,
                                        force_snap_pivot);
        return;
    }
    const int mode = BbSettings::Get().camera_follow_mode.load(std::memory_order_relaxed);
    g_cam_follow_state.ComputePivot(camera, prev_pivot_rebased, xmm_area, mode, false);
}

// =================================================================================================
// Phase 2 Milestones 1-3: Enhanced Dynamic Light Shadows
//   - 512px cubemap pool (512x4 / 256x6 / 128x4 / 64x2)
//   - Camera-invariant 3D distance hysteresis LOD + gentle flame-jitter EMA damping
//   - Smart Bucket A -> Bucket C promotion (Hunter's Torch, Hand Lantern, Enemy Torches, Campfires,
//     Wall Sconces, Chalice Urns/Braziers) with Player Fill-Light exclusion, wrist/hip clearance,
//     stickiness hysteresis, and 0.22-0.35s smooth temporal fade-in/out
// Verified on CUSA03173 v1.09 eboot.bin:
//   - 0x221b14e: LocalShadowPoolConfig ([rbp-0x58], 10 x u32) right before `call sub_22440b0`
//   - 0x22a5c9a: `lea r14, [rbp-0x8b0]` right before main-scene shadow allocation loop `0x22a5cb0`
//       [rbp-0xc08]: GXPackedLight** light_ptrs, [rbp-0xc00]: u32 count, [rbp-0x8b0]: render_ctx
//   - 0xea0a33 : `cmp byte ptr [rbx+0xa0], 0` inside `sub_0ea0a20(GXPackedPointLight*, render_ctx*, pool*)`
//   - GXPackedPointLight (0xc0 B, packed by sub_0ea0610; vtbl[+0x18] == ImageBase + 0xea0a20):
//       +0x14: u32 bucket_type (0x65=PBR unshadowed -> 0x66, 0x6a=Legacy unshadowed -> 0x6b)
//       +0x30: vec4(diffuse_rgb, spec_exp)
//       +0x40: vec4(specular_rgb, spec_luma)
//       +0x60: vec4 shadow_origin_view = col0*Sx + col1*Sy + col2*Sz + col3 (cols at render_ctx+0x10..0x40)
//       +0x7c: float radius
//       +0x80: vec4 shadow_origin_world (Sx, Sy, Sz, 1.0)
//       +0x98: float lod_score (<0.1 -> Lod0, <0.4 -> Lod1, <2.0 -> Lod2, <=15.0 -> Lod3, >15.0 -> Off)
//       +0x9c: float shadow_strength
//       +0xa0: u8 wants_shadow
// =================================================================================================
std::atomic<bool> g_dyn_shadow_pool_expanded{false};
std::atomic<int> g_dyn_shadow_pool_cap_cubes{8};
std::atomic<bool> g_dyn_shadow_ext_hook_installed{false};
std::atomic<bool> g_dyn_shadow_enhanced_logged{false};
std::atomic<bool> g_dyn_shadow_promo_logged{false};
std::atomic<bool> g_dyn_shadow_casters_logged{false};
std::atomic<bool> g_dyn_shadow_viewmat_warned{false};
std::atomic<bool> g_dyn_preloop_installed{false};
std::mutex g_dyn_shadow_mutex;

struct DynShadowNearEntry {
    const void* packed = nullptr;
    float near_m = 0.0f;
};
constexpr size_t kDynShadowNearCap = 32u;
std::array<DynShadowNearEntry, kDynShadowNearCap> g_dyn_shadow_near_table{};
size_t g_dyn_shadow_near_count = 0;

struct DynamicShadowTrackSlot {
    bool active = false;
    bool promoted_last_frame = false;
    bool is_stationary_world = false;
    bool is_moving_carrier = false;
    bool ever_far_from_player = false;
    bool has_prev_raw = false;
    bool idle_locked = false;
    bool was_lod0 = false;
    bool is_hand_lantern = false;
    bool was_hiz_occluded_last_frame = false;
    u8 hiz_occluded_frames = 0u;
    u64 last_frame_id = 0;
    u64 last_seen_us = 0;
    u64 moving_until_us = 0;
    float raw_pos[3]{0.0f, 0.0f, 0.0f};
    float prev_raw_pos[3]{0.0f, 0.0f, 0.0f};
    float smooth_pos[3]{0.0f, 0.0f, 0.0f};
    float smooth_vel[3]{0.0f, 0.0f, 0.0f};
    float anchor_pos[3]{0.0f, 0.0f, 0.0f};
    float idle_settle_anchor[3]{0.0f, 0.0f, 0.0f};
    float idle_settled_sec = 0.0f;
    float player_moved_while_still = 0.0f;
    float radius = 0.0f;
    float smooth_radius = 0.0f;
    float smooth_luma = 0.0f;
    float promo_fade = 0.0f;
    float ts_accum_dt = 0.0f;
    int tier = 1;
};

constexpr size_t kDynShadowTrackCapacity = 128u;
constexpr u64 kDynShadowSlotExpireUs = 1500000ull; // 1.5 s wall-clock expiry (immune to 120 FPS spins)
std::array<DynamicShadowTrackSlot, kDynShadowTrackCapacity> g_dyn_shadow_tracks{};
u64 g_dyn_shadow_frame_id = 0;
u64 g_dyn_shadow_last_call_us = 0;

// Live Point-Light Inspector snapshot (only populated while Insert -> Developer Debug -> Light Inspector is ON).
constexpr size_t kLightInspectCap = 16u;
std::mutex g_light_inspect_mutex;
std::array<BbGuestHooks::PointLightInspectEntry, kLightInspectCap> g_light_inspect_snap{};
size_t g_light_inspect_count = 0;

// Thread-safe multi-mute key set for Nearby Lights Inspector (<= 64 keys, 0 mutexes per light).
std::mutex g_light_mute_mutex;
std::array<u64, BbGuestHooks::kMaxMutedLightKeys> g_light_mute_keys{};
size_t g_light_mute_len = 0u;
std::atomic<size_t> g_light_mute_count{0u};
std::atomic<u64> g_light_mute_epoch{0u};

inline u64 ComputePointLightInspectKey(const float pos[3], float radius) noexcept {
    // Quantize position to 0.5 m grid + radius to 0.5 m so static & slightly flickering lights keep a stable key.
    const auto qx = static_cast<u64>(static_cast<s64>(std::llround(double(pos[0]) * 2.0))) & 0xFFFFFull;
    const auto qy = static_cast<u64>(static_cast<s64>(std::llround(double(pos[1]) * 2.0))) & 0xFFFFFull;
    const auto qz = static_cast<u64>(static_cast<s64>(std::llround(double(pos[2]) * 2.0))) & 0xFFFFFull;
    const auto qr = static_cast<u64>(std::clamp(static_cast<int>(std::lround(radius * 2.0f)), 0, 15)) & 0xFull;
    const u64 k = (qx << 44) | (qy << 24) | (qz << 4) | qr;
    return (k == 0ull) ? 1ull : k;
}
u64 g_dyn_shadow_frame_start_us = 0;
u64 g_dyn_shadow_last_dump_us = 0;
u64 g_dyn_shadow_preloop_fid = 0;
float g_dyn_shadow_dt = 1.0f / 60.0f;
float g_dyn_shadow_smooth_dt = 1.0f / 60.0f;
bool g_dyn_has_prev_player = false;
float g_dyn_prev_player[3]{0.0f, 0.0f, 0.0f};
bool g_dyn_has_prev_cam = false;
float g_dyn_prev_cam_eye[3]{0.0f, 0.0f, 0.0f};
float g_dyn_prev_cam_fwd[3]{0.0f, 0.0f, 1.0f};
u64 g_dyn_hiz_last_applied_gen = 0ull;
std::atomic<bool> g_dyn_hiz_active_logged{false};
std::mutex g_dyn_hiz_query_mutex;
std::atomic<bool> g_dyn_hiz_query_pending{false};
BbGuestHooks::DynShadowHizQueryBatch g_dyn_hiz_query_box{};
std::mutex g_dyn_hiz_result_mutex;
std::atomic<bool> g_dyn_hiz_result_valid{false};
BbGuestHooks::DynShadowHizResult g_dyn_hiz_result_box{};
int g_dyn_shadow_last_mode = -1;
u64 g_dyn_shadow_instant_until_us = 0ull;

struct LocalShadowTimeSliceSeqBox {
    std::atomic<u32> seq{0u};
    BbGuestHooks::LocalShadowTimeSliceInfo data{};
};
LocalShadowTimeSliceSeqBox g_local_shadow_ts_box{};

inline bool LocalShadowTimeSliceEnabled() noexcept {
    static const bool enabled = []() noexcept {
        const char* env = std::getenv("BB_LOCAL_SHADOW_TIMESLICE");
        if (!env || env[0] == '\0') {
            return true;
        }
        return std::atoi(env) != 0;
    }();
    return enabled;
}

inline u32 ComputeLocalShadowTimeSliceStride(float smooth_dt) noexcept {
    if (!LocalShadowTimeSliceEnabled() || smooth_dt >= 0.0115f) {
        return 1u; // < ~87 FPS or explicitly disabled -> 100% native every-frame cadence
    }
    if (smooth_dt >= 0.0069f) {
        return 2u; // ~87..145 FPS -> ~44..72 Hz staggered distant/enemy-torch cadence
    }
    return 3u; // > ~145 FPS -> ~48..60+ Hz staggered distant/enemy-torch cadence
}

inline void PublishLocalShadowTimeSliceInfo(
    const BbGuestHooks::LocalShadowTimeSliceInfo& info) noexcept {
    const u32 s = g_local_shadow_ts_box.seq.load(std::memory_order_relaxed);
    g_local_shadow_ts_box.seq.store(s + 1u, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    g_local_shadow_ts_box.data = info;
    std::atomic_thread_fence(std::memory_order_release);
    g_local_shadow_ts_box.seq.store(s + 2u, std::memory_order_release);
}
bool g_dyn_shadow_cam_planes_valid = false;
float g_dyn_shadow_cam_planes[6][4]{};
float g_dyn_shadow_cam_fwd_sign = 1.0f;
std::thread::id g_dyn_shadow_cam_thread{};
std::atomic<u64> g_dyn_shadow_faces_tested{0};
std::atomic<u64> g_dyn_shadow_faces_culled{0};
std::atomic<bool> g_dyn_shadow_face_cull_logged{false};
std::atomic<bool> g_dyn_shadow_face_cull_game_logged{false};

inline bool DynShadowFaceCullEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_DYN_SHADOW_FACE_CULL");
        return !env || (env[0] != '0');
    }();
    return enabled;
}

inline u64 SteadyNowUsDyn() noexcept {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

inline bool DynShadowPromoteEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_DYN_SHADOW_PROMOTE");
        return !env || (env[0] != '0');
    }();
    return enabled;
}

inline bool DynShadowExtFacesEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_DYN_SHADOW_EXT_FACES");
        return !env || (env[0] != '0');
    }();
    return enabled;
}

inline bool DynShadowDumpEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_DYN_SHADOW_DUMP");
        return env && env[0] == '1';
    }();
    return enabled;
}

inline u64 DynShadowCasterMaskBits() noexcept {
    static const u64 mask = []() -> u64 {
        if (const char* env = std::getenv("BB_DYN_SHADOW_ALL_CASTERS"); env && env[0] == '0') {
            return 0x4ull;
        }
        if (const char* env = std::getenv("BB_DYN_SHADOW_CASTER_MASK"); env && env[0] != '\0') {
            char* end = nullptr;
            const unsigned long long v = std::strtoull(env, &end, 0);
            if (end != env && v != 0ull) {
                return static_cast<u64>(v & 0x3full);
            }
        }
        // Bit 0 (Opaque G-Buffer = 0x1) | Bit 1 (CSM = 0x2) | Bit 2 (VSM = 0x4):
        // Unlocks true 3D cubemap shadows for ALL solid opaque architecture & props including
        // indoor walls, stone pillars, arches, steps, candlesticks, urns, statues, and furniture
        // (FromSoftware tagged indoor walls/pillars/candlesticks with bit 0 only in many interiors).
        return 0x7ull;
    }();
    return mask;
}

inline float DynShadowEnvFloat(const char* name, float def_val, float lo, float hi) noexcept {
    if (const char* env = std::getenv(name); env && env[0] != '\0') {
        char* end = nullptr;
        const float v = std::strtof(env, &end);
        if (end != env && std::isfinite(v)) {
            return std::clamp(v, lo, hi);
        }
    }
    return def_val;
}

inline float DynShadowTorchNearM() noexcept {
    static const float v = DynShadowEnvFloat("BB_DYN_SHADOW_TORCH_NEAR", 0.26f, 0.01f, 0.60f);
    return v;
}

inline float DynShadowEnemyTorchNearM() noexcept {
    static const float v = DynShadowEnvFloat("BB_DYN_SHADOW_ENEMY_TORCH_NEAR", 0.28f, 0.01f, 0.60f);
    return v;
}

inline float DynShadowLanternNearM() noexcept {
    static const float v = DynShadowEnvFloat("BB_DYN_SHADOW_LANTERN_NEAR", 0.22f, 0.01f, 0.60f);
    return v;
}

inline bool DynShadowLanternSkipPlayerEnabled() noexcept {
    static const bool enabled = []() noexcept {
        const char* env = std::getenv("BB_DYN_SHADOW_LANTERN_SKIP_PLAYER");
        return !env || (env[0] != '0');
    }();
    return enabled;
}

inline bool DynShadowHizCullEnabled() noexcept {
    static const bool enabled = []() noexcept {
        return BbDynShadow::ParseDynShadowHizCullEnv(std::getenv("BB_DYN_SHADOW_HIZ_CULL"));
    }();
    return enabled;
}

inline float DynShadowWorldNearM() noexcept {
    static const float v = DynShadowEnvFloat("BB_DYN_SHADOW_WORLD_NEAR", 0.22f, 0.01f, 0.40f);
    return v;
}

inline float DynShadowStationaryFireNearM(float radius) noexcept {
    // Indoor sconces, candles, and small braziers (r <= 8.5 m) keep crisp 0.14 m nearZ so close
    // props (bottles, urns, candlesticks) cast sharp shadows. Giant outdoor bonfires/pyres
    // (r > 8.5 m, e.g. Central Yharnam Plaza bonfire) sit inside a ~1.0-1.4 m pile of charred
    // logs/bones/corpses; scaling nearZ clears the pyre core so logs inside the fire never cast
    // huge dark wedges blocking 80% of the plaza, while characters/carriages/pillars cast crisp shadows.
    static const float max_bonfire_near =
        DynShadowEnvFloat("BB_DYN_SHADOW_BONFIRE_NEAR", 1.55f, 0.14f, 2.50f);
    const float base = DynShadowWorldNearM();
    if (radius <= 8.5f) {
        return base;
    }
    return std::clamp(base + (radius - 8.5f) * 0.24f, base, max_bonfire_near);
}

inline bool ReadViewMatVerified(u64 render_ctx_addr, const float orig_world[3], const u8* packed,
                                float out_cols[4][4]) noexcept {
    if (render_ctx_addr < 0x10000ull) {
        return false;
    }
    float orig_view[4]{};
    std::memcpy(out_cols, reinterpret_cast<const void*>(render_ctx_addr + 0x10ull), sizeof(float) * 16u);
    std::memcpy(orig_view, packed + 0x60, sizeof(orig_view));
    float chk[3]{};
    for (int c = 0; c < 3; ++c) {
        chk[c] = out_cols[0][c] * orig_world[0] + out_cols[1][c] * orig_world[1] +
                 out_cols[2][c] * orig_world[2] + out_cols[3][c];
    }
    const float err = std::fabs(chk[0] - orig_view[0]) + std::fabs(chk[1] - orig_view[1]) +
                      std::fabs(chk[2] - orig_view[2]);
    if (std::isfinite(err) && err < 0.05f) {
        return true;
    }
    if (!g_dyn_shadow_viewmat_warned.exchange(true, std::memory_order_relaxed)) {
        std::printf("[DynShadow] Note: ViewMat invariant mismatch (err=%.4f); skipping origin offset\n",
                    err);
    }
    return false;
}

inline void ApplyShadowOrigin(u8* packed, const float orig_world[4], const float target_world[3],
                              const float cols[4][4]) noexcept {
    const float dx = target_world[0] - orig_world[0];
    const float dy = target_world[1] - orig_world[1];
    const float dz = target_world[2] - orig_world[2];
    if (dx * dx + dy * dy + dz * dz <= 1.0e-10f) {
        return;
    }
    float new_world[4] = {target_world[0], target_world[1], target_world[2], orig_world[3]};
    float new_view[4]{};
    for (int c = 0; c < 4; ++c) {
        new_view[c] = cols[0][c] * target_world[0] + cols[1][c] * target_world[1] +
                      cols[2][c] * target_world[2] + cols[3][c];
    }
    std::memcpy(packed + 0x80, new_world, sizeof(new_world));
    std::memcpy(packed + 0x60, new_view, sizeof(new_view));
}

int MatchOrAllocDynShadowSlot(u64 fid, u64 now_us, const float orig_world[3], float radius,
                              float d_player, int min_tier, bool& out_is_new) noexcept {
    int best_idx = -1;
    float best_d2 = 0.85f * 0.85f;
    for (size_t i = 0; i < kDynShadowTrackCapacity; ++i) {
        const auto& slot = g_dyn_shadow_tracks[i];
        if (!slot.active || slot.last_frame_id == fid ||
            (now_us > slot.last_seen_us && (now_us - slot.last_seen_us) > kDynShadowSlotExpireUs)) {
            continue;
        }
        const float rad_tol = std::max(0.5f, radius * 0.35f);
        if (std::fabs(slot.radius - radius) > rad_tol) {
            continue;
        }
        const float ex = orig_world[0] - slot.raw_pos[0];
        const float ey = orig_world[1] - slot.raw_pos[1];
        const float ez = orig_world[2] - slot.raw_pos[2];
        const float d2 = ex * ex + ey * ey + ez * ez;
        if (d2 < best_d2) {
            best_d2 = d2;
            best_idx = int(i);
        }
    }
    if (best_idx >= 0) {
        out_is_new = false;
        return best_idx;
    }
    int lru_idx = 0;
    u64 oldest_us = ~0ull;
    for (size_t i = 0; i < kDynShadowTrackCapacity; ++i) {
        const auto& slot = g_dyn_shadow_tracks[i];
        if (!slot.active ||
            (now_us > slot.last_seen_us && (now_us - slot.last_seen_us) > kDynShadowSlotExpireUs)) {
            lru_idx = int(i);
            break;
        }
        if (slot.last_seen_us < oldest_us) {
            oldest_us = slot.last_seen_us;
            lru_idx = int(i);
        }
    }
    auto& s = g_dyn_shadow_tracks[size_t(lru_idx)];
    s = {};
    s.active = true;
    s.last_seen_us = now_us;
    s.raw_pos[0] = orig_world[0];
    s.raw_pos[1] = orig_world[1];
    s.raw_pos[2] = orig_world[2];
    s.prev_raw_pos[0] = orig_world[0];
    s.prev_raw_pos[1] = orig_world[1];
    s.prev_raw_pos[2] = orig_world[2];
    s.has_prev_raw = true;
    s.smooth_pos[0] = orig_world[0];
    s.smooth_pos[1] = orig_world[1];
    s.smooth_pos[2] = orig_world[2];
    s.anchor_pos[0] = orig_world[0];
    s.anchor_pos[1] = orig_world[1];
    s.anchor_pos[2] = orig_world[2];
    s.idle_settle_anchor[0] = orig_world[0];
    s.idle_settle_anchor[1] = orig_world[1];
    s.idle_settle_anchor[2] = orig_world[2];
    s.radius = radius;
    s.smooth_radius = radius;
    const float d_eff = BbDynShadow::ComputeDynShadowEffectiveDist(d_player, radius);
    s.tier = BbDynShadow::InitialDynShadowTier(d_eff, min_tier);
    out_is_new = true;
    return lru_idx;
}

inline void UpdateStationaryWorldFlag(DynamicShadowTrackSlot& s, const float orig_world[3],
                                      float horiz_d, float player_step, u64 now_us) noexcept {
    constexpr u64 kMovingHoldUs = 1000000ull; // stay in moving mode for 1.0 s after last >8.5 cm move
    if (horiz_d > 2.05f) {
        // Physically beyond player arm+torch reach: permanently exclude from player-held classification.
        s.ever_far_from_player = true;
    }
    const float ax = orig_world[0] - s.anchor_pos[0];
    const float ay = orig_world[1] - s.anchor_pos[1];
    const float az = orig_world[2] - s.anchor_pos[2];
    const float drift = std::sqrt(ax * ax + ay * ay + az * az);
    if (drift > 0.085f) {
        s.is_stationary_world = false;
        s.is_moving_carrier = true;
        s.moving_until_us = now_us + kMovingHoldUs;
        s.player_moved_while_still = 0.0f;
        s.anchor_pos[0] = orig_world[0];
        s.anchor_pos[1] = orig_world[1];
        s.anchor_pos[2] = orig_world[2];
        return;
    }
    if (now_us < s.moving_until_us) {
        // Recently moved (>8.5 cm): keep tracking smoothly as a moving carrier (e.g. walking enemy
        // with a torch) instead of snapping back into the stationary deadzone on the very next frame.
        s.is_stationary_world = false;
        return;
    }
    if (horiz_d > 1.75f) {
        // Player Fill-Light is locked to the torso (<0.42 m) and an extended Torch/L2 reaches
        // up to ~1.55 m; any light beyond 1.75 m that stays anchored is strictly a world light.
        s.is_stationary_world = true;
        return;
    }
    if (player_step > 0.002f && drift < 0.03f) {
        s.player_moved_while_still += player_step;
        if (s.player_moved_while_still >= 0.25f) {
            s.is_stationary_world = true;
        }
    }
}

inline int UpdateHysteresisTier(int cur_tier, float d_eff, int min_tier) noexcept {
    return BbDynShadow::UpdateDynShadowHysteresisTier(cur_tier, d_eff, min_tier);
}

void UpdateFlameDamping(DynamicShadowTrackSlot& s, const float target_pos[3], float dt,
                        bool zero_lag, bool feet_still = false) noexcept {
    const float safe_dt = std::clamp(dt, 0.002f, 0.05f);
    float inst_vx = 0.0f, inst_vy = 0.0f, inst_vz = 0.0f;
    if (s.has_prev_raw) {
        const float inv_dt = 1.0f / safe_dt;
        inst_vx = (target_pos[0] - s.prev_raw_pos[0]) * inv_dt;
        inst_vy = (target_pos[1] - s.prev_raw_pos[1]) * inv_dt;
        inst_vz = (target_pos[2] - s.prev_raw_pos[2]) * inv_dt;
    }
    s.prev_raw_pos[0] = target_pos[0];
    s.prev_raw_pos[1] = target_pos[1];
    s.prev_raw_pos[2] = target_pos[2];
    s.has_prev_raw = true;

    if (zero_lag) {
        // Player-held Torch / Hand Lantern:
        // 1. Track smoothly every frame while moving, attacking, raising the torch, or decelerating
        //    from run/attack -> idle (NEVER freeze-and-snap in 5.5 cm steps on wall shadows!).
        // 2. Engage bit-identical idle lock ONLY after BOTH the player's feet AND the flame have
        //    remained calm inside a 4.2 cm rest sphere for 0.45 s continuously (0.000 m jump on lock).
        // 3. When exiting idle lock (walk/run/attack/L2 raise), blend smoothly over ~80 ms instead
        //    of teleporting 5.5 cm in a single frame.
        s.smooth_vel[0] = s.smooth_vel[1] = s.smooth_vel[2] = 0.0f;
        if (s.idle_locked) {
            const float dx = target_pos[0] - s.smooth_pos[0];
            const float dy = target_pos[1] - s.smooth_pos[1];
            const float dz = target_pos[2] - s.smooth_pos[2];
            if (feet_still && (dx * dx + dy * dy + dz * dz) <= (0.055f * 0.055f)) {
                return;
            }
            s.idle_locked = false;
            s.idle_settled_sec = 0.0f;
            s.idle_settle_anchor[0] = target_pos[0];
            s.idle_settle_anchor[1] = target_pos[1];
            s.idle_settle_anchor[2] = target_pos[2];
        } else {
            const float ax = target_pos[0] - s.idle_settle_anchor[0];
            const float ay = target_pos[1] - s.idle_settle_anchor[1];
            const float az = target_pos[2] - s.idle_settle_anchor[2];
            if (!feet_still || (ax * ax + ay * ay + az * az) > (0.042f * 0.042f)) {
                s.idle_settled_sec = 0.0f;
                s.idle_settle_anchor[0] = target_pos[0];
                s.idle_settle_anchor[1] = target_pos[1];
                s.idle_settle_anchor[2] = target_pos[2];
            } else {
                s.idle_settled_sec += safe_dt;
                if (s.idle_settled_sec >= 0.45f) {
                    s.idle_locked = true;
                    return;
                }
            }
        }
        const float rx = target_pos[0] - s.smooth_pos[0];
        const float ry = target_pos[1] - s.smooth_pos[1];
        const float rz = target_pos[2] - s.smooth_pos[2];
        const float rem = std::sqrt(rx * rx + ry * ry + rz * rz);
        if (rem <= 0.0004f || rem > 0.35f) {
            s.smooth_pos[0] = target_pos[0];
            s.smooth_pos[1] = target_pos[1];
            s.smooth_pos[2] = target_pos[2];
        } else {
            const float alpha = 1.0f - std::exp(-safe_dt * 28.0f);
            s.smooth_pos[0] += rx * alpha;
            s.smooth_pos[1] += ry * alpha;
            s.smooth_pos[2] += rz * alpha;
            const float ex = target_pos[0] - s.smooth_pos[0];
            const float ey = target_pos[1] - s.smooth_pos[1];
            const float ez = target_pos[2] - s.smooth_pos[2];
            const float post_rem = std::sqrt(ex * ex + ey * ey + ez * ez);
            if (post_rem > 0.020f) {
                const float pull = (post_rem - 0.020f) / post_rem;
                s.smooth_pos[0] += ex * pull;
                s.smooth_pos[1] += ey * pull;
                s.smooth_pos[2] += ez * pull;
            }
        }
        return;
    }
    if (s.is_stationary_world) {
        // Stationary world flames (wall sconces, altar candles, braziers) have procedural +-1-4 cm
        // flicker wobble every frame. Hold the shadow origin bit-identical inside a 6.5 cm deadzone
        // so stationary cubemap face matrices stay invariant and Step C / VsmShadowMemo cache static
        // faces at 0.00 ms GPU / CPU 3 while shadows stay rock-steady without micro-swim.
        s.smooth_vel[0] = s.smooth_vel[1] = s.smooth_vel[2] = 0.0f;
        const float sx = target_pos[0] - s.smooth_pos[0];
        const float sy = target_pos[1] - s.smooth_pos[1];
        const float sz = target_pos[2] - s.smooth_pos[2];
        const float delta = std::sqrt(sx * sx + sy * sy + sz * sz);
        if (delta < 0.065f) {
            return;
        }
        if (delta > 0.25f) {
            s.smooth_pos[0] = target_pos[0];
            s.smooth_pos[1] = target_pos[1];
            s.smooth_pos[2] = target_pos[2];
            return;
        }
        const float a_slow = 1.0f - std::exp(-safe_dt * 4.5f);
        s.smooth_pos[0] += sx * a_slow;
        s.smooth_pos[1] += sy * a_slow;
        s.smooth_pos[2] += sz * a_slow;
        return;
    }
    // Moving carrier light (e.g. walking/patrolling enemy holding a torch):
    // Decoupled velocity-feedforward tracker predicts steady carrier walking motion at ~0 lag
    // while low-passing Bloodborne's 30 Hz +-2-4 cm procedural flame-position wobble that otherwise
    // violently swings close-range shadows back and forth every frame.
    const float v_a = 1.0f - std::exp(-safe_dt * 6.0f);
    s.smooth_vel[0] += (inst_vx - s.smooth_vel[0]) * v_a;
    s.smooth_vel[1] += (inst_vy - s.smooth_vel[1]) * v_a;
    s.smooth_vel[2] += (inst_vz - s.smooth_vel[2]) * v_a;
    const float spd2 = s.smooth_vel[0] * s.smooth_vel[0] + s.smooth_vel[1] * s.smooth_vel[1] +
                       s.smooth_vel[2] * s.smooth_vel[2];
    if (spd2 > 100.0f) {
        const float sc = 10.0f / std::sqrt(spd2);
        s.smooth_vel[0] *= sc;
        s.smooth_vel[1] *= sc;
        s.smooth_vel[2] *= sc;
    }
    const float pred_x = s.smooth_pos[0] + s.smooth_vel[0] * safe_dt;
    const float pred_y = s.smooth_pos[1] + s.smooth_vel[1] * safe_dt;
    const float pred_z = s.smooth_pos[2] + s.smooth_vel[2] * safe_dt;
    const float ex = target_pos[0] - pred_x;
    const float ey = target_pos[1] - pred_y;
    const float ez = target_pos[2] - pred_z;
    const float err = std::sqrt(ex * ex + ey * ey + ez * ez);
    if (err > 0.40f) {
        // Teleport / respawn jump: snap cleanly without overshoot.
        s.smooth_pos[0] = target_pos[0];
        s.smooth_pos[1] = target_pos[1];
        s.smooth_pos[2] = target_pos[2];
        s.smooth_vel[0] = s.smooth_vel[1] = s.smooth_vel[2] = 0.0f;
        return;
    }
    const float blend = std::clamp((err - 0.030f) / 0.060f, 0.0f, 1.0f);
    const float freq_pos = 5.5f + 16.5f * (blend * blend);
    const float alpha = 1.0f - std::exp(-safe_dt * freq_pos);
    s.smooth_pos[0] = pred_x + ex * alpha;
    s.smooth_pos[1] = pred_y + ey * alpha;
    s.smooth_pos[2] = pred_z + ez * alpha;
    // Hard-cap residual lag <= 4.5 cm so a fast torch-swing attack never falls inside the carrier's body.
    const float rx = target_pos[0] - s.smooth_pos[0];
    const float ry = target_pos[1] - s.smooth_pos[1];
    const float rz = target_pos[2] - s.smooth_pos[2];
    const float rem = std::sqrt(rx * rx + ry * ry + rz * rz);
    if (rem > 0.045f) {
        const float pull = (rem - 0.045f) / rem;
        s.smooth_pos[0] += rx * pull;
        s.smooth_pos[1] += ry * pull;
        s.smooth_pos[2] += rz * pull;
    }
}

inline void UpdateRadiusStabilizer(DynamicShadowTrackSlot& s, float raw_radius) noexcept {
    if (s.smooth_radius <= 0.01f) {
        s.smooth_radius = raw_radius;
        return;
    }
    // Flickering flames (torches, sconces, braziers) wobble their point-light radius by +-0.5-3%
    // every frame (`packed + 0x7c`), changing shadow `far` (`cbScene[0..1]`) and projection terms
    // (`cbScene[208..211]`) every frame while diffuse/specular color flicker already carries the
    // visible flame animation. Hold `smooth_radius` bit-identical inside a 4% deadzone so BOTH
    // the shadow map and deferred lighting stay 100% matched and VsmShadowMemo caches static faces.
    const float tol = std::clamp(s.smooth_radius * 0.04f, 0.05f, 0.50f);
    if (std::fabs(raw_radius - s.smooth_radius) > tol) {
        s.smooth_radius = raw_radius;
    }
}

void PS4_SYSV_ABI LocalShadowPoolConfigHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r) {
        return;
    }
    if (const char* env = std::getenv("BB_DYN_SHADOW_POOL"); env && env[0] == '0') {
        return;
    }
    const u64 cfg_addr = r->rbp - 0x58ull;
    // Note: [rbp-0x58] lives on the calling thread's stack (not in runtime_memory_is_mapped).
    if (r->rbp < 0x10058ull) {
        return;
    }
    auto* cfg = reinterpret_cast<u32*>(cfg_addr);
    // Sanity-verify vanilla PS4 defaults: spot_base_res=512 (cfg[0]), cube_base_res=256 (cfg[5]).
    if (cfg[5] != 256u) {
        return;
    }
    const u32 old_res = cfg[5];
    const u32 old_s0 = cfg[6], old_s1 = cfg[7], old_s2 = cfg[8], old_s3 = cfg[9];
    // Phase 1 (144-face local shadows): upgrade cubemap tiers to 512x4 / 256x8 / 128x8 / 64x4 = 24
    // cubemaps (~49 MiB total VRAM, +12 MiB vs 16 slots). On low-VRAM GPUs or when
    // BB_DYN_SHADOW_EXT_FACES=0, keep the compact 512x4 / 256x6 / 128x4 / 64x2 = 16-cubemap pool.
    // Even when starting in Default mode, the expanded pool enables instant live Default <-> Enhanced
    // switching without restarting; Default mode remaps tiers down by 1 to stay at 256/128/64.
    const bool low_vram = Vulkan::Runtime::IsLocalShadowStaticCacheLowVram();
    const bool use_24_pool = DynShadowExtFacesEnabled() && !low_vram;
    cfg[5] = 512u;
    cfg[6] = 4u;
    cfg[7] = use_24_pool ? 8u : 6u;
    cfg[8] = use_24_pool ? 8u : 4u;
    cfg[9] = use_24_pool ? 4u : 2u;
    const int total_cubes = static_cast<int>(cfg[6] + cfg[7] + cfg[8] + cfg[9]);
    g_dyn_shadow_pool_cap_cubes.store(total_cubes, std::memory_order_release);
    g_dyn_shadow_pool_expanded.store(true, std::memory_order_release);
    std::printf("[DynShadow] LocalShadowPool cubemap tiers upgraded (%d cubes%s): "
                "512x%u, 256x%u, 128x%u, 64x%u (was %ux%u, %ux%u, %ux%u, %ux%u)\n",
                total_cubes, low_vram ? ", low-VRAM" : "",
                cfg[6], cfg[7], cfg[8], cfg[9], old_res, old_s0, old_res >> 1u, old_s1,
                old_res >> 2u, old_s2, old_res >> 3u, old_s3);
}

inline void SyncLightQueueMaxFaces(u32 target_faces) noexcept {
    const u64 gm = *reinterpret_cast<const volatile u64*>(ImageBase + 0x5540dd8ull);
    if (!IsReadableGuestRange(gm, 0x5880u)) {
        return;
    }
    const u64 p_lq = *reinterpret_cast<const volatile u64*>(gm + 0x5878ull);
    if (!IsReadableGuestRange(p_lq, 0x190u)) {
        return;
    }
    auto* max_faces_ptr = reinterpret_cast<u32*>(p_lq + 0x188ull);
    if (*max_faces_ptr != target_faces) {
        *max_faces_ptr = target_faces;
    }
}

// =================================================================================================
// Adaptive 4x4 Deferred LightGrid + 1x1 Job Split (M6-1, BB_LIGHT_GRID_RES)
//   - Stock PS4 uses 128x128px tiles (135 tiles @ 1080p, 240 @ 1440p) split across 3x3 = 9 EzWork
//     jobs (`0x513ae80`/`0x513ae84`), re-drawing every overlapping local light once per tile.
//   - Adaptive 4x4 tiles (W/4 x H/4 of max(render, output), clamped >= 128px) + 1x1 job split cuts
//     total frame draw calls by ~15-21% and eliminates 8/9 local-light binning jobs while keeping
//     GPU local-light overdraw neutral or faster than stock.
//   - Env `BB_LIGHT_GRID_RES`: unset/"default"/"quarter"/"4" -> 4x4; "0"/"stock"/"off" -> stock
//     128x128 + 3x3; "1"/"window" -> 1x1; "<N>" (1..16) -> NxN; "WxH"/"1080p"/"1440p"/"4k"/"deck" -> fixed.
// =================================================================================================
struct AdaptiveLightGridConfig {
    bool enabled = true;
    u32 tiles_per_axis = 4u;
    u32 fixed_w = 0u;
    u32 fixed_h = 0u;
};

const AdaptiveLightGridConfig& GetLightGridConfig() noexcept {
    static const AdaptiveLightGridConfig cfg = []() noexcept -> AdaptiveLightGridConfig {
        const char* env = std::getenv("BB_LIGHT_GRID_RES");
        if (!env || env[0] == '\0' || std::strcmp(env, "default") == 0 ||
            std::strcmp(env, "quarter") == 0) {
            return {true, 4u, 0u, 0u};
        }
        if (std::strcmp(env, "0") == 0 || std::strcmp(env, "stock") == 0 ||
            std::strcmp(env, "off") == 0) {
            return {false, 0u, 0x80u, 0x80u};
        }
        if (std::strcmp(env, "window") == 0) return {true, 1u, 0u, 0u};
        if (std::strcmp(env, "deck") == 0)   return {true, 0u, 1280u, 800u};
        if (std::strcmp(env, "1080p") == 0)  return {true, 0u, 1920u, 1080u};
        if (std::strcmp(env, "1440p") == 0)  return {true, 0u, 2560u, 1440u};
        if (std::strcmp(env, "4k") == 0 || std::strcmp(env, "2160p") == 0) {
            return {true, 0u, 3840u, 2160u};
        }
        char* end = nullptr;
        const unsigned long w = std::strtoul(env, &end, 0);
        if (end && (*end == 'x' || *end == 'X')) {
            const unsigned long h = std::strtoul(end + 1, nullptr, 0);
            if (w >= 16ul && h >= 16ul) {
                return {true, 0u, static_cast<u32>(std::clamp(w, 16ul, 16384ul)),
                        static_cast<u32>(std::clamp(h, 16ul, 16384ul))};
            }
            return {false, 0u, 0x80u, 0x80u};
        }
        if (w >= 1ul && w <= 16ul) {
            return {true, static_cast<u32>(w), 0u, 0u};
        }
        if (w > 16ul) {
            const u32 sz = static_cast<u32>(std::clamp(w, 16ul, 16384ul));
            return {true, 0u, sz, sz};
        }
        return {false, 0u, 0x80u, 0x80u};
    }();
    return cfg;
}

bool ComputeAdaptiveLightGridImpl(u32& out_w, u32& out_h) noexcept {
    const auto& cfg = GetLightGridConfig();
    if (!cfg.enabled) {
        out_w = 0x80u;
        out_h = 0x80u;
        return false;
    }
    if (cfg.fixed_w != 0u && cfg.fixed_h != 0u) {
        out_w = cfg.fixed_w;
        out_h = cfg.fixed_h;
        return true;
    }
    const auto& s = BbSettings::Get();
    const u32 rw = static_cast<u32>(std::max(1, s.active_render_width.load(std::memory_order_relaxed)));
    const u32 rh = static_cast<u32>(std::max(1, s.active_render_height.load(std::memory_order_relaxed)));
    const auto out_sz = BbSettings::CurrentOutput();
    const u32 fw = std::max(rw, static_cast<u32>(std::max(1, out_sz.width)));
    const u32 fh = std::max(rh, static_cast<u32>(std::max(1, out_sz.height)));
    const u32 n = std::max(1u, cfg.tiles_per_axis);
    out_w = std::clamp<u32>((fw + n - 1u) / n, 128u, 16384u);
    out_h = std::clamp<u32>((fh + n - 1u) / n, 128u, 16384u);
    return true;
}

void SyncAdaptiveLightGridRuntime() noexcept {
    u32 tw = 0x80u, th = 0x80u;
    if (!ComputeAdaptiveLightGridImpl(tw, th)) {
        return;
    }
    const u64 gm = *reinterpret_cast<const volatile u64*>(ImageBase + 0x5540dd8ull);
    if (!IsReadableGuestRange(gm, 0x78b0u)) {
        return;
    }
    auto* tile = reinterpret_cast<u32*>(gm + 0x78a8ull);
    if (tile[0] != tw || tile[1] != th) {
        static std::atomic<int> log_budget{0};
        if (log_budget.fetch_add(1, std::memory_order_relaxed) < 8) {
            std::printf("[LightGrid] Adaptive tile %ux%u -> %ux%u (Div 1x1)\n", tile[0], tile[1],
                        tw, th);
        }
        tile[0] = tw;
        tile[1] = th;
    }
}

void PS4_SYSV_ABI PreShadowLoopHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    SyncAdaptiveLightGridRuntime();
    if (!r || r->rbp < 0x10d00ull) {
        return;
    }
    const int mode = BbSettings::EffectiveDynamicShadowsMode();
    const bool inspect_on = BbSettings::Get().dbg_light_inspect.load(std::memory_order_relaxed);
    const bool mute_all =
        inspect_on && BbSettings::Get().dbg_light_mute_all.load(std::memory_order_relaxed);
    std::array<u64, BbGuestHooks::kMaxMutedLightKeys> muted_keys{};
    const size_t muted_key_count =
        (inspect_on && !mute_all && BbGuestHooks::GetMutedLightKeyCount() > 0u)
            ? BbGuestHooks::SnapshotMutedLightKeys(muted_keys.data(), muted_keys.size())
            : 0u;
    if (mode < 1 && !inspect_on) {
        SyncLightQueueMaxFaces(48u);
        PublishLocalShadowTimeSliceInfo({});
        return;
    }

    const u64 render_ctx_addr = r->rbp - 0x8b0ull;
    const u64 ptrs_addr = *reinterpret_cast<const u64*>(r->rbp - 0xc08ull);
    const u32 count = *reinterpret_cast<const u32*>(r->rbp - 0xc00ull);
    if (ptrs_addr < 0x10000ull || count == 0u || count > 2048u) {
        return;
    }

    // Read live player physics position on EVERY frame (4 pointer derefs, 0-frame lag).
    // g_loc_px only updates every 16 frames (~1.3 m stale while sprinting!), which previously
    // caused player-held Torch classification and damping to jitter during running.
    float ref_pos[3]{0.0f, 0.0f, 0.0f};
    bool have_player_pos = ReadLocalPlayerPhysicsPosForHooks(ref_pos[0], ref_pos[1], ref_pos[2]);
    if (!have_player_pos && g_loc_has_pos.load(std::memory_order_relaxed)) {
        ref_pos[0] = g_loc_px.load(std::memory_order_relaxed);
        ref_pos[1] = g_loc_py.load(std::memory_order_relaxed);
        ref_pos[2] = g_loc_pz.load(std::memory_order_relaxed);
        have_player_pos =
            std::isfinite(ref_pos[0]) && std::isfinite(ref_pos[1]) && std::isfinite(ref_pos[2]);
    }
    bool have_ref = have_player_pos;
    if (!have_ref) {
        float cam_w[3]{};
        // Verified GXCullContext (sub_2290dd0): +0x10 View, +0x50 Proj, +0x90 ViewProj,
        // +0xd0 InvView (camToWorld, eye at +0x100), +0x280 6 world-space frustum planes.
        std::memcpy(cam_w, reinterpret_cast<const void*>(render_ctx_addr + 0x100ull), sizeof(cam_w));
        if (std::isfinite(cam_w[0]) && std::isfinite(cam_w[1]) && std::isfinite(cam_w[2])) {
            ref_pos[0] = cam_w[0];
            ref_pos[1] = cam_w[1];
            ref_pos[2] = cam_w[2];
            have_ref = true;
        }
    }
    if (!have_ref) {
        return;
    }

    const bool expanded = g_dyn_shadow_pool_expanded.load(std::memory_order_acquire);
    const int pool_cap_cubes = g_dyn_shadow_pool_cap_cubes.load(std::memory_order_acquire);
    const bool ext_faces_active =
        (mode >= 2) && expanded && DynShadowExtFacesEnabled() &&
        g_dyn_shadow_ext_hook_installed.load(std::memory_order_acquire) && (pool_cap_cubes > 8);
    const u32 target_max_faces =
        ext_faces_active
            ? static_cast<u32>(std::clamp(pool_cap_cubes * 6, 48,
                                          int(BbDynShadow::kMaxLocalShadowFaces)))
            : 48u;
    SyncLightQueueMaxFaces(target_max_faces);
    const int face_cap = static_cast<int>(target_max_faces);
    const int sq = BbSettings::Get().shadow_quality.load(std::memory_order_relaxed);
    const int min_tier = (expanded && sq <= 1) ? 1 : 0;
    const int max_lod0 = expanded ? ((sq <= 1) ? 0 : ((sq == 2) ? 3 : 4)) : 2;
    static const int env_max_promo = []() -> int {
        if (const char* env = std::getenv("BB_DYN_SHADOW_MAX_PROMOTED"); env && env[0] != '\0') {
            char* end = nullptr;
            const long v = std::strtol(env, &end, 10);
            if (end != env && v >= 0 && v <= 24) {
                return static_cast<int>(v);
            }
        }
        return -1;
    }();
    const bool allow_promote = (mode >= 2) && DynShadowPromoteEnabled();
    const bool balanced_mode = (mode == 3);
    // Phase 1 (144-face extended local shadows): Balanced=12, High=16, Ultra=24 simultaneous
    // cubemaps (up to 144 faces via viewIdx banks 0/8/9); stock 48-face fallback keeps 5/6/7.
    const int max_total_cfg =
        (env_max_promo >= 0)
            ? std::clamp(env_max_promo + 1, 1, ext_faces_active ? pool_cap_cubes : 8)
            : BbDynShadow::ComputeEnhancedDynShadowMaxTotal(mode, sq,
                                                            ext_faces_active ? pool_cap_cubes : 8,
                                                            ext_faces_active);
    const int max_promoted_cfg =
        (env_max_promo >= 0)
            ? std::min(env_max_promo, ext_faces_active ? pool_cap_cubes : 8)
            : (ext_faces_active ? max_total_cfg : ((sq <= 1) ? 4 : ((sq == 2) ? 5 : 7)));

    struct PromoCandidate {
        u8* packed = nullptr;
        int slot_idx = -1;
        int vis_faces = 6;
        u64 prev_frame_id = 0;
        bool is_new = false;
        bool was_promoted = false;
        bool is_player_held = false;
        bool is_hand_lantern = false;
        bool is_warm = false;
        bool balanced_blocked = false;
        bool hiz_blocked = false;
        bool exiting_hiz_occl = false;
        bool in_frustum = true;
        float orig_world[4]{};
        float radius = 0.0f;
        float d_player = 0.0f;
        float d_eff = 0.0f;
        float horiz_d = 0.0f;
        float dy = 0.0f;
        float diff_luma = 0.0f;
        float spec_luma = 0.0f;
        float score = 0.0f;
    };

    static constexpr float kTierScores[4] = {0.05f, 0.25f, 1.0f, 5.0f};
    constexpr u64 kPointLightAllocFn = ImageBase + 0xea0a20ull;
    constexpr u64 kSpotLightAllocFn = ImageBase + 0xea17c0ull;

    std::scoped_lock lk{g_dyn_shadow_mutex};
    const u64 now_us = SteadyNowUsDyn();
    const bool long_pause = (g_dyn_shadow_frame_start_us != 0ull &&
                             now_us > g_dyn_shadow_frame_start_us &&
                             (now_us - g_dyn_shadow_frame_start_us) > 500000ull);
    const bool mode_changed = (g_dyn_shadow_last_mode != mode);
    g_dyn_shadow_last_mode = mode;
    if (g_dyn_shadow_frame_start_us != 0ull && now_us > g_dyn_shadow_frame_start_us) {
        g_dyn_shadow_dt = std::clamp(float(now_us - g_dyn_shadow_frame_start_us) * 1.0e-6f,
                                     0.001f, 0.10f);
    } else {
        g_dyn_shadow_dt = 1.0f / 60.0f;
    }
    g_dyn_shadow_frame_start_us = now_us;
    g_dyn_shadow_last_call_us = now_us;
    const u64 fid = ++g_dyn_shadow_frame_id;
    g_dyn_shadow_preloop_fid = fid;
    g_dyn_shadow_near_count = 0;
    const float dt = g_dyn_shadow_dt;
    g_dyn_shadow_smooth_dt += (dt - g_dyn_shadow_smooth_dt) * 0.15f;
    const u32 ts_stride =
        (mode >= 1) ? ComputeLocalShadowTimeSliceStride(g_dyn_shadow_smooth_dt) : 1u;
    BbGuestHooks::LocalShadowTimeSliceInfo ts_pub{};
    if (have_player_pos) {
        ts_pub.player_pos[0] = ref_pos[0];
        ts_pub.player_pos[1] = ref_pos[1];
        ts_pub.player_pos[2] = ref_pos[2];
        ts_pub.flags = 1u;
    }
    ts_pub.stride = ts_stride;
    PublishLocalShadowTimeSliceInfo(ts_pub);

    // Extract and self-verify the main camera's 6 world-space frustum planes from
    // `GXCullContext` at `render_ctx_addr` (verified in sub_2290dd0 / sub_2291c30:
    //   +0x10 View, +0x50 Proj, +0x90 ViewProj, +0xd0 InvView/camToWorld,
    //   +0x120 GXCullVolume -> +0x280..+0x2d0 6 world-space frustum planes where
    //   `dot(pl.xyz, P) + pl.w <= 0` = inside)
    // so `LocalShadowFaceCullHook` can skip cubemap faces 100% outside the main camera frustum.
    g_dyn_shadow_cam_planes_valid = false;
    bool have_cam_basis = false;
    float cam_eye_w[3]{0.0f, 0.0f, 0.0f};
    float cam_fwd_w[3]{0.0f, 0.0f, 1.0f};
    if (DynShadowFaceCullEnabled()) {
        float cam_to_world[4][4]{};
        float raw_planes[6][4]{};
        std::memcpy(cam_to_world, reinterpret_cast<const void*>(render_ctx_addr + 0xd0ull),
                    sizeof(cam_to_world));
        std::memcpy(raw_planes, reinterpret_cast<const void*>(render_ctx_addr + 0x280ull),
                    sizeof(raw_planes));
        const float fx = cam_to_world[2][0];
        const float fy = cam_to_world[2][1];
        const float fz = cam_to_world[2][2];
        const float flen = std::sqrt(fx * fx + fy * fy + fz * fz);
        bool finite_ok = std::isfinite(flen) && flen > 0.95f && flen < 1.05f &&
                         std::isfinite(cam_to_world[3][0]) && std::isfinite(cam_to_world[3][1]) &&
                         std::isfinite(cam_to_world[3][2]);
        for (int j = 0; j < 6 && finite_ok; ++j) {
            const float nx = raw_planes[j][0];
            const float ny = raw_planes[j][1];
            const float nz = raw_planes[j][2];
            const float nd = raw_planes[j][3];
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (!std::isfinite(len) || len < 1.0e-5f || !std::isfinite(nd)) {
                finite_ok = false;
                break;
            }
            const float inv = 1.0f / len;
            g_dyn_shadow_cam_planes[j][0] = nx * inv;
            g_dyn_shadow_cam_planes[j][1] = ny * inv;
            g_dyn_shadow_cam_planes[j][2] = nz * inv;
            g_dyn_shadow_cam_planes[j][3] = nd * inv;
        }
        if (finite_ok) {
            auto pt_inside = [&](float x, float y, float z) noexcept -> bool {
                for (int j = 0; j < 6; ++j) {
                    const float d = g_dyn_shadow_cam_planes[j][0] * x +
                                    g_dyn_shadow_cam_planes[j][1] * y +
                                    g_dyn_shadow_cam_planes[j][2] * z +
                                    g_dyn_shadow_cam_planes[j][3];
                    if (d > 0.0f) {
                        return false;
                    }
                }
                return true;
            };
            const float ex = cam_to_world[3][0];
            const float ey = cam_to_world[3][1];
            const float ez = cam_to_world[3][2];
            const bool plus_in = pt_inside(ex + fx * 3.0f, ey + fy * 3.0f, ez + fz * 3.0f);
            const bool minus_in = pt_inside(ex - fx * 3.0f, ey - fy * 3.0f, ez - fz * 3.0f);
            if (plus_in != minus_in) {
                g_dyn_shadow_cam_fwd_sign = plus_in ? 1.0f : -1.0f;
                g_dyn_shadow_cam_planes_valid = true;
                g_dyn_shadow_cam_thread = std::this_thread::get_id();
                cam_eye_w[0] = ex;
                cam_eye_w[1] = ey;
                cam_eye_w[2] = ez;
                const float inv_f = g_dyn_shadow_cam_fwd_sign / flen;
                cam_fwd_w[0] = fx * inv_f;
                cam_fwd_w[1] = fy * inv_f;
                cam_fwd_w[2] = fz * inv_f;
                have_cam_basis = true;
            }
        }
    }

    float player_step = 0.0f;
    bool player_teleported = false;
    if (have_player_pos) {
        if (g_dyn_has_prev_player) {
            const float px = ref_pos[0] - g_dyn_prev_player[0];
            const float py = ref_pos[1] - g_dyn_prev_player[1];
            const float pz = ref_pos[2] - g_dyn_prev_player[2];
            const float d = std::sqrt(px * px + py * py + pz * pz);
            player_step = (d < 5.0f) ? d : 0.0f;
            player_teleported = (d > 10.0f);
        }
        g_dyn_prev_player[0] = ref_pos[0];
        g_dyn_prev_player[1] = ref_pos[1];
        g_dyn_prev_player[2] = ref_pos[2];
        g_dyn_has_prev_player = true;
    }
    if (mode_changed || long_pause || player_teleported) {
        g_dyn_shadow_instant_until_us = now_us + 500000ull;
    }

    // Phase 2: GPU Hi-Z Point-Light Sphere Occlusion Culling (CPU 1 consumer & query producer).
    // Fail-open on rapid camera turns (> ~10 deg/frame), camera teleports (> 1.5 m), stale GPU
    // readbacks (> 6 frames or BB_GPU_GBUF_MDI=0 / hiz_active=0), or BB_DYN_SHADOW_HIZ_CULL=0.
    float cam_fwd_dot = 1.0f;
    float cam_step_m = 0.0f;
    if (have_cam_basis && g_dyn_has_prev_cam) {
        cam_fwd_dot = cam_fwd_w[0] * g_dyn_prev_cam_fwd[0] +
                      cam_fwd_w[1] * g_dyn_prev_cam_fwd[1] +
                      cam_fwd_w[2] * g_dyn_prev_cam_fwd[2];
        const float cdx = cam_eye_w[0] - g_dyn_prev_cam_eye[0];
        const float cdy = cam_eye_w[1] - g_dyn_prev_cam_eye[1];
        const float cdz = cam_eye_w[2] - g_dyn_prev_cam_eye[2];
        cam_step_m = std::sqrt(cdx * cdx + cdy * cdy + cdz * cdz);
    }
    const bool cam_hiz_guard = BbDynShadow::IsDynShadowHizCameraGuardTriggered(
        have_cam_basis, g_dyn_has_prev_cam, cam_fwd_dot, cam_step_m);
    if (have_cam_basis) {
        g_dyn_prev_cam_eye[0] = cam_eye_w[0];
        g_dyn_prev_cam_eye[1] = cam_eye_w[1];
        g_dyn_prev_cam_eye[2] = cam_eye_w[2];
        g_dyn_prev_cam_fwd[0] = cam_fwd_w[0];
        g_dyn_prev_cam_fwd[1] = cam_fwd_w[1];
        g_dyn_prev_cam_fwd[2] = cam_fwd_w[2];
        g_dyn_has_prev_cam = true;
    } else {
        g_dyn_has_prev_cam = false;
    }
    const bool hiz_cull_enabled = (mode >= 2) && allow_promote && DynShadowHizCullEnabled();
    BbGuestHooks::DynShadowHizResult hiz_res{};
    const bool have_hiz_res = hiz_cull_enabled && BbGuestHooks::ReadDynShadowHizResult(hiz_res);
    const bool hiz_fresh =
        have_hiz_res && (hiz_res.query_gen <= fid) &&
        ((fid - hiz_res.query_gen) <= BbDynShadow::kDynShadowHizMaxStaleFrames);
    const bool hiz_fail_open =
        !hiz_cull_enabled || !hiz_fresh || cam_hiz_guard || player_teleported || long_pause ||
        mode_changed;
    if (hiz_fail_open) {
        for (auto& sl : g_dyn_shadow_tracks) {
            sl.hiz_occluded_frames = 0u;
        }
    } else if (hiz_res.query_gen > g_dyn_hiz_last_applied_gen) {
        g_dyn_hiz_last_applied_gen = hiz_res.query_gen;
        if (!g_dyn_hiz_active_logged.exchange(true, std::memory_order_relaxed)) {
            std::printf("[DynShadow] GPU Hi-Z point-light occlusion culling active "
                        "(reusing VkGbufMdiPass 1024x512 Max-Z pyramid, r_pad=1.05x+0.35m, "
                        "4x4 sphere, 6-frame hyst)\n");
        }
        const u32 n_res = std::min<u32>(hiz_res.count, u32(BbGuestHooks::kDynShadowHizMaxLights));
        for (u32 k = 0u; k < n_res; ++k) {
            const u16 sid = hiz_res.slot_ids[k];
            if (sid < kDynShadowTrackCapacity && g_dyn_shadow_tracks[sid].active) {
                const bool vis = ((hiz_res.vis_mask >> k) & 1ull) != 0ull;
                g_dyn_shadow_tracks[sid].hiz_occluded_frames =
                    BbDynShadow::UpdateDynShadowHizOcclusionFrames(
                        g_dyn_shadow_tracks[sid].hiz_occluded_frames, vis, false);
            }
        }
    }
    BbGuestHooks::DynShadowHizQueryBatch hiz_query{};
    int hiz_occl_count = 0;

    const bool do_dump =
        DynShadowDumpEnabled() &&
        (g_dyn_shadow_last_dump_us == 0ull || (now_us - g_dyn_shadow_last_dump_us) > 3000000ull);
    if (do_dump) {
        g_dyn_shadow_last_dump_us = now_us;
        const u64 f_tested = g_dyn_shadow_faces_tested.load(std::memory_order_relaxed);
        const u64 f_culled = g_dyn_shadow_faces_culled.load(std::memory_order_relaxed);
        std::printf("[DynShadow-Dump] Frame %llu (count=%u, player=(%.2f,%.2f,%.2f), sq=%d, "
                    "fcull=%llu/%llu=%.1f%%):\n",
                    static_cast<unsigned long long>(fid), count, ref_pos[0], ref_pos[1], ref_pos[2],
                    sq, static_cast<unsigned long long>(f_culled),
                    static_cast<unsigned long long>(f_tested),
                    f_tested ? (100.0 * double(f_culled) / double(f_tested)) : 0.0);
    }

    struct NativeCandidate {
        u8* packed = nullptr;
        u32 bucket = 0;
        int vis_faces = 6;
        float orig_world[4]{};
        float radius = 0.0f;
        float d_player = 0.0f;
        float d_eff = 0.0f;
        float horiz_d = 0.0f;
        float dy = 0.0f;
        float diff_rgb[3]{};
        float spec_luma = 0.0f;
        bool behind_cam = false;
        bool in_frustum = true;
    };

    const auto* const light_ptrs = reinterpret_cast<const u64*>(ptrs_addr);
    int spot_shadow_faces = 0;
    int lod0_used = 0;
    bool any_viewmat_ok = false;

    std::array<NativeCandidate, 64> native_lights{};
    size_t num_native = 0;
    std::array<PromoCandidate, 64> candidates{};
    size_t num_candidates = 0;
    bool has_player_held = false;

    auto compute_vis_faces = [&](const float pos[3], float rad) noexcept -> int {
        if (!g_dyn_shadow_cam_planes_valid || !DynShadowFaceCullEnabled()) {
            return 6;
        }
        return BbDynShadow::CountVisibleCubemapFaces(pos, rad, g_dyn_shadow_cam_planes);
    };

    std::array<BbGuestHooks::PointLightInspectEntry, 64u> inspect_buf{};
    size_t inspect_n = 0;
    auto push_inspect = [&](const float pos[3], float d_p, float hd, float dy_v, float rad,
                            const float rgb[3], float luma, bool warm, u8 kind, bool muted,
                            const char* status_str) {
        if (!inspect_on || inspect_n >= inspect_buf.size() || d_p > 35.0f) {
            return;
        }
        auto& e = inspect_buf[inspect_n++];
        e.key = ComputePointLightInspectKey(pos, rad);
        e.pos[0] = pos[0];
        e.pos[1] = pos[1];
        e.pos[2] = pos[2];
        e.d_player = d_p;
        e.horiz_d = hd;
        e.dy = dy_v;
        e.radius = rad;
        e.rgb[0] = rgb[0];
        e.rgb[1] = rgb[1];
        e.rgb[2] = rgb[2];
        e.luma = luma;
        e.is_warm = warm ? 1u : 0u;
        e.kind = kind;
        e.muted = muted ? 1u : 0u;
        std::snprintf(e.status, sizeof(e.status), "%s", status_str ? status_str : "");
    };

    // Whole-light main-camera frustum sphere test: if a point light's entire sphere of influence
    // `(orig_world, radius + 0.75 m)` lies strictly outside ANY of the 6 verified camera frustum
    // planes, zero visible screen pixels can ever receive photons from it -> skip all 6 faces on
    // CPU 1a, CPU 2, CPU 3, and GPU with 0.00 visual difference (0.75 m margin pre-warms cubemaps
    // slightly before the screen edge without pulling distant yard lamps through indoor walls).
    auto light_sphere_outside_camera = [&](const float pos[3], float rad,
                                           float dist_player) noexcept -> bool {
        if (!g_dyn_shadow_cam_planes_valid || dist_player <= 2.5f) {
            return false;
        }
        const float r_pad = rad + 0.75f;
        for (int j = 0; j < 6; ++j) {
            const float d = g_dyn_shadow_cam_planes[j][0] * pos[0] +
                            g_dyn_shadow_cam_planes[j][1] * pos[1] +
                            g_dyn_shadow_cam_planes[j][2] * pos[2] +
                            g_dyn_shadow_cam_planes[j][3];
            if (d > r_pad) {
                return true;
            }
        }
        return false;
    };

    auto eval_frustum_pos = [&](const float pos[3], float& out_max_pd, float& out_cos_v,
                                float& out_player_fwd_d) noexcept -> bool {
        if (!have_cam_basis) {
            out_max_pd = -1.0f;
            out_cos_v = 1.0f;
            out_player_fwd_d = 1.0f;
            return false;
        }
        float max_pd = -1.0e9f;
        for (int j = 0; j < 6; ++j) {
            const float pd = g_dyn_shadow_cam_planes[j][0] * pos[0] +
                             g_dyn_shadow_cam_planes[j][1] * pos[1] +
                             g_dyn_shadow_cam_planes[j][2] * pos[2] +
                             g_dyn_shadow_cam_planes[j][3];
            if (pd > max_pd) {
                max_pd = pd;
            }
        }
        const float vx = pos[0] - cam_eye_w[0];
        const float vy = pos[1] - cam_eye_w[1];
        const float vz = pos[2] - cam_eye_w[2];
        const float vlen = std::sqrt(vx * vx + vy * vy + vz * vz);
        out_max_pd = max_pd;
        out_cos_v =
            (vlen > 1e-4f)
                ? ((vx * cam_fwd_w[0] + vy * cam_fwd_w[1] + vz * cam_fwd_w[2]) / vlen)
                : 1.0f;
        out_player_fwd_d = (pos[0] - ref_pos[0]) * cam_fwd_w[0] +
                           (pos[1] - ref_pos[1]) * cam_fwd_w[1] +
                           (pos[2] - ref_pos[2]) * cam_fwd_w[2];
        return true;
    };

    // Pass 1: Collect active vanilla shadowed point lights (never resurrecting distant lights
    // already culled by PS4 with score > 15), count shadowed spotlights for exact 48-face
    // pool headroom, and collect Bucket A promotion candidates.
    for (u32 i = 0; i < count; ++i) {
        const u64 p_addr = light_ptrs[i];
        if (p_addr < 0x10000ull) {
            continue;
        }
        auto* packed = reinterpret_cast<u8*>(p_addr);
        const u64 vtbl = *reinterpret_cast<const u64*>(packed);
        if (vtbl < 0x10000ull) {
            continue;
        }
        const u64 alloc_fn = *reinterpret_cast<const u64*>(vtbl + 0x18ull);
        if (alloc_fn == kSpotLightAllocFn) {
            // Verified GXPackedSpotLight (0xea17c0): +0x178 = wants_shadow, +0x210 = lod_score (<=15).
            if (packed[0x178] != 0u) {
                float spot_score = 0.0f;
                std::memcpy(&spot_score, packed + 0x210, sizeof(spot_score));
                if (std::isfinite(spot_score) && spot_score <= 15.0f) {
                    ++spot_shadow_faces;
                }
            }
            continue;
        }
        if (alloc_fn != kPointLightAllocFn) {
            continue;
        }

        const u32 bucket = *reinterpret_cast<const u32*>(packed + 0x14);
        if (bucket != 0x65u && bucket != 0x6au) {
            continue;
        }

        float orig_world[4]{};
        float radius = 0.0f;
        float diff_rgb[3]{};
        float spec_luma = 0.0f;
        std::memcpy(orig_world, packed + 0x80, sizeof(orig_world));
        std::memcpy(&radius, packed + 0x7c, sizeof(radius));
        std::memcpy(diff_rgb, packed + 0x30, sizeof(diff_rgb));
        std::memcpy(&spec_luma, packed + 0x4c, sizeof(spec_luma));
        if (!std::isfinite(orig_world[0]) || !std::isfinite(orig_world[1]) ||
            !std::isfinite(orig_world[2]) || !std::isfinite(radius) || radius <= 0.01f) {
            continue;
        }

        const float dx = orig_world[0] - ref_pos[0];
        const float dy = orig_world[1] - ref_pos[1];
        const float dz = orig_world[2] - ref_pos[2];
        const float horiz_d = std::sqrt(dx * dx + dz * dz);
        const float d_player = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float d_eff = BbDynShadow::ComputeDynShadowEffectiveDist(d_player, radius);
        const float diff_luma =
            0.2126f * std::max(0.0f, diff_rgb[0]) + 0.7152f * std::max(0.0f, diff_rgb[1]) +
            0.0722f * std::max(0.0f, diff_rgb[2]);
        // Warm deep-orange firelights in low-exposure interiors (e.g. Hunter's Dream Workshop)
        // have low linear G/B so Rec.709 luma under-weights them ~3x vs cool white lights; blend
        // max channel so dim orange lanterns/fireplaces aren't starved below promotion gates.
        const float max_rgb = std::max({0.0f, diff_rgb[0], diff_rgb[1], diff_rgb[2]});
        const float light_energy = std::max(diff_luma, max_rgb * 0.60f);
        const bool is_warm = (diff_rgb[0] > diff_rgb[2] * 1.18f) && (diff_rgb[0] >= diff_rgb[1] * 0.85f);

        bool is_muted = mute_all;
        if (!is_muted && muted_key_count > 0u) {
            const u64 lkey = ComputePointLightInspectKey(orig_world, radius);
            for (size_t mi = 0u; mi < muted_key_count; ++mi) {
                if (muted_keys[mi] == lkey) {
                    is_muted = true;
                    break;
                }
            }
        }
        if (is_muted) {
            const float z3[3]{0.0f, 0.0f, 0.0f};
            std::memcpy(packed + 0x30, z3, sizeof(z3));
            std::memcpy(packed + 0x40, z3, sizeof(z3));
            packed[0xa0] = 0u;
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, diff_luma, is_warm,
                         2u, true, "MUTED");
            continue;
        }

        if (mode < 1) {
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, diff_luma, is_warm,
                         packed[0xa0] ? 0u : 2u, false, packed[0xa0] ? "NATIVE" : "unshadowed");
            continue;
        }

        if (packed[0xa0] != 0u) {
            // Native vanilla shadowed point light (e.g. Hunter's Dream Fireplace, major bonfires).
            // Never resurrect distant lights already culled by PS4 (score > 15.0f), which
            // otherwise overflow the 48-face pool and starve the player's Torch!
            float orig_score = 0.0f;
            std::memcpy(&orig_score, packed + 0x98, sizeof(orig_score));
            if (!std::isfinite(orig_score) || orig_score > 15.0f) {
                push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, diff_luma, is_warm,
                             2u, false, "native:culled");
                continue;
            }
            if (light_sphere_outside_camera(orig_world, radius, d_player)) {
                packed[0xa0] = 0u;
                push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, diff_luma, is_warm,
                             2u, false, "native:frustum");
                continue;
            }
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, diff_luma, is_warm,
                         0u, false, "NATIVE");
            if (num_native < native_lights.size()) {
                auto& nc = native_lights[num_native++];
                nc.packed = packed;
                nc.bucket = bucket;
                nc.vis_faces = compute_vis_faces(orig_world, radius);
                std::memcpy(nc.orig_world, orig_world, sizeof(orig_world));
                nc.radius = radius;
                nc.d_player = d_player;
                nc.d_eff = d_eff;
                nc.horiz_d = horiz_d;
                nc.dy = dy;
                std::memcpy(nc.diff_rgb, diff_rgb, sizeof(diff_rgb));
                nc.spec_luma = spec_luma;
                float nc_max_pd = -1.0f;
                float nc_cos_v = 1.0f;
                float nc_player_fwd_d = 1.0f;
                if (eval_frustum_pos(orig_world, nc_max_pd, nc_cos_v, nc_player_fwd_d)) {
                    nc.behind_cam = BbDynShadow::IsDynShadowBehindCameraNative(
                        nc_max_pd, nc_cos_v, d_player, nc_player_fwd_d);
                    nc.in_frustum = (nc_max_pd <= 0.5f);
                } else {
                    nc.behind_cam = false;
                    nc.in_frustum = true;
                }
            } else {
                // Prevent overflow lights beyond tracking capacity from silently consuming pool faces.
                packed[0xa0] = 0u;
            }
            continue;
        }

        if (!allow_promote) {
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, diff_luma, is_warm,
                         2u, false, "unshadowed");
            continue;
        }

        // Unshadowed point light: apply outer filter first, then slot-backed hysteretic filter so
        // breathing/flickering bonfires never flip-flop every ~1.5 s at mid/far distances.
        const char* skip_reason = nullptr;
        if (radius < 1.5f || radius > 36.0f) {
            skip_reason = "radius";
        } else if (!is_warm) {
            // Verified across Bloodborne BTL files (m24_01, m24_00, m21_00, m26_00): 100% of
            // unshadowed cool Bucket A lights (_造船所, _ルートライト, _下水道, _ドア前, _避難所会話用)
            // are invisible mid-air ambient/route fill lights with no physical lamp mesh. Never
            // promote them to cast shadows (vanilla shadowed cool lights in Bucket C stay untouched).
            skip_reason = "cool_fill";
        } else if (d_eff > 36.0f) {
            skip_reason = "far";
        } else if (light_sphere_outside_camera(orig_world, radius, d_player)) {
            skip_reason = "offscreen";
        } else if (light_energy < 0.005f) {
            // Only hard-skip truly extinguished lights before slot hysteresis so a brief
            // LightBlinkCtrl / OrganicFireFlicker dip NEVER bypasses `was_promoted` and kills a shadow!
            skip_reason = "dim";
        }

        if (skip_reason != nullptr) {
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, light_energy, is_warm,
                         2u, false, skip_reason);
            if (do_dump && d_player < 20.0f) {
                std::printf("  [skip:%s] b=%#x r=%.2f d=%.2f hd=%.2f dy=%.2f rgb=(%.2f,%.2f,%.2f) sl=%.2f\n",
                            skip_reason, bucket, radius, d_player, horiz_d, dy, diff_rgb[0],
                            diff_rgb[1], diff_rgb[2], spec_luma);
            }
            continue;
        }

        bool is_new = false;
        const int sidx =
            MatchOrAllocDynShadowSlot(fid, now_us, orig_world, radius, d_player, min_tier, is_new);
        auto& slot = g_dyn_shadow_tracks[size_t(sidx)];
        const u64 prev_fid = slot.last_frame_id;
        slot.last_frame_id = fid;
        slot.last_seen_us = now_us;
        slot.raw_pos[0] = orig_world[0];
        slot.raw_pos[1] = orig_world[1];
        slot.raw_pos[2] = orig_world[2];
        slot.radius = radius;
        if (is_new || slot.smooth_luma <= 0.001f) {
            slot.smooth_luma = light_energy;
        } else {
            const float luma_a = 1.0f - std::exp(-std::clamp(dt, 0.001f, 0.10f) * 0.85f);
            slot.smooth_luma += (light_energy - slot.smooth_luma) * luma_a;
        }
        UpdateStationaryWorldFlag(slot, orig_world, horiz_d, player_step, now_us);

        // Hysteretic distance & brightness gates aligned with `ComputeDynShadowDistFade(d_eff)`:
        // entry at `d_eff <= 32.5 m` starts at `dist_fade = 0.0625` (no 0.00 -> 0.43 pop-in),
        // exit at `d_eff > 34.5 m` stays promoted past full fade-out (`33.0 m`).
        const bool was_promoted = !is_new && slot.promoted_last_frame;
        if (was_promoted) {
            if (d_eff > 34.5f) {
                skip_reason = "far_exit";
            } else if (slot.smooth_luma < 0.02f) {
                skip_reason = "dim_exit";
            }
        } else {
            if (d_eff > 32.5f) {
                skip_reason = "far";
            } else if (light_energy < 0.045f) {
                skip_reason = "dim";
            }
        }

        // Velocity-aware Player Fill-Light rejection:
        // Stationary world lights (e.g. Oedon Chapel's center moonlight) NEVER get rejected even
        // when the Hunter walks directly underneath them, while the invisible Player Fill-Light
        // locked to the Hunter's torso (<0.42 m, moving with the Hunter) is always excluded.
        if (skip_reason == nullptr && have_player_pos && !slot.is_stationary_world) {
            if (!is_warm && horiz_d < 0.42f && dy > 0.15f && dy < 2.20f) {
                skip_reason = "player_fill";
            } else if (horiz_d < 0.10f && dy > 0.25f && dy < 1.95f && light_energy < 0.35f) {
                skip_reason = "player_center";
            }
        }
        if (skip_reason != nullptr) {
            slot.promoted_last_frame = false;
            slot.was_lod0 = false;
            slot.is_hand_lantern = false;
            slot.was_hiz_occluded_last_frame = false;
            slot.hiz_occluded_frames = 0u;
            slot.promo_fade = 0.0f;
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, light_energy, is_warm,
                         2u, false, skip_reason);
            if (do_dump && d_player < 20.0f) {
                std::printf("  [skip:%s] b=%#x r=%.2f d=%.2f hd=%.2f dy=%.2f rgb=(%.2f,%.2f,%.2f) "
                            "sl=%.2f stat=%d\n",
                            skip_reason, bucket, radius, d_player, horiz_d, dy, diff_rgb[0],
                            diff_rgb[1], diff_rgb[2], spec_luma, int(slot.is_stationary_world));
            }
            continue;
        }

        if (num_candidates >= candidates.size()) {
            continue;
        }

        const bool is_player_held =
            have_player_pos && !slot.is_stationary_world && !slot.ever_far_from_player && is_warm &&
            horiz_d <= 1.65f && dy >= -0.25f && dy <= 2.50f && radius >= 1.5f && radius <= 22.0f;
        const bool is_hand_lantern = BbDynShadow::ClassifyPlayerHandLantern(
            is_player_held, !is_new && slot.is_hand_lantern, horiz_d, dy);
        slot.is_hand_lantern = is_hand_lantern;

        // If this light just re-entered the camera frustum (was not seen on the previous frame),
        // reset Hi-Z occlusion hysteresis so turning toward a doorway has 0-frame lag.
        if (is_new || (prev_fid + 1ull != fid)) {
            slot.hiz_occluded_frames = 0u;
            slot.was_hiz_occluded_last_frame = false;
        }

        // Enhanced (Balanced) [mode == 3]: keep player-held Torch/Hand Lantern and all stationary
        // world lights (lamps, candles, fireplaces, streetlamps, bonfires), while skipping moving /
        // non-stationary enemy/NPC torches (with smooth 0.25 s fade-out if previously promoted).
        const bool balanced_blocked =
            balanced_mode && !is_player_held && (!slot.is_stationary_world || slot.is_moving_carrier);
        if (balanced_blocked && slot.promo_fade <= 0.01f) {
            slot.promoted_last_frame = false;
            slot.was_lod0 = false;
            slot.was_hiz_occluded_last_frame = false;
            slot.hiz_occluded_frames = 0u;
            slot.promo_fade = 0.0f;
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, light_energy, is_warm,
                         2u, false, "balanced_npc");
            continue;
        }

        // Phase 2: GPU Hi-Z Point-Light Sphere Occlusion Culling (strictly for promoted lights
        // outside near-player fail-open zone).
        // CRITICAL: Decouple occlusion-application fail-open from GPU query submission so Frame 0
        // bootstrap (`!have_hiz_res`) and sharp camera turns (`cam_hiz_guard`) ALWAYS keep feeding
        // `hiz_query` to the GPU (preventing a bootstrap/stale deadlock), while occluded lights
        // also keep re-submitting every frame for 0-frame disocclusion when stepping around corners.
        const bool bypass_hiz =
            !hiz_cull_enabled ||
            BbDynShadow::ShouldBypassDynShadowHizCull(is_player_held, d_player, radius);
        if (bypass_hiz || hiz_fail_open || balanced_blocked) {
            slot.hiz_occluded_frames = 0u;
        }
        if (BbDynShadow::ShouldSubmitDynShadowHizQuery(hiz_cull_enabled, bypass_hiz,
                                                       balanced_blocked)) {
            if (hiz_query.count < BbGuestHooks::kDynShadowHizMaxLights) {
                const u32 qi = hiz_query.count++;
                hiz_query.spheres[qi * 4u + 0u] = orig_world[0];
                hiz_query.spheres[qi * 4u + 1u] = orig_world[1];
                hiz_query.spheres[qi * 4u + 2u] = orig_world[2];
                hiz_query.spheres[qi * 4u + 3u] = BbDynShadow::ComputeDynShadowHizTestRadius(radius);
                hiz_query.slot_ids[qi] = static_cast<u16>(sidx);
            } else {
                slot.hiz_occluded_frames = 0u; // Batch cap overflow -> fail-open
            }
        }
        const bool hiz_blocked =
            !bypass_hiz && !hiz_fail_open && !balanced_blocked &&
            (slot.hiz_occluded_frames >= BbDynShadow::kDynShadowHizHideFrames);
        const bool exiting_hiz_occl = !hiz_blocked && slot.was_hiz_occluded_last_frame;
        if (hiz_blocked) {
            ++hiz_occl_count;
            if (!slot.promoted_last_frame || slot.promo_fade <= 0.01f) {
                slot.promoted_last_frame = false;
                slot.was_lod0 = false;
                slot.was_hiz_occluded_last_frame = true;
                slot.promo_fade = 0.0f;
                push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, light_energy,
                             is_warm, 2u, false, "hiz_occl");
                if (do_dump && d_player < 25.0f) {
                    std::printf("  [skip:hiz_occl] b=%#x r=%.2f d=%.2f hd=%.2f dy=%.2f luma=%.2f "
                                "stat=%d\n",
                                bucket, radius, d_player, horiz_d, dy, light_energy,
                                int(slot.is_stationary_world));
                }
                continue;
            }
        }
        slot.was_hiz_occluded_last_frame = hiz_blocked;
        const bool soft_blocked = balanced_blocked || hiz_blocked;

        float cand_max_pd = -1.0f;
        float cand_cos_v = 1.0f;
        float cand_player_fwd_d = 1.0f;
        const bool cand_has_frustum =
            eval_frustum_pos(orig_world, cand_max_pd, cand_cos_v, cand_player_fwd_d);
        const bool cand_in_frustum = !cand_has_frustum || (cand_max_pd <= 0.5f);

        const float score_luma = is_player_held ? light_energy : slot.smooth_luma;
        const float score_rad =
            (slot.smooth_radius > 0.01f) ? slot.smooth_radius : radius;
        float score = 0.0f;
        if (soft_blocked) {
            // Sort strictly below active lights so fading-out NPC/Hi-Z-occluded lights never displace visible lights.
            score = -100.0f + slot.promo_fade;
        } else if (is_player_held) {
            score = 10000.0f + score_luma * 100.0f;
        } else {
            // Perceptually compressed luma (`luma^0.35`) + sublinear radius (`sqrt(r)`) +
            // continuous camera-frustum & behind-camera/behind-Hunter visibility priority:
            // Visible room lights get a smooth 5.0x boost, while distant lights behind the camera
            // OR behind the Hunter (`player_fwd_d < -0.5 m`, `d > 3.0 m`) smoothly roll off down
            // to 0.08x so porch/yard HDR lights never starve visible interior lamps (close lights
            // <= 3.0 m behind the Hunter stay unpenalized to cast the Hunter's own forward shadow).
            const float eff_rad = std::sqrt(std::clamp(score_rad, 1.5f, 16.0f));
            score = BbDynShadow::ComputeDynShadowPromoBaseScore(score_luma, eff_rad, d_player,
                                                                is_warm);
            if (cand_has_frustum) {
                score *= BbDynShadow::ComputeDynShadowFrustumWeight(
                    cand_max_pd, score_rad, cand_cos_v, d_player, cand_player_fwd_d);
            }
        }
        // Strong 1.45x stickiness on EMA-smoothed luma/radius prevents ~1.5 s bonfire pulse oscillation.
        if (was_promoted && !soft_blocked) {
            score *= 1.45f;
        }

        auto& c = candidates[num_candidates++];
        c.packed = packed;
        c.slot_idx = sidx;
        c.vis_faces = compute_vis_faces(orig_world, radius);
        c.prev_frame_id = prev_fid;
        c.is_new = is_new;
        c.was_promoted = was_promoted;
        c.is_player_held = is_player_held;
        c.is_hand_lantern = is_hand_lantern;
        c.is_warm = is_warm;
        c.balanced_blocked = balanced_blocked;
        c.hiz_blocked = hiz_blocked;
        c.exiting_hiz_occl = exiting_hiz_occl;
        c.in_frustum = cand_in_frustum;
        if (is_player_held) {
            has_player_held = true;
        }
        std::memcpy(c.orig_world, orig_world, sizeof(orig_world));
        c.radius = radius;
        c.d_player = d_player;
        c.d_eff = d_eff;
        c.horiz_d = horiz_d;
        c.dy = dy;
        c.diff_luma = light_energy;
        c.spec_luma = spec_luma;
        c.score = score;
    }

    if (hiz_cull_enabled && hiz_query.count > 0u) {
        hiz_query.query_gen = fid;
        BbGuestHooks::PublishDynShadowHizQuery(hiz_query);
    }

    // Pass 1.5: Sort active vanilla shadowed lights — visible/near (`!behind_cam`) first, distant
    // behind-camera yard lights (`behind_cam`) last, ordered by `d_eff` within each group — so
    // distant native yard lamps behind walls never starve visible room lamps (e.g. Hunter's Dream
    // Workshop doorway), while still keeping their shadows whenever pool headroom permits.
    // Honest visible-face accounting (`used_faces` starts at `spot_shadow_faces`, spending each
    // accepted light's actual 5-vertex pyramid `vis_faces` in `1..6` while respecting both
    // `sub_2245320`'s `used_faces + 6 <= face_cap` entry guard and hardware `pool_cap_cubes`).
    const int pool_avail_cubes =
        ext_faces_active ? std::clamp(pool_cap_cubes, 1, 24)
                         : std::clamp((48 - spot_shadow_faces) / 6, 1, 8);
    int used_faces = spot_shadow_faces;
    int visible_promo_want = 0;
    for (size_t ci = 0; ci < num_candidates; ++ci) {
        const auto& c = candidates[ci];
        if (!c.balanced_blocked && !c.hiz_blocked && (c.is_player_held || c.in_frustum)) {
            ++visible_promo_want;
        }
    }
    if (num_native > 1u) {
        std::sort(native_lights.begin(), native_lights.begin() + ptrdiff_t(num_native),
                  [](const NativeCandidate& a, const NativeCandidate& b) noexcept {
                      if (a.behind_cam != b.behind_cam) {
                          return !a.behind_cam;
                      }
                      return a.d_eff < b.d_eff;
                  });
    }
    const int reserved_for_player =
        (allow_promote && has_player_held && max_promoted_cfg > 0 && pool_avail_cubes >= 1) ? 1 : 0;
    const int max_native_cubes = std::max(0, pool_avail_cubes - reserved_for_player);
    // Keep all visible/near native lights (`d_eff <= 22 m`), while capping far-away background
    // native lights (`d_eff > 22 m`) to `max_total_cfg - reserved_for_player` and capping distant
    // behind-camera native lights so visible room promotions never get displaced by yard lamps.
    const int far_native_cap = std::max(0, std::min(max_total_cfg, pool_avail_cubes) - reserved_for_player);
    const int reserve_vis_promo =
        allow_promote ? std::min(max_promoted_cfg, std::max(reserved_for_player, visible_promo_want))
                      : 0;
    const int behind_native_cap =
        std::max(0, std::min(far_native_cap, pool_avail_cubes - reserve_vis_promo));
    // Reserve 1 top-tier 512px slot for a player-held Torch / Hand Lantern whenever expanded pool is active.
    const int native_lod0_cap = std::max(0, max_lod0 - reserved_for_player);
    int native_shadow_count = 0;
    int native_near_count = 0;
    for (size_t ni = 0; ni < num_native; ++ni) {
        const auto& nc = native_lights[ni];
        if (mode >= 2) {
            const int cap_here = nc.behind_cam
                                     ? behind_native_cap
                                     : ((nc.d_eff <= 22.0f) ? max_native_cubes : far_native_cap);
            if (native_shadow_count >= cap_here || (used_faces + 6 > face_cap)) {
                // Excess distant / behind-camera vanilla light would starve visible lights: suppress cleanly.
                nc.packed[0xa0] = 0u;
                continue;
            }
        }
        ++native_shadow_count;
        used_faces += nc.vis_faces;
        if (!nc.behind_cam && nc.d_eff < 26.0f) {
            ++native_near_count;
        }
        bool is_new = false;
        const int sidx = MatchOrAllocDynShadowSlot(fid, now_us, nc.orig_world, nc.radius,
                                                   nc.d_player, min_tier, is_new);
        auto& s = g_dyn_shadow_tracks[size_t(sidx)];
        s.last_frame_id = fid;
        s.last_seen_us = now_us;
        s.promoted_last_frame = false;
        s.is_hand_lantern = false;
        s.was_hiz_occluded_last_frame = false;
        s.hiz_occluded_frames = 0u;
        s.raw_pos[0] = nc.orig_world[0];
        s.raw_pos[1] = nc.orig_world[1];
        s.raw_pos[2] = nc.orig_world[2];
        s.radius = nc.radius;
        UpdateStationaryWorldFlag(s, nc.orig_world, nc.horiz_d, player_step, now_us);
        if (!is_new) {
            const bool ts_hold =
                (mode >= 2 && ts_stride > 1u && s.is_moving_carrier && nc.d_player > 4.5f &&
                 ((fid + static_cast<u64>(sidx)) % ts_stride) != 0ull);
            if (ts_hold) {
                // Hold smooth_pos/smooth_radius/tier bit-identical on intermediate frames so
                // camHash matches FullFaceCache (staggered ~60 Hz enemy-torch time-slicing).
                s.ts_accum_dt += dt;
            } else {
                const float step_dt = std::clamp(s.ts_accum_dt + dt, 0.002f, 0.05f);
                s.ts_accum_dt = 0.0f;
                UpdateRadiusStabilizer(s, nc.radius);
                if (mode >= 2) {
                    s.tier = UpdateHysteresisTier(s.tier, nc.d_eff, min_tier);
                }
                UpdateFlameDamping(s, nc.orig_world, step_dt, false);
            }
        } else {
            UpdateRadiusStabilizer(s, nc.radius);
        }
        if (mode == 1) {
            // Default mode: preserve 100% vanilla PS4 LOD score (`packed+0x98`) & 256/128/64px
            // tiers while stabilizing stationary world flame origin & radius so Step C caches
            // static walls/props cleanly at 0 static draws (0.00 visual difference vs PS4!).
            if (s.is_stationary_world) {
                std::memcpy(nc.packed + 0x7c, &s.smooth_radius, sizeof(s.smooth_radius));
                float cols[4][4]{};
                if (ReadViewMatVerified(render_ctx_addr, nc.orig_world, nc.packed, cols)) {
                    any_viewmat_ok = true;
                    ApplyShadowOrigin(nc.packed, nc.orig_world, s.smooth_pos, cols);
                }
            }
            continue;
        }
        int tier = (nc.d_eff > 36.0f) ? 3 : s.tier;
        if (tier == 0) {
            if (lod0_used < native_lod0_cap) {
                ++lod0_used;
            } else {
                tier = 1;
            }
        }
        s.was_lod0 = (tier == 0);
        const float new_score = kTierScores[std::clamp(tier, 0, 3)];
        std::memcpy(nc.packed + 0x98, &new_score, sizeof(new_score));
        std::memcpy(nc.packed + 0x7c, &s.smooth_radius, sizeof(s.smooth_radius));

        float cols[4][4]{};
        if (ReadViewMatVerified(render_ctx_addr, nc.orig_world, nc.packed, cols)) {
            any_viewmat_ok = true;
            ApplyShadowOrigin(nc.packed, nc.orig_world, s.smooth_pos, cols);
        }
        if (g_dyn_shadow_near_count < kDynShadowNearCap) {
            const bool nc_is_warm = (nc.diff_rgb[0] > nc.diff_rgb[2] * 1.18f) &&
                                    (nc.diff_rgb[0] >= nc.diff_rgb[1] * 0.85f);
            const float nc_near_m =
                (nc_is_warm && s.is_moving_carrier)
                    ? DynShadowEnemyTorchNearM()
                    : ((nc_is_warm && s.is_stationary_world)
                           ? DynShadowStationaryFireNearM(nc.radius)
                           : DynShadowWorldNearM());
            g_dyn_shadow_near_table[g_dyn_shadow_near_count++] = {nc.packed, nc_near_m};
        }
        if (do_dump && nc.d_player < 28.0f) {
            std::printf("  [NATIVE] b=%#x r=%.2f d=%.2f hd=%.2f dy=%.2f rgb=(%.2f,%.2f,%.2f) "
                        "sl=%.2f tier=%d stat=%d vf=%d\n",
                        nc.bucket, nc.radius, nc.d_player, nc.horiz_d, nc.dy, nc.diff_rgb[0],
                        nc.diff_rgb[1], nc.diff_rgb[2], nc.spec_luma, tier,
                        int(s.is_stationary_world), nc.vis_faces);
        }
    }
    if (mode == 1) {
        return;
    }

    // Pass 2: Dynamic 48-face pool budget accounting for exact spotlight count, guaranteed
    // player-held Torch/Lantern floor (>= 1), and 1 transient fade-out slot drawn from spare
    // 48-face pool headroom (using all 8 slots on Ultra when total lights fit without overflow!).
    int eligible_candidates = 0;
    for (size_t ci = 0; ci < num_candidates; ++ci) {
        if (!candidates[ci].balanced_blocked && !candidates[ci].hiz_blocked) {
            ++eligible_candidates;
        }
    }
    const bool no_overflow_ultra =
        (!ext_faces_active && sq >= 3 && env_max_promo < 0 && pool_avail_cubes >= 8 &&
         (native_shadow_count + eligible_candidates) <= pool_avail_cubes);
    const int max_total =
        no_overflow_ultra ? pool_avail_cubes : std::min(max_total_cfg, pool_avail_cubes);
    const int pool_promo_headroom = std::max(0, pool_avail_cubes - native_shadow_count);
    const int desired_promo = std::max(reserved_for_player, max_total - native_near_count);
    const int hi_promo = std::min(max_promoted_cfg, pool_promo_headroom);
    const int lo_promo = std::min(reserved_for_player, hi_promo);
    const int total_promo_cap = std::clamp(desired_promo, lo_promo, hi_promo);
    const int active_budget = total_promo_cap;
    const int expected_active = std::min(active_budget, eligible_candidates);
    const int spare_pool_slots = std::max(0, pool_promo_headroom - expected_active);
    int fadeout_budget = std::min(spare_pool_slots, ext_faces_active ? 6 : (balanced_mode ? 4 : 1));

    if (num_candidates > 1u) {
        std::sort(candidates.begin(), candidates.begin() + ptrdiff_t(num_candidates),
                  [](const PromoCandidate& a, const PromoCandidate& b) noexcept {
                      return a.score > b.score;
                  });
    }

    // Sticky `lod0` (512px) selection across active promoted candidates: lights already holding a
    // `512px` slot receive a +25% hold bonus so `< 20%` flame-flicker score deltas never flip-flop
    // 5 close candles between `512px <-> 256px` on every step, while player-held lights always win.
    std::array<bool, 64> grant_lod0{};
    const int rem_lod0 = std::max(0, max_lod0 - lod0_used);
    if (rem_lod0 > 0 && num_candidates > 0u) {
        std::array<std::pair<float, size_t>, 64> lod0_want{};
        size_t lod0_want_n = 0u;
        int sim_active = 0;
        int sim_faces = used_faces;
        for (size_t ci = 0; ci < num_candidates; ++ci) {
            const auto& c = candidates[ci];
            if (c.balanced_blocked || c.hiz_blocked || sim_active >= active_budget ||
                (sim_faces + 6 > face_cap)) {
                continue;
            }
            ++sim_active;
            sim_faces += c.vis_faces;
            const auto& s = g_dyn_shadow_tracks[size_t(c.slot_idx)];
            const int want_tier = c.is_new ? s.tier : UpdateHysteresisTier(s.tier, c.d_eff, min_tier);
            if (want_tier == 0) {
                const float sticky_key =
                    c.is_player_held ? 1.0e9f : (c.score * (s.was_lod0 ? 1.25f : 1.0f));
                lod0_want[lod0_want_n++] = {sticky_key, ci};
            }
        }
        if (lod0_want_n > 1u) {
            std::sort(lod0_want.begin(), lod0_want.begin() + ptrdiff_t(lod0_want_n),
                      [](const auto& a, const auto& b) noexcept { return a.first > b.first; });
        }
        const size_t grant_n = std::min(lod0_want_n, static_cast<size_t>(rem_lod0));
        for (size_t k = 0; k < grant_n; ++k) {
            grant_lod0[lod0_want[k].second] = true;
        }
    }

    int promoted_this_frame = 0;
    int fadeout_this_frame = 0;
    u64 local_player_disp_ent = 0ull;
    bool queried_player_disp_ent = false;
    std::array<NearbyNpcLanternCandidate, 64> nearby_npcs{};
    size_t nearby_npc_count = 0u;
    bool queried_nearby_npcs = false;
    const bool lantern_skip_enabled = DynShadowLanternSkipPlayerEnabled();
    for (size_t ci = 0; ci < num_candidates; ++ci) {
        const auto& c = candidates[ci];
        auto& s = g_dyn_shadow_tracks[size_t(c.slot_idx)];

        const bool has_face_headroom = (used_faces + 6 <= face_cap);
        const bool in_active = !c.balanced_blocked && !c.hiz_blocked &&
                               (promoted_this_frame < active_budget) && has_face_headroom;
        if (in_active) {
            // Smart promo_fade ramp-in:
            // - On-screen light re-entering after budget/balanced eviction ramps in smoothly over
            //   0.22 s (continuing smoothly across frames until `promo_fade >= 0.999f`, 0 pop-in).
            // - Player Torch/Lantern, Hi-Z disocclusion (stepping around corner / opening door),
            //   mode toggle, >0.5 s pause, >10 m teleport, far-distance entry (already faded by
            //   `dist_fade = 0.0625`), and offscreen -> visible camera turns activate immediately.
            const bool was_onscreen_unpromoted =
                !c.is_new && (c.prev_frame_id + 1ull == fid) && !c.was_promoted;
            const bool still_ramping_in =
                !c.is_new && c.was_promoted && (s.promo_fade < 0.999f);
            const bool force_instant =
                c.is_player_held || c.exiting_hiz_occl || (now_us < g_dyn_shadow_instant_until_us);
            const bool instant_activate =
                force_instant || (!was_onscreen_unpromoted && !still_ramping_in);
            s.promo_fade = BbDynShadow::StepDynShadowPromoFade(s.promo_fade, dt, /*in_active=*/true,
                                                               instant_activate);
            s.promoted_last_frame = true;
        } else {
            s.promoted_last_frame = false;
            s.promo_fade = BbDynShadow::StepDynShadowPromoFade(s.promo_fade, dt, /*in_active=*/false,
                                                               false);
            if (s.promo_fade <= 0.01f || fadeout_budget <= 0 || !has_face_headroom) {
                s.was_lod0 = false;
                if (inspect_on) {
                    float dbg_rgb[3]{};
                    std::memcpy(dbg_rgb, c.packed + 0x30, sizeof(dbg_rgb));
                    push_inspect(c.orig_world, c.d_player, c.horiz_d, c.dy, c.radius, dbg_rgb,
                                 c.diff_luma, c.is_warm, 2u, false, "budget");
                }
                if (do_dump && c.d_player < 25.0f) {
                    std::printf("  [BUDGET-EVICT] r=%.2f d=%.2f luma=%.2f score=%.3f vf=%d pos=(%.2f,%.2f,%.2f)\n",
                                c.radius, c.d_player, c.diff_luma, c.score, c.vis_faces,
                                c.orig_world[0], c.orig_world[1], c.orig_world[2]);
                }
                continue;
            }
            --fadeout_budget;
        }

        const float dist_fade = BbDynShadow::ComputeDynShadowDistFade(c.d_eff, c.is_player_held);
        const float luma_fade =
            c.is_player_held ? std::clamp((c.diff_luma - 0.04f) / 0.16f, 0.0f, 1.0f) : 1.0f;
        // Universal anti-inside-body proximity guard: if the Hunter walks directly through an
        // invisible warm mid-air fill light (e.g. NPC conversation / Doll / stairwell fill), smoothly
        // fade its shadow to 0 inside the Hunter's torso radius so it never casts grotesque arm shadows.
        float body_fade = 1.0f;
        if (!c.is_player_held && have_player_pos && c.dy >= -0.15f && c.dy <= 2.25f) {
            body_fade = std::clamp((c.horiz_d - 0.55f) / 0.50f, 0.0f, 1.0f);
        }
        const float target_strength = c.is_player_held ? 0.90f : 0.86f;
        const float final_strength =
            target_strength * s.promo_fade * dist_fade * luma_fade * body_fade;
        if (final_strength <= 0.01f) {
            s.was_lod0 = false;
            float dbg_rgb[3]{};
            std::memcpy(dbg_rgb, c.packed + 0x30, sizeof(dbg_rgb));
            push_inspect(c.orig_world, c.d_player, c.horiz_d, c.dy, c.radius, dbg_rgb, c.diff_luma,
                         c.is_warm, 2u, false, (body_fade <= 0.01f) ? "skip:body_fill" : "fade0");
            continue;
        }
        if (inspect_on) {
            float dbg_rgb[3]{};
            std::memcpy(dbg_rgb, c.packed + 0x30, sizeof(dbg_rgb));
            push_inspect(c.orig_world, c.d_player, c.horiz_d, c.dy, c.radius, dbg_rgb, c.diff_luma,
                         c.is_warm, 1u, false,
                         c.is_hand_lantern ? "PROMO:LANTERN"
                                           : (c.is_player_held ? "PROMO:TORCH" : "PROMO:WORLD"));
        }

        // FPS-independent player foot speed (m/s): never trigger idle settle while decelerating at
        // 170-360 FPS, and wait for the Torch arm to finish settling into idle before locking.
        const float player_speed =
            have_player_pos ? (player_step / std::clamp(dt, 0.002f, 0.05f)) : 0.0f;
        const bool feet_still = c.is_player_held && have_player_pos && (player_speed < 0.06f);
        const float target_world[3] = {c.orig_world[0], c.orig_world[1], c.orig_world[2]};
        if (c.is_new) {
            s.smooth_pos[0] = target_world[0];
            s.smooth_pos[1] = target_world[1];
            s.smooth_pos[2] = target_world[2];
            s.idle_settle_anchor[0] = target_world[0];
            s.idle_settle_anchor[1] = target_world[1];
            s.idle_settle_anchor[2] = target_world[2];
            s.idle_settled_sec = 0.0f;
            s.idle_locked = false;
            s.smooth_radius = c.radius;
            s.ts_accum_dt = 0.0f;
        } else {
            const bool ts_hold =
                (ts_stride > 1u && !c.is_player_held && s.is_moving_carrier && c.d_player > 4.5f &&
                 ((fid + static_cast<u64>(c.slot_idx)) % ts_stride) != 0ull);
            if (ts_hold) {
                // Staggered ~60 Hz time-slicing for distant (> 4.5 m) moving enemy torches:
                // keep smooth_pos/smooth_radius/tier bit-identical on hold frames so camHash hits FullFaceCache.
                s.ts_accum_dt += dt;
            } else {
                const float step_dt = std::clamp(s.ts_accum_dt + dt, 0.002f, 0.05f);
                s.ts_accum_dt = 0.0f;
                s.tier = UpdateHysteresisTier(s.tier, c.d_eff, min_tier);
                UpdateFlameDamping(s, target_world, step_dt, c.is_player_held, feet_still);
                UpdateRadiusStabilizer(s, c.radius);
            }
        }
        bool is_npc_hand_lantern = false;
        if (c.is_hand_lantern) {
            if (lantern_skip_enabled) {
                if (!queried_player_disp_ent) {
                    local_player_disp_ent = ReadLocalPlayerDispEntityForHooks();
                    queried_player_disp_ent = true;
                }
                ts_pub.player_lantern_pos[0] = s.smooth_pos[0];
                ts_pub.player_lantern_pos[1] = s.smooth_pos[1];
                ts_pub.player_lantern_pos[2] = s.smooth_pos[2];
                ts_pub.player_disp_entity = local_player_disp_ent;
                ts_pub.flags |= BbDynShadow::kLocalShadowFlagHasPlayerLantern;
            }
        } else if (c.is_player_held) {
            ts_pub.player_torch_pos[0] = s.smooth_pos[0];
            ts_pub.player_torch_pos[1] = s.smooth_pos[1];
            ts_pub.player_torch_pos[2] = s.smooth_pos[2];
            ts_pub.flags |= BbDynShadow::kLocalShadowFlagHasPlayerTorch;
        } else if (lantern_skip_enabled && c.is_warm && have_player_pos &&
                   c.d_player <= BbDynShadow::kNpcLanternMaxPlayerDistM + 2.0f) {
            if (!queried_nearby_npcs) {
                nearby_npc_count = CollectNearbyHumanoidNpcsForHooks(
                    ref_pos, nearby_npcs.data(), nearby_npcs.size());
                queried_nearby_npcs = true;
            }
            size_t best_ni = nearby_npc_count;
            float best_d2 = 1e30f;
            for (size_t ni = 0u; ni < nearby_npc_count; ++ni) {
                float d2 = 0.0f;
                if (BbDynShadow::ClassifyNpcHandLantern(s.smooth_pos, nearby_npcs[ni].chr_pos, d2) &&
                    d2 < best_d2) {
                    best_d2 = d2;
                    best_ni = ni;
                }
            }
            if (best_ni < nearby_npc_count) {
                is_npc_hand_lantern = true;
                const auto& npc = nearby_npcs[best_ni];
                bool already_recorded = false;
                for (u32 k = 0u; k < ts_pub.npc_lantern_count; ++k) {
                    if (npc.disp_entity != 0ull &&
                        ts_pub.npc_lanterns[k].disp_entity == npc.disp_entity) {
                        already_recorded = true;
                        break;
                    }
                }
                if (!already_recorded &&
                    ts_pub.npc_lantern_count < BbGuestHooks::kMaxNpcLanternCarriers) {
                    auto& dst = ts_pub.npc_lanterns[ts_pub.npc_lantern_count++];
                    dst.lantern_pos[0] = s.smooth_pos[0];
                    dst.lantern_pos[1] = s.smooth_pos[1];
                    dst.lantern_pos[2] = s.smooth_pos[2];
                    dst.chr_pos[0] = npc.chr_pos[0];
                    dst.chr_pos[1] = npc.chr_pos[1];
                    dst.chr_pos[2] = npc.chr_pos[2];
                    dst.disp_entity = npc.disp_entity;
                }
            }
        }

        int tier = in_active ? s.tier : std::max(s.tier, 1);
        if (tier == 0) {
            if (grant_lod0[ci] && lod0_used < max_lod0) {
                ++lod0_used;
            } else {
                tier = 1;
            }
        }
        s.was_lod0 = (tier == 0);

        c.packed[0xa0] = 1u;
        std::memcpy(c.packed + 0x9c, &final_strength, sizeof(final_strength));
        const float new_score = kTierScores[std::clamp(tier, 0, 3)];
        std::memcpy(c.packed + 0x98, &new_score, sizeof(new_score));
        std::memcpy(c.packed + 0x7c, &s.smooth_radius, sizeof(s.smooth_radius));

        const float ox = s.smooth_pos[0] - c.orig_world[0];
        const float oy = s.smooth_pos[1] - c.orig_world[1];
        const float oz = s.smooth_pos[2] - c.orig_world[2];
        if ((ox * ox + oy * oy + oz * oz) > 1.0e-10f) {
            float cols[4][4]{};
            if (ReadViewMatVerified(render_ctx_addr, c.orig_world, c.packed, cols)) {
                any_viewmat_ok = true;
                ApplyShadowOrigin(c.packed, c.orig_world, s.smooth_pos, cols);
            }
        }
        if (g_dyn_shadow_near_count < kDynShadowNearCap) {
            const float near_m =
                (c.is_hand_lantern || is_npc_hand_lantern)
                    ? DynShadowLanternNearM()
                    : (c.is_player_held
                           ? DynShadowTorchNearM()
                           : ((c.is_warm && s.is_moving_carrier)
                                  ? DynShadowEnemyTorchNearM()
                                  : ((c.is_warm && s.is_stationary_world)
                                         ? DynShadowStationaryFireNearM(c.radius)
                                         : DynShadowWorldNearM())));
            g_dyn_shadow_near_table[g_dyn_shadow_near_count++] = {c.packed, near_m};
        }

        used_faces += c.vis_faces;
        if (in_active) {
            ++promoted_this_frame;
        } else {
            ++fadeout_this_frame;
        }
        if (do_dump) {
            std::printf("  [%s:%s] r=%.2f d=%.2f hd=%.2f dy=%.2f luma=%.2f sl=%.2f "
                        "tier=%d str=%.2f fade=%.2f stat=%d vf=%d\n",
                        in_active ? "PROMO" : "FADEOUT",
                        c.is_hand_lantern
                            ? "LANTERN"
                            : (is_npc_hand_lantern ? "NPC_LANTERN"
                                                   : (c.is_player_held ? "TORCH" : "WORLD")),
                        c.radius, c.d_player, c.horiz_d, c.dy, c.diff_luma, c.spec_luma, tier,
                        final_strength, s.promo_fade, int(s.is_stationary_world), c.vis_faces);
        }
    }

    if (do_dump) {
        const int ext_bank_faces = std::max(0, used_faces - 48);
        std::printf("  [SUMMARY] face_cap=%d used_faces=%d ext_bank_faces=%d "
                    "cubes=%d/%d (native=%d promo=%d fade=%d spots=%d) max_total=%d ext=%d "
                    "hiz_q=%u hiz_rb=%d hiz_occl=%d\n",
                    face_cap, used_faces, ext_bank_faces,
                    native_shadow_count + promoted_this_frame + fadeout_this_frame,
                    pool_avail_cubes, native_shadow_count, promoted_this_frame, fadeout_this_frame,
                    spot_shadow_faces, max_total, int(ext_faces_active), hiz_query.count,
                    int(hiz_fresh), hiz_occl_count);
    }

    if ((ts_pub.flags & (BbDynShadow::kLocalShadowFlagHasPlayerTorch |
                         BbDynShadow::kLocalShadowFlagHasPlayerLantern)) != 0u ||
        ts_pub.npc_lantern_count > 0u) {
        PublishLocalShadowTimeSliceInfo(ts_pub);
    }

    if (inspect_on) {
        std::sort(inspect_buf.begin(), inspect_buf.begin() + ptrdiff_t(inspect_n),
                  [](const BbGuestHooks::PointLightInspectEntry& a,
                     const BbGuestHooks::PointLightInspectEntry& b) noexcept {
                      return a.d_player < b.d_player;
                  });
        const size_t keep = std::min(inspect_n, kLightInspectCap);
        std::lock_guard<std::mutex> lk(g_light_inspect_mutex);
        for (size_t k = 0; k < keep; ++k) {
            g_light_inspect_snap[k] = inspect_buf[k];
        }
        g_light_inspect_count = keep;
    }

    if (!g_dyn_shadow_enhanced_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("[DynShadow] Enhanced mode active (pool=%s [%d cubes], face_cap=%d, top=%upx, "
                    "camera-invariant hysteresis LOD%s)\n",
                    expanded ? "512/256/128/64" : "256/128/64/32", pool_avail_cubes, face_cap,
                    expanded ? (min_tier == 0 ? 512u : 256u) : 256u,
                    any_viewmat_ok ? " + flame-jitter damping" : "");
    }
    if (promoted_this_frame > 0 &&
        !g_dyn_shadow_promo_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("[DynShadow] Smart promotion active (%d promoted + %d native shadowed, "
                    "budget=%d/%d, faces=%d/%d, spots=%d, Depth-PCSS)\n",
                    promoted_this_frame, native_shadow_count, active_budget, max_total, used_faces,
                    face_cap, spot_shadow_faces);
    }
}

void PS4_SYSV_ABI PointLightShadowPreAllocHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rbx < 0x10000ull) {
        return;
    }
    auto* packed = reinterpret_cast<u8*>(r->rbx);
    if (packed[0xa0] == 0u) {
        return;
    }
    const int mode = BbSettings::EffectiveDynamicShadowsMode();
    if (mode <= 0) {
        return;
    }
    const bool expanded = g_dyn_shadow_pool_expanded.load(std::memory_order_acquire);
    if (mode == 1) {
        // Default mode: preserve authentic 256/128/64 PS4 cubemap resolution live even on the 512px pool.
        if (expanded) {
            float score = 0.0f;
            std::memcpy(&score, packed + 0x98, sizeof(score));
            if (std::isfinite(score) && score <= 15.0f) {
                if (score < 0.1f) {
                    score = 0.25f; // Lod1 = 256px
                } else if (score < 0.4f) {
                    score = 1.0f; // Lod2 = 128px
                } else if (score < 2.0f) {
                    score = 5.0f; // Lod3 = 64px
                }
                std::memcpy(packed + 0x98, &score, sizeof(score));
            }
        }
        return;
    }

    // Enhanced mode: if PreShadowLoopHook already handled this main-scene batch, do not double-process!
    if (g_dyn_preloop_installed.load(std::memory_order_acquire)) {
        return;
    }

    // Fallback per-light path if 0x22a5c9a hook was unavailable:
    float orig_world[4]{};
    float radius = 0.0f;
    std::memcpy(orig_world, packed + 0x80, sizeof(orig_world));
    std::memcpy(&radius, packed + 0x7c, sizeof(radius));
    if (!std::isfinite(orig_world[0]) || !std::isfinite(orig_world[1]) ||
        !std::isfinite(orig_world[2]) || !std::isfinite(radius) || radius <= 0.01f) {
        return;
    }

    float ref_pos[3]{0.0f, 0.0f, 0.0f};
    bool have_ref = false;
    if (g_loc_has_pos.load(std::memory_order_relaxed)) {
        ref_pos[0] = g_loc_px.load(std::memory_order_relaxed);
        ref_pos[1] = g_loc_py.load(std::memory_order_relaxed);
        ref_pos[2] = g_loc_pz.load(std::memory_order_relaxed);
        have_ref = std::isfinite(ref_pos[0]) && std::isfinite(ref_pos[1]) && std::isfinite(ref_pos[2]);
    }
    if (!have_ref && r->rax >= 0x10000ull) {
        float cam_w[3]{};
        std::memcpy(cam_w, reinterpret_cast<const void*>(r->rax + 0x100ull), sizeof(cam_w));
        if (std::isfinite(cam_w[0]) && std::isfinite(cam_w[1]) && std::isfinite(cam_w[2])) {
            ref_pos[0] = cam_w[0];
            ref_pos[1] = cam_w[1];
            ref_pos[2] = cam_w[2];
            have_ref = true;
        }
    }
    if (!have_ref) {
        return;
    }

    const float dx_ref = orig_world[0] - ref_pos[0];
    const float dy_ref = orig_world[1] - ref_pos[1];
    const float dz_ref = orig_world[2] - ref_pos[2];
    const float d_player = std::sqrt(dx_ref * dx_ref + dy_ref * dy_ref + dz_ref * dz_ref);
    const int sq = BbSettings::Get().shadow_quality.load(std::memory_order_relaxed);
    const int min_tier = (expanded && sq <= 1) ? 1 : 0;

    float smooth_world[3]{orig_world[0], orig_world[1], orig_world[2]};
    float smooth_rad = radius;
    int chosen_tier = min_tier;
    {
        std::scoped_lock lk{g_dyn_shadow_mutex};
        const u64 now_us = SteadyNowUsDyn();
        if (g_dyn_shadow_last_call_us == 0ull || (now_us - g_dyn_shadow_last_call_us) > 2000ull) {
            if (g_dyn_shadow_frame_start_us != 0ull && now_us > g_dyn_shadow_frame_start_us) {
                g_dyn_shadow_dt = std::clamp(float(now_us - g_dyn_shadow_frame_start_us) * 1.0e-6f,
                                             0.001f, 0.10f);
            } else {
                g_dyn_shadow_dt = 1.0f / 60.0f;
            }
            g_dyn_shadow_frame_start_us = now_us;
            ++g_dyn_shadow_frame_id;
        }
        g_dyn_shadow_last_call_us = now_us;
        bool is_new = false;
        const int sidx = MatchOrAllocDynShadowSlot(g_dyn_shadow_frame_id, now_us, orig_world,
                                                   radius, d_player, min_tier, is_new);
        auto& s = g_dyn_shadow_tracks[size_t(sidx)];
        s.last_frame_id = g_dyn_shadow_frame_id;
        s.last_seen_us = now_us;
        s.raw_pos[0] = orig_world[0];
        s.raw_pos[1] = orig_world[1];
        s.raw_pos[2] = orig_world[2];
        s.radius = radius;
        UpdateRadiusStabilizer(s, radius);
        if (!is_new) {
            const float d_eff = BbDynShadow::ComputeDynShadowEffectiveDist(d_player, radius);
            s.tier = UpdateHysteresisTier(s.tier, d_eff, min_tier);
            UpdateFlameDamping(s, orig_world, g_dyn_shadow_dt, false);
        }
        chosen_tier = s.tier;
        smooth_world[0] = s.smooth_pos[0];
        smooth_world[1] = s.smooth_pos[1];
        smooth_world[2] = s.smooth_pos[2];
        smooth_rad = s.smooth_radius;
    }

    static constexpr float kTierScores[4] = {0.05f, 0.25f, 1.0f, 5.0f};
    const float new_score = kTierScores[std::clamp(chosen_tier, 0, 3)];
    std::memcpy(packed + 0x98, &new_score, sizeof(new_score));
    std::memcpy(packed + 0x7c, &smooth_rad, sizeof(smooth_rad));

    float cols[4][4]{};
    if (ReadViewMatVerified(r->rax, orig_world, packed, cols)) {
        ApplyShadowOrigin(packed, orig_world, smooth_world, cols);
    }
}

void PS4_SYSV_ABI PointLightShadowNearHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || BbSettings::EffectiveDynamicShadowsMode() < 2) {
        return;
    }
    const void* packed = reinterpret_cast<const void*>(r->rbx);
    float orig_near = 0.0f;
    float far_d = 0.0f;
    std::memcpy(&orig_near, r->ymm[0].data(), sizeof(orig_near));
    std::memcpy(&far_d, r->ymm[1].data(), sizeof(far_d));
    if (!std::isfinite(far_d) || far_d <= 0.5f) {
        return;
    }
    float target_near = DynShadowWorldNearM();
    {
        std::scoped_lock lk{g_dyn_shadow_mutex};
        for (size_t i = 0; i < g_dyn_shadow_near_count; ++i) {
            if (g_dyn_shadow_near_table[i].packed == packed) {
                target_near = g_dyn_shadow_near_table[i].near_m;
                break;
            }
        }
    }
    const float new_near = std::clamp(target_near, std::max(orig_near, 0.01f), far_d * 0.14f);
    std::memcpy(const_cast<Core::GuestRegisterSnapshot*>(r)->ymm[0].data(), &new_near,
                sizeof(new_near));
}

void PS4_SYSV_ABI LocalShadowDrawMaskHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || BbSettings::EffectiveDynamicShadowsMode() < 2) {
        return;
    }
    const u64 mask = DynShadowCasterMaskBits();
    if (mask != 0x4ull) {
        // Keep the full expanded caster bitmask (`0x7` default: solid Map/walls/carriages/pillars +
        // Chr + Obj) across ALL 4 cubemap tiers (`512/256/128/64px`). `LocalShadowStaticCache` and
        // resolution-aware `< 6`-texel sub-texel culling already handle all 4 tiers cleanly, so
        // crossing a `256px <-> 128px` or `128px <-> 64px` boundary NEVER pops off architecture or
        // carriage shadows! Original instruction right after this hook does `or ecx, 0x4`.
        const_cast<Core::GuestRegisterSnapshot*>(r)->rcx |= (mask & 0x3full);
        if (!g_dyn_shadow_casters_logged.exchange(true, std::memory_order_relaxed)) {
            std::printf("[DynShadow] Expanded local shadow casters active (512/256/128/64px "
                        "drawMask=%#llx solid Map/walls/tables/books/pillars+Chr+Obj, "
                        "SFX/VFX listeners filtered)\n",
                        static_cast<unsigned long long>(mask | 0x4ull));
        }
    }
}

std::atomic<bool> g_dyn_shadow_world_align_logged{false};

void PS4_SYSV_ABI LocalShadowWorldAlignHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    static const bool native_sh_on = []() noexcept {
        const char* e = std::getenv("BB_NATIVE_SHADERS");
        return !e || e[0] != '0';
    }();
    if (!r || !native_sh_on || BbSettings::EffectiveDynamicShadowsMode() < 1) {
        return;
    }
    // Lock all 6 point-light cubemap face axes to World +X/-X/+Y/-Y/+Z/-Z (instead of main-camera
    // View space) when Depth-PCSS is active so stationary world lanterns never rotate their shadow
    // cubemaps on mouse movement — eliminating texel swim and keeping VsmShadowMemo hot!
    alignas(16) static constexpr float kIdentityMat4[4][4] = {
        {1.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 1.0f, 0.0f},
        {0.0f, 0.0f, 0.0f, 1.0f},
    };
    const_cast<Core::GuestRegisterSnapshot*>(r)->rdx =
        reinterpret_cast<u64>(&kIdentityMat4[0][0]);
    if (!g_dyn_shadow_world_align_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("[DynShadow] World-space locked cubemaps active (zero camera-rotation swim, "
                    "VsmShadowMemo invariant on stationary lights)\n");
    }
}

void PS4_SYSV_ABI LocalShadowFaceCullHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rbp < 0x10b00ull || BbSettings::EffectiveDynamicShadowsMode() < 1 ||
        !DynShadowFaceCullEnabled()) {
        return;
    }
    float planes[6][4]{};
    float fwd_sign = 1.0f;
    {
        std::scoped_lock lk{g_dyn_shadow_mutex};
        if (!g_dyn_shadow_cam_planes_valid ||
            g_dyn_shadow_cam_thread != std::this_thread::get_id()) {
            return;
        }
        std::memcpy(planes, g_dyn_shadow_cam_planes, sizeof(planes));
        fwd_sign = g_dyn_shadow_cam_fwd_sign;
    }

    u8* face_queue = nullptr;
    std::memcpy(&face_queue, reinterpret_cast<const void*>(r->rbp - 0xa58ull), sizeof(face_queue));
    if (reinterpret_cast<uintptr_t>(face_queue) < 0x10000ull) {
        return;
    }
    u64 q_begin = 0;
    u64 q_end = 0;
    std::memcpy(&q_begin, face_queue + 0x08, sizeof(q_begin));
    std::memcpy(&q_end, face_queue + 0x10, sizeof(q_end));
    constexpr u64 kFaceEntryBytes = 0x680ull;
    if (q_begin < 0x10000ull || q_end < q_begin + kFaceEntryBytes) {
        return;
    }

    float fcam[4][4]{};
    float f_a = 0.0f;
    float f_b = 0.0f;
    std::memcpy(fcam, reinterpret_cast<const void*>(r->rbp - 0xa10ull), sizeof(fcam));
    std::memcpy(&f_a, reinterpret_cast<const void*>(r->rbp - 0x9bcull), sizeof(f_a));
    std::memcpy(&f_b, reinterpret_cast<const void*>(r->rbp - 0x9b8ull), sizeof(f_b));
    const float far_d = std::max(f_a, f_b);
    if (!std::isfinite(far_d) || far_d <= 0.1f || far_d > 500.0f) {
        return;
    }

    // 5 exact world-space pyramid vertices of this 90-degree cubemap face (15% reach margin).
    const float reach = far_d * 1.15f;
    const float ox = fcam[3][0];
    const float oy = fcam[3][1];
    const float oz = fcam[3][2];
    const float rx = fcam[0][0] * reach;
    const float ry = fcam[0][1] * reach;
    const float rz = fcam[0][2] * reach;
    const float ux = fcam[1][0] * reach;
    const float uy = fcam[1][1] * reach;
    const float uz = fcam[1][2] * reach;
    const float fx = fcam[2][0] * (reach * fwd_sign);
    const float fy = fcam[2][1] * (reach * fwd_sign);
    const float fz = fcam[2][2] * (reach * fwd_sign);
    const float cx = ox + fx;
    const float cy = oy + fy;
    const float cz = oz + fz;

    const float vx[5] = {ox, cx + rx + ux, cx - rx + ux, cx + rx - ux, cx - rx - ux};
    const float vy[5] = {oy, cy + ry + uy, cy - ry + uy, cy + ry - uy, cy - ry - uy};
    const float vz[5] = {oz, cz + rz + uz, cz - rz + uz, cz + rz - uz, cz - rz - uz};

    // Conservative 1.80 m frustum margin so 12-tap PCSS taps and reused cubemap pool slots
    // never sample an unrendered face on camera turns or seam boundaries.
    constexpr float kMarginM = 1.80f;
    bool outside = false;
    for (int j = 0; j < 6; ++j) {
        const float pa = planes[j][0];
        const float pb = planes[j][1];
        const float pc = planes[j][2];
        const float pd = planes[j][3];
        bool all_out = true;
        for (int k = 0; k < 5; ++k) {
            if (pa * vx[k] + pb * vy[k] + pc * vz[k] + pd <= kMarginM) {
                all_out = false;
                break;
            }
        }
        if (all_out) {
            outside = true;
            break;
        }
    }

    const u64 tested = g_dyn_shadow_faces_tested.fetch_add(1, std::memory_order_relaxed) + 1;
    if (outside) {
        const u64 new_end = q_end - kFaceEntryBytes;
        std::memcpy(face_queue + 0x10, &new_end, sizeof(new_end));
        g_dyn_shadow_faces_culled.fetch_add(1, std::memory_order_relaxed);
    }
    if (tested == 3000 && !g_dyn_shadow_face_cull_logged.exchange(true, std::memory_order_relaxed)) {
        const u64 culled = g_dyn_shadow_faces_culled.load(std::memory_order_relaxed);
        std::printf("[DynShadow] Main-camera cubemap face culling active (culled %llu/%llu "
                    "off-screen faces = %.1f%%, fwd_sign=%+.0f)\n",
                    static_cast<unsigned long long>(culled),
                    static_cast<unsigned long long>(tested),
                    100.0 * double(culled) / double(tested), double(fwd_sign));
    } else if (tested == 15000 &&
               !g_dyn_shadow_face_cull_game_logged.exchange(true, std::memory_order_relaxed)) {
        const u64 culled = g_dyn_shadow_faces_culled.load(std::memory_order_relaxed);
        std::printf("[DynShadow] Gameplay cubemap face culling stats: culled %llu/%llu "
                    "off-screen faces = %.1f%%\n",
                    static_cast<unsigned long long>(culled),
                    static_cast<unsigned long long>(tested),
                    100.0 * double(culled) / double(tested));
    }
}

/// Cross-platform C++20 face-index -> (viewIdx, passId) encoder invoked by the `0x22b5b38`
/// redirect inside `sub_22b5b10`. Returns `out_pass | (out_view << 32)` on success, or `0` to
/// abort cleanly to `0x22b6e09` (`return 0`).
u64 PS4_SYSV_ABI ResolveLocalShadowFaceViewPass(u32 face_idx, u32 in_view_idx) noexcept {
    const u32 max_faces = DynShadowExtFacesEnabled() ? BbDynShadow::kMaxLocalShadowFaces : 48u;
    if (face_idx >= max_faces) {
        return 0ull;
    }
    u32 out_view = 0u;
    u32 out_pass = 0u;
    if (!BbDynShadow::EncodeLocalShadowFaceViewPass(face_idx, in_view_idx, out_view, out_pass)) {
        return 0ull;
    }
    return static_cast<u64>(out_pass) | (static_cast<u64>(out_view) << 32u);
}

/// Redirects `sub_22b5b10 + 0x28` (`0x22b5b38..0x22b5b4a`, 19 bytes, 0 internal jump targets)
/// so local shadow `faceIdx` 0..143 maps onto viewIdx banks `0 / 8 / 9` (`passId 5..0x34`),
/// while preserving `edi = r13d` (exact `0x680` entry index), `rsi` (`__stack_chk_guard`),
/// and every live argument register (`rcx, rdx, r9`) identically on Linux and Windows.
bool InstallLocalShadowExtFaceHook() {
    if (!stub_page) {
        return false;
    }
    constexpr u64 kSiteOff = 0x22b5b38ull;
    constexpr u64 kContinueOff = 0x22b5b4bull;
    constexpr u64 kReturnZeroOff = 0x22b6e09ull;
    constexpr std::array<u8, 19> kExpected = {
        0x44, 0x89, 0xef,                   // mov edi, r13d
        0x41, 0x8d, 0x45, 0x05,             // lea eax, [r13 + 0x5]
        0x83, 0xf8, 0x34,                   // cmp eax, 0x34
        0x76, 0x07,                         // jbe 0x22b5b4b
        0x31, 0xc0,                         // xor eax, eax
        0xe9, 0xbe, 0x12, 0x00, 0x00,       // jmp 0x22b6e09
    };
    const u64 address = ImageBase + kSiteOff;
    if (std::memcmp(reinterpret_cast<const void*>(address), kExpected.data(), kExpected.size()) != 0) {
        return false;
    }
    Emitter e;
    // Save live caller-saved regs (rcx, rdx, rsi [stack canary ptr], r9, r10, r11) + r12 anchor.
    e.Bytes({0x51, 0x52, 0x56, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53, 0x41, 0x54});
    e.Bytes({0x49, 0x89, 0xe4});             // mov r12, rsp
    e.Bytes({0x48, 0x83, 0xe4, 0xf0});       // and rsp, -16
    e.Bytes({0x44, 0x89, 0xef});             // mov edi, r13d (faceIdx)
    e.Bytes({0x44, 0x89, 0xc6});             // mov esi, r8d  (inViewIdx)
    e.CallAbs(reinterpret_cast<const void*>(&ResolveLocalShadowFaceViewPass));
    e.Bytes({0x4c, 0x89, 0xe4});             // mov rsp, r12
    e.Bytes({0x41, 0x5c, 0x41, 0x5b, 0x41, 0x5a, 0x41, 0x59, 0x5e, 0x5a, 0x59});
    e.Bytes({0x44, 0x89, 0xef});             // mov edi, r13d (faceIdx -> rdi for imul 0x680)
    e.Bytes({0x85, 0xc0});                   // test eax, eax
    e.Bytes({0x74, 0x17});                   // jz reject (+23 bytes past ok path)
    e.Bytes({0x49, 0x89, 0xc0});             // mov r8, rax
    e.Bytes({0x49, 0xc1, 0xe8, 0x20});       // shr r8, 32    (r8d = outView)
    e.Bytes({0x89, 0xc0});                   // mov eax, eax  (zero-extend outPass)
    e.JmpAbs(ImageBase + kContinueOff);      // continue at 0x22b5b4b
    // reject:
    e.Bytes({0x31, 0xc0});                   // xor eax, eax
    e.JmpAbs(ImageBase + kReturnZeroOff);    // return 0 via stack-canary epilogue 0x22b6e09

    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
    const std::size_t span = (address + kExpected.size()) - reinterpret_cast<u64>(page);
    mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
    auto* p = reinterpret_cast<u8*>(address);
    p[0] = 0xcc;
    for (std::size_t i = 5; i < kExpected.size(); ++i) {
        p[i] = 0x90;
    }
    mprotect(page, span, Core::GuestCodeProtection());
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

struct GxCmdHeader24Guest {
    u32 packed_word;
    u32 pad04;
    u64 p_payload;
    u8 b_flag0;
    u8 b_flag1;
    u8 pad12[6];
};
static_assert(sizeof(GxCmdHeader24Guest) == 24u);

/// Hook at `sub_22b0c70 + 0xed` (`0x22b0d5d`, immediately after `sub_228c430` merges/sorts
/// `GxCmdHeader24` and before `sub_0ec6f80` replays chunks): rotates extended local-shadow
/// headers (`viewIdx in {8, 9}`, `passId in [5..0x34]`) right before `0x0D400000u` so they
/// sit adjacent to `viewIdx=0` local shadows and can never merge with `passId=0x35..0x3f`.
void PS4_SYSV_ABI ReplayCmdQueueRotateExtShadowsHook(u64 /*user*/,
                                                     const Core::GuestRegisterSnapshot* r) {
    if (!r || !DynShadowExtFacesEnabled()) {
        return;
    }
    const u64 p_queue = r->r13;
    if (!IsReadableGuestRange(p_queue, 0xc8u)) {
        return;
    }
    const u64 hdrs_addr = *reinterpret_cast<const u64*>(p_queue + 0xb8ull);
    const u32 count = *reinterpret_cast<const u32*>(p_queue + 0xc0ull);
    if (count < 2u || count > 262144u ||
        !IsReadableGuestRange(hdrs_addr,
                              static_cast<std::size_t>(count) * sizeof(GxCmdHeader24Guest))) {
        return;
    }
    auto* hdrs = reinterpret_cast<GxCmdHeader24Guest*>(hdrs_addr);
    const std::size_t moved = BbDynShadow::RotateExtendedLocalShadowSortEntries(
        hdrs, static_cast<std::size_t>(count),
        [](const GxCmdHeader24Guest& h) noexcept { return h.packed_word; });
    if (moved > 0u) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed)) {
            std::printf("[DynShadow] GxCmdHeader24 pre-replay rotation active "
                        "(moved %zu headers before pass 0x35)\n",
                        moved);
        }
    }
}

/// Hook at `sub_22d11d0 + 0xe` (`0x22d11de`, `mov r12d, [rdi+0x630]`): resets stack-allocated
/// `ReplayJob::chunkCount` (`this+0x630`) to `0` at entry of each `SplitChunks` call.
/// Verified against `sub_0ec6f80`, `sub_0ec7810`, and all `vtable 0x53611d0` methods: callers
/// immediately consume strictly `[newCount - added .. newCount)` and never read prior chunks
/// (`sub_0ec7c50` has 0 callers in `eboot.bin`), so resetting `chunkCount` completely eliminates
/// 64-chunk buffer exhaustion & `[rbp-0x30]` stack-canary corruption at 60..144 shadow faces.
void PS4_SYSV_ABI ReplayJobChunkResetHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rdi < 0x10000ull) {
        return;
    }
    auto* chunk_count = reinterpret_cast<u32*>(r->rdi + 0x630ull);
    const u32 prev = *chunk_count;
    if (prev != 0u) {
        *chunk_count = 0u;
        if (prev >= 32u) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true, std::memory_order_relaxed)) {
                std::printf("[DynShadow] ReplayJob 64-chunk stack guard active "
                            "(reset chunkCount=%u -> 0 before SplitChunks)\n",
                            prev);
            }
        }
    }
}

bool InstallDynamicShadowHooks() {
    // 0x221b14e: mov rdi, [rbx+0x18]; lea rsi, [rbp-0x58] (right before call sub_22440b0)
    constexpr std::array<u8, 8> pool_code{0x48, 0x8b, 0x7b, 0x18, 0x48, 0x8d, 0x75, 0xa8};
    // 0x22a5c9a: lea r14, [rbp-0x8b0] (right before main-scene shadow allocation loop 0x22a5cb0)
    constexpr std::array<u8, 7> preloop_code{0x4c, 0x8d, 0xb5, 0x50, 0xf7, 0xff, 0xff};
    // 0xea0a33: cmp byte ptr [rbx+0xa0], 0 (inside sub_0ea0a20)
    constexpr std::array<u8, 7> prealloc_code{0x80, 0xbb, 0xa0, 0x00, 0x00, 0x00, 0x00};
    // 0xea0aa4: vmovss dword ptr [rbp-0x20], xmm0; mov rsi, rbx (right after near = 0.001 * far)
    constexpr std::array<u8, 8> near_code{0xc5, 0xfa, 0x11, 0x45, 0xe0, 0x48, 0x89, 0xde};
    // 0x22f8ad1: or ecx, 0x4; xor r15d, r15d; xor edi, edi (local shadow passId 5..0x34 drawMask)
    constexpr std::array<u8, 8> mask_code{0x83, 0xc9, 0x04, 0x45, 0x31, 0xff, 0x31, 0xff};
    // 0x2245344: mov [rbp-0xa50], rdx (cubemap orientation matrix saved in sub_2245320)
    constexpr std::array<u8, 7> walign_code{0x48, 0x89, 0x95, 0xb0, 0xf5, 0xff, 0xff};
    // 0x2245bff: inc r13; add r12, 0x58 (immediately after sub_2248010 pushes 0x680-B cubemap face)
    constexpr std::array<u8, 7> face_cull_code{0x49, 0xff, 0xc5, 0x49, 0x83, 0xc4, 0x58};
    // 0x22b0d5d: mov edx, dword ptr [r13+0xc0] (right before ReplayJob ctor & sub_0ec6f80)
    constexpr std::array<u8, 7> replay_rot_code{0x41, 0x8b, 0x95, 0xc0, 0x00, 0x00, 0x00};
    // 0x22d11de: mov r12d, dword ptr [rdi+0x630] (ReplayJob::SplitChunks chunkCount load)
    constexpr std::array<u8, 7> chunk_reset_code{0x44, 0x8b, 0xa7, 0x30, 0x06, 0x00, 0x00};
    const bool ok_pool = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x221b14eull), pool_code, 0, LocalShadowPoolConfigHook);
    const bool ok_loop = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x22a5c9aull), preloop_code, 0, PreShadowLoopHook);
    const bool ok_pre = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0xea0a33ull), prealloc_code, 0,
        PointLightShadowPreAllocHook);
    const bool ok_near = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0xea0aa4ull), near_code, 0, PointLightShadowNearHook);
    const bool ok_mask = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x22f8ad1ull), mask_code, 0, LocalShadowDrawMaskHook);
    const bool ok_walign = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x2245344ull), walign_code, 0,
        LocalShadowWorldAlignHook);
    const bool ok_fcull = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x2245bffull), face_cull_code, 0,
        LocalShadowFaceCullHook);
    const bool ok_rot = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x22b0d5dull), replay_rot_code, 0,
        ReplayCmdQueueRotateExtShadowsHook);
    const bool ok_chunk = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x22d11deull), chunk_reset_code, 0,
        ReplayJobChunkResetHook);
    const bool ok_ext = InstallLocalShadowExtFaceHook() && ok_rot && ok_chunk;
    g_dyn_shadow_ext_hook_installed.store(ok_ext, std::memory_order_release);
    g_dyn_preloop_installed.store(ok_loop, std::memory_order_release);
    if (!ok_near || !ok_mask || !ok_walign || !ok_fcull || !ok_ext) {
        std::printf("[DynShadow] Note: hook status pool=%d loop=%d pre=%d near=%d mask=%d walign=%d "
                    "fcull=%d ext144=%d rot=%d chunk=%d\n",
                    int(ok_pool), int(ok_loop), int(ok_pre), int(ok_near), int(ok_mask),
                    int(ok_walign), int(ok_fcull), int(ok_ext), int(ok_rot), int(ok_chunk));
    }
    return ok_pool && ok_pre;
}

// =================================================================================================
// Stage 2 (v1.3.8): GPU Clustered Light Culling — CPU-1 Main-Scene Light Capture (0x22a5ccd / 0x22a6037)
//   - 0x22a5ccd (`mov byte ptr [rbp-0x4af], 1`): unconditional post-shadow merge point in
//     `sub_22a0a30` when `count > 0` (runs regardless of Dynamic Shadows Off/Default/Enhanced,
//     strictly AFTER FfxPointLightControlHook, OrganicFireFlickerHook, PreShadowLoopHook, and
//     PS4's shadow allocation loop `0x22a5cb0..0x22a5ccb`).
//   - 0x22a6037 (`mov r14d, dword ptr [rbp-0xc1c]`): captures explicit empty (`0`-light) frames
//     when `count == 0` (`je 0x22a6037` skipped `0x22a5ccd`).
//   - Strict zero-overhead early-out (~1 ns) when `BB_GPU_CLUSTERED_LIGHTS=0`.
// =================================================================================================
thread_local u64 g_clustered_captured_rbp{0ull};
thread_local u64 g_clustered_last_snap_seq{0ull};

void CaptureMainSceneClusteredLights(const Core::GuestRegisterSnapshot* r, bool expect_empty) {
    const bool clustered_on = Vulkan::ClusteredLightsEnabledGlobal();
    const bool fire_haze_on = Vulkan::FireHeatHazeTracker::Active();
    if (!clustered_on && !fire_haze_on) {
        return;
    }
    if (!r || r->rbp < 0x10d00ull) {
        return;
    }
    const u32 pass_id = *reinterpret_cast<const u32*>(r->rbp - 0xc20ull);
    if (pass_id != 0x3eu) {
        return;
    }
    const u64 view_ctx = r->r13;
    if (view_ctx < 0x10000ull) {
        return;
    }
    if (*reinterpret_cast<const u64*>(view_ctx + 0x1b90ull) != 0ull) {
        return;
    }

    if (expect_empty) {
        // Suppress redundant empty capture when `0x22a5ccd` already captured this exact
        // `sub_22a0a30` call (including when CPU-1 compaction reduced `[rbp-0xc00]` down to 0
        // and `0x22a5d6f` branched to `0x22a6037`).
        if (Vulkan::ShouldSuppressEmptyClusteredCapture(g_clustered_captured_rbp, r->rbp)) {
            return;
        }
    }

    const u32 count = *reinterpret_cast<const u32*>(r->rbp - 0xc00ull);
    if (expect_empty) {
        if (count != 0u) {
            return;
        }
    } else {
        if (count == 0u || count > 2048u) {
            return;
        }
    }

    // Lightweight path when Clustered Lights are disabled (`BB_GPU_CLUSTERED_LIGHTS=0`) but
    // Fire Heat Haze is active: collect only active warm fire PointLights without touching
    // ClusteredLightCpuSnapshot or CPU-1 light compaction.
    if (!clustered_on) {
        if (!expect_empty) {
            g_clustered_captured_rbp = r->rbp;
        }
        std::vector<Vulkan::WarmFireLight> warm_fire_lights;
        if (count > 0u) {
            const u64 ptrs_addr = *reinterpret_cast<const u64*>(r->rbp - 0xc08ull);
            if (ptrs_addr >= 0x10000ull) {
                constexpr u64 kPointLightAllocFn = ImageBase + 0xea0a20ull;
                warm_fire_lights.reserve(std::min<u32>(count, 64u));
                for (u32 i = 0u; i < count; ++i) {
                    const u64 packed_addr = *reinterpret_cast<const u64*>(ptrs_addr + u64(i) * 8ull);
                    if (packed_addr < 0x10000ull) {
                        continue;
                    }
                    const u8* p = reinterpret_cast<const u8*>(packed_addr);
                    const u64 vtbl = *reinterpret_cast<const u64*>(p);
                    if (vtbl < 0x10000ull) {
                        continue;
                    }
                    const u64 alloc_fn = *reinterpret_cast<const u64*>(vtbl + 0x18ull);
                    const u32 bucket = *reinterpret_cast<const u32*>(p + 0x14u);
                    const bool is_point = (alloc_fn == kPointLightAllocFn) || bucket == 0x65u ||
                                          bucket == 0x66u || bucket == 0x6au || bucket == 0x6bu;
                    if (!is_point) {
                        continue;
                    }
                    float pos_v_invr2[4]{};
                    float diff_exp[4]{};
                    float spec_luma[4]{};
                    float pos_w[4]{};
                    float radius = 0.0f;
                    std::memcpy(pos_v_invr2, p + 0x20u, sizeof(pos_v_invr2));
                    std::memcpy(diff_exp, p + 0x30u, sizeof(diff_exp));
                    std::memcpy(spec_luma, p + 0x40u, sizeof(spec_luma));
                    std::memcpy(&radius, p + 0x7cu, sizeof(float));
                    std::memcpy(pos_w, p + 0x80u, sizeof(pos_w));
                    const float inv_r2 = pos_v_invr2[3];
                    if (!(radius > 1e-4f) || !std::isfinite(radius)) {
                        if (std::isfinite(inv_r2) && inv_r2 > 1e-8f) {
                            radius = 1.0f / std::sqrt(inv_r2);
                        }
                    }
                    if (!std::isfinite(pos_w[0]) || !std::isfinite(pos_w[1]) ||
                        !std::isfinite(pos_w[2])) {
                        continue;
                    }
                    const float lr = std::max(diff_exp[0], spec_luma[0]);
                    const float lg = std::max(diff_exp[1], spec_luma[1]);
                    const float lb = std::max(diff_exp[2], spec_luma[2]);
                    if (Vulkan::FireHeatHazeTracker::IsWarmFirePointLight(lr, lg, lb, radius)) {
                        warm_fire_lights.push_back(
                            Vulkan::WarmFireLight{pos_w[0], pos_w[1], pos_w[2], radius});
                    }
                }
            }
        }
        Vulkan::FireHeatHazeTracker::Get().UpdateWarmFireLights(warm_fire_lights);
        return;
    }

    std::vector<Vulkan::WarmFireLight> warm_fire_lights;
    auto publish_and_track = [&](Vulkan::ClusteredLightCpuSnapshot&& s) {
        if (!expect_empty) {
            g_clustered_captured_rbp = r->rbp;
        }
        if (fire_haze_on) {
            Vulkan::FireHeatHazeTracker::Get().UpdateWarmFireLights(warm_fire_lights);
        }
        g_clustered_last_snap_seq = Vulkan::PublishClusteredLightSnapshotGlobal(std::move(s));
    };

    const u64 render_ctx_addr = r->rbp - 0x8b0ull;
    Vulkan::ClusteredLightCpuSnapshot snap{};
    std::memcpy(snap.view_mat.data(), reinterpret_cast<const void*>(render_ctx_addr + 0x10ull),
                sizeof(snap.view_mat));
    std::memcpy(snap.proj_mat.data(), reinterpret_cast<const void*>(render_ctx_addr + 0x50ull),
                sizeof(snap.proj_mat));
    std::memcpy(snap.inv_view_mat.data(), reinterpret_cast<const void*>(render_ctx_addr + 0xd0ull),
                sizeof(snap.inv_view_mat));
    std::memcpy(&snap.fov_y, reinterpret_cast<const void*>(render_ctx_addr + 0x3b0ull),
                sizeof(float));
    std::memcpy(&snap.cam_near, reinterpret_cast<const void*>(render_ctx_addr + 0x3b4ull),
                sizeof(float));
    std::memcpy(&snap.cam_far, reinterpret_cast<const void*>(render_ctx_addr + 0x3b8ull),
                sizeof(float));
    std::memcpy(&snap.cam_width, reinterpret_cast<const void*>(render_ctx_addr + 0x3bcull),
                sizeof(u32));
    std::memcpy(&snap.cam_height, reinterpret_cast<const void*>(render_ctx_addr + 0x3c0ull),
                sizeof(u32));
    if (std::isfinite(snap.cam_near) && std::isfinite(snap.cam_far) && snap.cam_near > snap.cam_far) {
        std::swap(snap.cam_near, snap.cam_far);
    }

    snap.raw_input_count = count;
    if (count > 0u) {
        const u64 ptrs_addr = *reinterpret_cast<const u64*>(r->rbp - 0xc08ull);
        if (ptrs_addr < 0x10000ull) {
            publish_and_track(std::move(snap));
            return;
        }
        const u32 max_captured_lights =
            std::clamp<u32>(Vulkan::ClusteredLightsMaxLightsGlobal(), 64u, 1024u);
        constexpr u64 kPointLightAllocFn = ImageBase + 0xea0a20ull;
        constexpr u64 kSpotLightAllocFn = ImageBase + 0xea17c0ull;

        // Deterministic ordering: collect unshadowed lights FIRST (`0 .. unsh_light_count - 1`)
        // and shadowed lights SECOND (`unsh_light_count .. total - 1`) so clustered shading can
        // early-break as soon as `light_idx >= pc.unsh_light_count`. Also track `keep_ptrs` for
        // safe in-place CPU-1 compaction when clustered shading is active & healthy.
        std::vector<Vulkan::GpuClusteredLight> unsh_lights;
        std::vector<Vulkan::GpuClusteredLight> sh_lights;
        std::vector<u64> keep_ptrs;
        unsh_lights.reserve(std::min<u32>(count, max_captured_lights));
        sh_lights.reserve(16u);
        keep_ptrs.reserve(count);
        snap.spot_projs.reserve(16u);

        for (u32 i = 0u; i < count; ++i) {
            const u64 packed_addr = *reinterpret_cast<const u64*>(ptrs_addr + u64(i) * 8ull);
            if (packed_addr < 0x10000ull) {
                ++snap.count_skipped;
                keep_ptrs.push_back(packed_addr);
                continue;
            }
            const u8* p = reinterpret_cast<const u8*>(packed_addr);
            const u64 vtbl = *reinterpret_cast<const u64*>(p);
            if (vtbl < 0x10000ull) {
                ++snap.count_skipped;
                keep_ptrs.push_back(packed_addr);
                continue;
            }
            const u64 alloc_fn = *reinterpret_cast<const u64*>(vtbl + 0x18ull);
            const u32 bucket = *reinterpret_cast<const u32*>(p + 0x14u);

            const bool is_point = (alloc_fn == kPointLightAllocFn) || bucket == 0x65u ||
                                  bucket == 0x66u || bucket == 0x6au || bucket == 0x6bu;
            const bool is_spot = !is_point &&
                                 ((alloc_fn == kSpotLightAllocFn) || bucket == 0x67u ||
                                  bucket == 0x68u || bucket == 0x6cu || bucket == 0x6du);

            if (is_point) {
                float pos_v_invr2[4]{};
                float diff_exp[4]{};
                float spec_luma[4]{};
                float pos_w[4]{};
                float radius = 0.0f;
                float rim_scale = 0.0f;
                float rim_pow = 0.0f;
                float shadow_dens = 0.0f;
                u64 shadow_entry = 0ull;
                std::memcpy(pos_v_invr2, p + 0x20u, sizeof(pos_v_invr2));
                std::memcpy(diff_exp, p + 0x30u, sizeof(diff_exp));
                std::memcpy(spec_luma, p + 0x40u, sizeof(spec_luma));
                std::memcpy(&radius, p + 0x7cu, sizeof(float));
                std::memcpy(pos_w, p + 0x80u, sizeof(pos_w));
                std::memcpy(&rim_scale, p + 0x90u, sizeof(float));
                std::memcpy(&rim_pow, p + 0x94u, sizeof(float));
                std::memcpy(&shadow_dens, p + 0x9cu, sizeof(float));
                std::memcpy(&shadow_entry, p + 0xa8u, sizeof(u64));

                float inv_r2 = pos_v_invr2[3];
                if (!(radius > 1e-4f) || !std::isfinite(radius)) {
                    if (std::isfinite(inv_r2) && inv_r2 > 1e-8f) {
                        radius = 1.0f / std::sqrt(inv_r2);
                    }
                }
                if (!(radius > 1e-4f) || !std::isfinite(radius) ||
                    !std::isfinite(pos_v_invr2[0]) || !std::isfinite(pos_v_invr2[1]) ||
                    !std::isfinite(pos_v_invr2[2])) {
                    ++snap.count_skipped;
                    keep_ptrs.push_back(packed_addr);
                    continue;
                }
                if (!(inv_r2 > 0.0f) || !std::isfinite(inv_r2)) {
                    inv_r2 = 1.0f / (radius * radius);
                }

                const bool shadowed =
                    (shadow_entry != 0ull) || (bucket == 0x66u || bucket == 0x6bu);
                const bool is_legacy = (bucket == 0x6au || bucket == 0x6bu);
                const float energy =
                    std::max({std::fabs(diff_exp[0]), std::fabs(diff_exp[1]),
                              std::fabs(diff_exp[2]), std::fabs(spec_luma[0]),
                              std::fabs(spec_luma[1]), std::fabs(spec_luma[2])});
                const bool muted = !(energy > 1e-6f);
                if (muted) {
                    ++snap.count_muted;
                } else if (fire_haze_on && std::isfinite(pos_w[0]) && std::isfinite(pos_w[1]) &&
                           std::isfinite(pos_w[2])) {
                    const float lr = std::max(diff_exp[0], spec_luma[0]);
                    const float lg = std::max(diff_exp[1], spec_luma[1]);
                    const float lb = std::max(diff_exp[2], spec_luma[2]);
                    if (Vulkan::FireHeatHazeTracker::IsWarmFirePointLight(lr, lg, lb, radius)) {
                        warm_fire_lights.push_back(
                            Vulkan::WarmFireLight{pos_w[0], pos_w[1], pos_w[2], radius});
                    }
                }
                if (shadowed) {
                    if (is_legacy) ++snap.count_sh_pt_leg;
                    else ++snap.count_sh_pt_phys;
                    keep_ptrs.push_back(packed_addr);
                } else {
                    if (is_legacy) ++snap.count_unsh_pt_leg;
                    else ++snap.count_unsh_pt_phys;
                }

                if (unsh_lights.size() + sh_lights.size() >= max_captured_lights) {
                    ++snap.count_truncated;
                    if (!shadowed) {
                        keep_ptrs.push_back(packed_addr);
                    }
                    continue;
                }
                Vulkan::GpuClusteredLight gl{};
                gl.pos_view_radius[0] = pos_v_invr2[0];
                gl.pos_view_radius[1] = pos_v_invr2[1];
                gl.pos_view_radius[2] = pos_v_invr2[2];
                gl.pos_view_radius[3] = radius;
                gl.pos_world_inv_r2[0] = std::isfinite(pos_w[0]) ? pos_w[0] : 0.0f;
                gl.pos_world_inv_r2[1] = std::isfinite(pos_w[1]) ? pos_w[1] : 0.0f;
                gl.pos_world_inv_r2[2] = std::isfinite(pos_w[2]) ? pos_w[2] : 0.0f;
                gl.pos_world_inv_r2[3] = inv_r2;
                gl.diff_color_spec_exp[0] = diff_exp[0];
                gl.diff_color_spec_exp[1] = diff_exp[1];
                gl.diff_color_spec_exp[2] = diff_exp[2];
                gl.diff_color_spec_exp[3] = diff_exp[3];
                gl.spec_color_rim_scale[0] = spec_luma[0];
                gl.spec_color_rim_scale[1] = spec_luma[1];
                gl.spec_color_rim_scale[2] = spec_luma[2];
                gl.spec_color_rim_scale[3] = std::isfinite(rim_scale) ? rim_scale : 0.0f;
                gl.spot_dir_cos[0] = 0.0f;
                gl.spot_dir_cos[1] = 0.0f;
                gl.spot_dir_cos[2] = 1.0f;
                gl.spot_dir_cos[3] = -1.0f;
                gl.meta[0] = Vulkan::PackClusterLightMeta0(
                    is_legacy ? Vulkan::ClusteredLightType::PointLegacy
                              : Vulkan::ClusteredLightType::PointPhysical,
                    shadowed, muted, static_cast<u8>(bucket & 0xFFu),
                    static_cast<u8>(Vulkan::kClusterNoSpotProj));
                const float safe_rim_pow = std::isfinite(rim_pow) ? rim_pow : 0.0f;
                const float safe_sh_dens = std::isfinite(shadow_dens) ? shadow_dens : 0.0f;
                std::memcpy(&gl.meta[1], &safe_rim_pow, sizeof(u32));
                std::memcpy(&gl.meta[2], &safe_sh_dens, sizeof(u32));
                gl.meta[3] = static_cast<u32>(packed_addr & 0xFFFFFFFFull);
                if (shadowed) {
                    sh_lights.push_back(gl);
                } else {
                    unsh_lights.push_back(gl);
                }
            } else if (is_spot) {
                float pos_v_r[4]{};
                float diff_exp[4]{};
                float spec_luma[4]{};
                float spot_proj[4][4]{};
                float shadow_dens = 0.0f;
                float rim_scale = 0.0f;
                float rim_pow = 0.0f;
                u64 shadow_entry = 0ull;
                u8 is_legacy_byte = 0u;
                std::memcpy(pos_v_r, p + 0x20u, sizeof(pos_v_r));
                std::memcpy(diff_exp, p + 0x30u, sizeof(diff_exp));
                std::memcpy(spec_luma, p + 0x40u, sizeof(spec_luma));
                std::memcpy(spot_proj, p + 0x50u, sizeof(spot_proj));
                std::memcpy(&shadow_dens, p + 0x90u, sizeof(float));
                std::memcpy(&rim_scale, p + 0x94u, sizeof(float));
                std::memcpy(&rim_pow, p + 0x98u, sizeof(float));
                std::memcpy(&shadow_entry, p + 0x170u, sizeof(u64));
                std::memcpy(&is_legacy_byte, p + 0x179u, sizeof(u8));

                const float radius = pos_v_r[3];
                if (!(radius > 1e-4f) || !std::isfinite(radius) ||
                    !std::isfinite(pos_v_r[0]) || !std::isfinite(pos_v_r[1]) ||
                    !std::isfinite(pos_v_r[2])) {
                    ++snap.count_skipped;
                    keep_ptrs.push_back(packed_addr);
                    continue;
                }
                const float inv_r2 = 1.0f / (radius * radius);
                const bool shadowed =
                    (shadow_entry != 0ull) || (bucket == 0x68u || bucket == 0x6du);
                const bool is_legacy =
                    (is_legacy_byte != 0u) || (bucket == 0x6cu || bucket == 0x6du);
                const float energy =
                    std::max({std::fabs(diff_exp[0]), std::fabs(diff_exp[1]),
                              std::fabs(diff_exp[2]), std::fabs(spec_luma[0]),
                              std::fabs(spec_luma[1]), std::fabs(spec_luma[2])});
                const bool muted = !(energy > 1e-6f);
                if (muted) {
                    ++snap.count_muted;
                }
                if (shadowed) {
                    ++snap.count_sh_spot;
                    keep_ptrs.push_back(packed_addr);
                } else {
                    ++snap.count_unsh_spot;
                }

                if (unsh_lights.size() + sh_lights.size() >= max_captured_lights) {
                    ++snap.count_truncated;
                    if (!shadowed) {
                        keep_ptrs.push_back(packed_addr);
                    }
                    continue;
                }

                u8 spot_proj_idx = static_cast<u8>(Vulkan::kClusterNoSpotProj);
                if (snap.spot_projs.size() < Vulkan::kClusterMaxSpotLights) {
                    spot_proj_idx = static_cast<u8>(snap.spot_projs.size());
                    Vulkan::GpuClusteredSpotProj sp{};
                    std::memcpy(sp.row, spot_proj, sizeof(sp.row));
                    snap.spot_projs.push_back(sp);
                } else if (!shadowed) {
                    ++snap.spot_truncated;
                    keep_ptrs.push_back(packed_addr);
                    continue;
                }

                // Transform View-space spot apex into World space via row-vector `inv_view_mat`.
                const auto& iv = snap.inv_view_mat;
                const float wx = pos_v_r[0] * iv[0] + pos_v_r[1] * iv[4] + pos_v_r[2] * iv[8] + iv[12];
                const float wy = pos_v_r[0] * iv[1] + pos_v_r[1] * iv[5] + pos_v_r[2] * iv[9] + iv[13];
                const float wz = pos_v_r[0] * iv[2] + pos_v_r[1] * iv[6] + pos_v_r[2] * iv[10] + iv[14];

                Vulkan::GpuClusteredLight gl{};
                gl.pos_view_radius[0] = pos_v_r[0];
                gl.pos_view_radius[1] = pos_v_r[1];
                gl.pos_view_radius[2] = pos_v_r[2];
                gl.pos_view_radius[3] = radius;
                gl.pos_world_inv_r2[0] = std::isfinite(wx) ? wx : 0.0f;
                gl.pos_world_inv_r2[1] = std::isfinite(wy) ? wy : 0.0f;
                gl.pos_world_inv_r2[2] = std::isfinite(wz) ? wz : 0.0f;
                gl.pos_world_inv_r2[3] = inv_r2;
                gl.diff_color_spec_exp[0] = diff_exp[0];
                gl.diff_color_spec_exp[1] = diff_exp[1];
                gl.diff_color_spec_exp[2] = diff_exp[2];
                gl.diff_color_spec_exp[3] = diff_exp[3];
                gl.spec_color_rim_scale[0] = spec_luma[0];
                gl.spec_color_rim_scale[1] = spec_luma[1];
                gl.spec_color_rim_scale[2] = spec_luma[2];
                gl.spec_color_rim_scale[3] = std::isfinite(rim_scale) ? rim_scale : 0.0f;
                Vulkan::ExtractSpotConeFromProjRows(spot_proj[0], spot_proj[1], spot_proj[3],
                                                    gl.spot_dir_cos);
                gl.meta[0] = Vulkan::PackClusterLightMeta0(
                    is_legacy ? Vulkan::ClusteredLightType::SpotLegacy
                              : Vulkan::ClusteredLightType::SpotPhysical,
                    shadowed, muted, static_cast<u8>(bucket & 0xFFu), spot_proj_idx);
                const float safe_rim_pow = std::isfinite(rim_pow) ? rim_pow : 0.0f;
                const float safe_sh_dens = std::isfinite(shadow_dens) ? shadow_dens : 0.0f;
                std::memcpy(&gl.meta[1], &safe_rim_pow, sizeof(u32));
                std::memcpy(&gl.meta[2], &safe_sh_dens, sizeof(u32));
                gl.meta[3] = static_cast<u32>(packed_addr & 0xFFFFFFFFull);
                if (shadowed) {
                    sh_lights.push_back(gl);
                } else {
                    unsh_lights.push_back(gl);
                }
            } else if (bucket == 0x69u) {
                ++snap.count_line;
                keep_ptrs.push_back(packed_addr);
            } else {
                ++snap.count_skipped;
                keep_ptrs.push_back(packed_addr);
            }
        }

        snap.unsh_light_count = static_cast<u32>(unsh_lights.size());
        snap.lights = std::move(unsh_lights);
        if (!sh_lights.empty()) {
            snap.lights.insert(snap.lights.end(), sh_lights.begin(), sh_lights.end());
        }

        // Safe CPU-1 in-place compaction of unshadowed buckets (`0x65, 0x6a, 0x67, 0x6c`).
        // Verified via `eboot.bin` `0x22a5ccd..0x22a6050` & `0xea4410`: `[rbp-0xc08]` (`ptrs_addr`)
        // and `[rbp-0xc00]` (`count`) are read ONLY by the `LightTileWorker` loop (`0x22a5e99..0x22a5ea9`)
        // and NEVER by `ps_dda49e89_light_vol` or FFX; `0xea4410` explicitly early-outs on `count == 0`
        // at `0xea4b93` (`cmp [rbp-0x2f8], 0; je 0xea55a0`).
        const bool can_compact_cpu1 =
            Vulkan::ClusteredLightsCpu1CompactAllowedGlobal() &&
            !BbSettings::Get().dbg_clustered_lights_force_legacy.load(std::memory_order_relaxed) &&
            snap.count_truncated == 0u && snap.spot_truncated == 0u &&
            snap.unsh_light_count > 0u && keep_ptrs.size() < count;
        if (can_compact_cpu1) {
            auto* dst_ptrs = reinterpret_cast<u64*>(ptrs_addr);
            if (!keep_ptrs.empty()) {
                std::memcpy(dst_ptrs, keep_ptrs.data(), keep_ptrs.size() * sizeof(u64));
            }
            *reinterpret_cast<u32*>(r->rbp - 0xc00ull) = static_cast<u32>(keep_ptrs.size());
            snap.cpu1_compacted = true;
            snap.cpu1_compacted_lights = count - static_cast<u32>(keep_ptrs.size());
        }
    }

    publish_and_track(std::move(snap));
}

void PS4_SYSV_ABI ClusteredLightCaptureHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    CaptureMainSceneClusteredLights(r, false);
}

void PS4_SYSV_ABI ClusteredLightEmptyCaptureHook(u64 /*user*/,
                                                 const Core::GuestRegisterSnapshot* r) {
    CaptureMainSceneClusteredLights(r, true);
}

bool InstallClusteredLightCaptureHooks() {
    // 0x22a5ccd: mov byte ptr [rbp-0x4af], 1 (post-shadow unconditional merge for count > 0)
    constexpr std::array<u8, 7> post_shadow_code{0xc6, 0x85, 0x51, 0xfb, 0xff, 0xff, 0x01};
    // 0x22a6037: mov r14d, dword ptr [rbp-0xc1c] (merge point reached by `je` when count == 0)
    constexpr std::array<u8, 7> empty_merge_code{0x44, 0x8b, 0xb5, 0xe4, 0xf3, 0xff, 0xff};
    const bool ok_main = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x22a5ccdull), post_shadow_code, 0,
        ClusteredLightCaptureHook);
    const bool ok_empty = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x22a6037ull), empty_merge_code, 0,
        ClusteredLightEmptyCaptureHook);
    return ok_main && ok_empty;
}

// =================================================================================================
// Instant Torch Extinguish on Unequip / Hide (ChrWeaponSfxNode, BB_TORCH_INSTANT_EXTINGUISH)
//   - Torch (20100000) and Hunter's Torch (20000000) attach SpEffectParam[404] -> SpEffectVfxParam[158]
//     (effectType = 2 left-hand weapon SFX, midstSfxId = 21051 -> f000021051.fxr).
//   - Vanilla ChrWeaponSfxNode (vtable 0x532f840, shared with Fire/Bolt Paper buffs) terminates weapon
//     FX via StopEmit (flag 0x1) instead of KillImmediate (flag 0x2). Because f000021051.fxr has 0.5 s
//     flame emitters + an attached FFX point light, unequipping or 2-handing away the Torch leaves its
//     fire, point light, and Enhanced dynamic shadows floating in mid-air for ~0.5 s after the torch
//     model disappears.
//   - Upgrading ONLY Torch SFX (21051) from StopEmit (0x1) -> KillImmediate (0x2) at all 3 termination
//     sites extinguishes flame, point light, and dynamic shadows on the exact frame the Torch vanishes,
//     while leaving Fire/Bolt Paper, Empty Phantasm Shell, Boom Hammer, and Hand Lantern 100% vanilla.
// =================================================================================================
inline bool IsTorchWeaponSfxId(u32 sfx_id) noexcept {
    return sfx_id == 21051u || sfx_id == 100021051u || sfx_id == 103021051u;
}

std::atomic<bool> g_torch_extinguish_logged{false};
std::atomic<u64> g_last_torch_extinguish_us{0};

struct FadingTorchLightTrack {
    u64 light_ptr = 0;
    float rel[3]{};
    u64 expire_us = 0;
};
std::mutex g_fading_torch_mtx;
std::array<FadingTorchLightTrack, 4> g_fading_torch_lights{};

inline void PromoteTorchFxStopToImmediateKill(u64 fx_addr) noexcept {
    if (fx_addr < 0x10000ull) {
        return;
    }
    auto* fx_flags = reinterpret_cast<u8*>(fx_addr + 0x10ull);
    *fx_flags = static_cast<u8>((*fx_flags & ~0x01u) | 0x02u);
    g_last_torch_extinguish_us.store(SteadyNowUsDyn(), std::memory_order_release);
    if (!g_torch_extinguish_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("[TorchFx] Instant extinguish active (Torch SFX 21051 StopEmit -> KillImmediate)\n");
    }
}

void PS4_SYSV_ABI TorchLightFadeRegisterHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->r15 < 0x10000ull || !TorchInstantExtinguishEnabled()) {
        return;
    }
    const u64 now_us = SteadyNowUsDyn();
    const u64 last_ext = g_last_torch_extinguish_us.load(std::memory_order_acquire);
    if (last_ext == 0ull || now_us < last_ext || (now_us - last_ext) > 250000ull) {
        return;
    }
    float px = 0.0f, py = 0.0f, pz = 0.0f;
    if (!ReadLocalPlayerPhysicsPosForHooks(px, py, pz)) {
        return;
    }
    float lpos[3]{};
    float ldiff[3]{};
    std::memcpy(lpos, reinterpret_cast<const void*>(r->r15 + 0x110ull), sizeof(lpos));
    std::memcpy(ldiff, reinterpret_cast<const void*>(r->r15 + 0x70ull), sizeof(ldiff));
    if (!std::isfinite(lpos[0]) || !std::isfinite(lpos[1]) || !std::isfinite(lpos[2])) {
        return;
    }
    const float dx = lpos[0] - px;
    const float dy = lpos[1] - py;
    const float dz = lpos[2] - pz;
    const float horiz_d = std::sqrt(dx * dx + dz * dz);
    const bool is_warm = (ldiff[0] > ldiff[2] * 1.18f) && (ldiff[0] >= ldiff[1] * 0.85f);
    if (!is_warm || horiz_d > 1.65f || dy < -0.25f || dy > 2.50f) {
        return;
    }
    std::scoped_lock lk{g_fading_torch_mtx};
    size_t dst = 0;
    u64 oldest = ~0ull;
    for (size_t i = 0; i < g_fading_torch_lights.size(); ++i) {
        auto& e = g_fading_torch_lights[i];
        if (e.light_ptr == r->r15 || e.light_ptr == 0ull || now_us > e.expire_us) {
            dst = i;
            break;
        }
        if (e.expire_us < oldest) {
            oldest = e.expire_us;
            dst = i;
        }
    }
    g_fading_torch_lights[dst] = {r->r15, {dx, dy, dz}, now_us + 1500000ull};
}

void PS4_SYSV_ABI TorchLightFadeFollowHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->r13 < 0x10000ull || !TorchInstantExtinguishEnabled()) {
        return;
    }
    // LightManager::UpdateFadeOut (0xee5560): r13 = FadeEntry* (+0x24 = remaining_sec, +0x28 = GXPointLight*).
    const u64 light_ptr = *reinterpret_cast<const u64*>(r->r13 + 0x28ull);
    if (light_ptr < 0x10000ull) {
        return;
    }
    const float rem = *reinterpret_cast<const float*>(r->r13 + 0x24ull);
    const u64 now_us = SteadyNowUsDyn();
    float rel[3]{};
    bool matched = false;
    {
        std::scoped_lock lk{g_fading_torch_mtx};
        for (auto& e : g_fading_torch_lights) {
            if (e.light_ptr != light_ptr) {
                continue;
            }
            if (rem <= 0.0f || now_us > e.expire_us) {
                e.light_ptr = 0ull;
                return;
            }
            rel[0] = e.rel[0];
            rel[1] = e.rel[1];
            rel[2] = e.rel[2];
            matched = true;
            break;
        }
    }
    if (!matched) {
        return;
    }
    if (*reinterpret_cast<const u8*>(light_ptr + 0xc4ull) != 0u) {
        return;
    }
    float px = 0.0f, py = 0.0f, pz = 0.0f;
    if (!ReadLocalPlayerPhysicsPosForHooks(px, py, pz)) {
        return;
    }
    float old_pos[3]{};
    std::memcpy(old_pos, reinterpret_cast<const void*>(light_ptr + 0x110ull), sizeof(old_pos));
    const float nx = px + rel[0];
    const float ny = py + rel[1];
    const float nz = pz + rel[2];
    const float step2 = (nx - old_pos[0]) * (nx - old_pos[0]) +
                        (ny - old_pos[1]) * (ny - old_pos[1]) +
                        (nz - old_pos[2]) * (nz - old_pos[2]);
    if (std::isfinite(step2) && step2 < 25.0f) {
        const float new_pos[3] = {nx, ny, nz};
        std::memcpy(reinterpret_cast<void*>(light_ptr + 0x110ull), new_pos, sizeof(new_pos));
    }
}

void PS4_SYSV_ABI TorchWeaponSfxDtorHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->r15 < 0x10000ull || !TorchInstantExtinguishEnabled()) {
        return;
    }
    // ChrWeaponSfxNode::~ChrWeaponSfxNode (0x18b4a90): 4 dummy-poly slots at +0x40/+0x60/+0x80/+0xa0,
    // each storing sfx_id (u32 +0x00) and FxInstance* (u64 +0x10). At 0x18b4b31, vanilla just set
    // StopEmit (0x1) on all 4 slots and has not yet released refcounts or cleared slot pointers.
    for (u64 k = 0; k < 4ull; ++k) {
        const u64 slot_base = r->r15 + 0x40ull + k * 0x20ull;
        const u32 sfx_id = *reinterpret_cast<const u32*>(slot_base);
        if (!IsTorchWeaponSfxId(sfx_id)) {
            continue;
        }
        const u64 fx_addr = *reinterpret_cast<const u64*>(slot_base + 0x10ull);
        PromoteTorchFxStopToImmediateKill(fx_addr);
    }
}

void PS4_SYSV_ABI TorchWeaponSfxSlotStopHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->r9 < 0x10000ull || r->rax < 0x10000ull || !TorchInstantExtinguishEnabled()) {
        return;
    }
    // ChrWeaponSfxNode::UpdateSlot (0x18b4ff1 & 0x18b50e2): runs immediately after vanilla set
    // StopEmit (0x1) on rax (FxInstance*) and immediately before `mov dword ptr [r9], -1` clears
    // slot.sfx_id (still holding 21051 at [r9]). Handles 2-handing (L1), ladders, doors, and swaps.
    const u32 sfx_id = *reinterpret_cast<const u32*>(r->r9);
    if (!IsTorchWeaponSfxId(sfx_id)) {
        return;
    }
    PromoteTorchFxStopToImmediateKill(r->rax);
}

bool InstallTorchInstantExtinguishHooks() {
    if (!TorchInstantExtinguishEnabled()) {
        return false;
    }
    // 0x18b4b31 (ChrWeaponSfxNode::~ChrWeaponSfxNode): mov dword ptr [r15+0x20], -1 (8 bytes)
    constexpr std::array<u8, 8> dtor_code{0x41, 0xc7, 0x47, 0x20, 0xff, 0xff, 0xff, 0xff};
    // 0x18b4ff1 & 0x18b50e2 (ChrWeaponSfxNode::UpdateSlot): mov dword ptr [r9], -1 (7 bytes)
    constexpr std::array<u8, 7> slot_stop_code{0x41, 0xc7, 0x01, 0xff, 0xff, 0xff, 0xff};
    const bool ok_dtor = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x18b4b31ull), dtor_code, 0,
        TorchWeaponSfxDtorHook);
    const bool ok_s1 = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x18b4ff1ull), slot_stop_code, 0,
        TorchWeaponSfxSlotStopHook);
    const bool ok_s2 = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x18b50e2ull), slot_stop_code, 0,
        TorchWeaponSfxSlotStopHook);
    // 0xee597c (LightManager::FadeOutAndReleaseLight): vmovaps xmm1, [r15+0x70] (6 bytes)
    constexpr std::array<u8, 6> fade_reg_code{0xc4, 0xc1, 0x78, 0x28, 0x4f, 0x70};
    // 0xee5560 (LightManager::UpdateFadeOut): mov rbx, [r13+0x28]; mov r12, [r13+0x30] (8 bytes)
    constexpr std::array<u8, 8> fade_upd_code{0x49, 0x8b, 0x5d, 0x28, 0x4d, 0x8b, 0x65, 0x30};
    const bool ok_freg = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0xee597cull), fade_reg_code, 0,
        TorchLightFadeRegisterHook);
    const bool ok_fupd = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0xee5560ull), fade_upd_code, 0,
        TorchLightFadeFollowHook);
    const bool ok_fxr = EnsureFxrLoadTuneHookInstalled();
    return ok_dtor && ok_s1 && ok_s2 && ok_freg && ok_fupd && ok_fxr;
}

// =================================================================================================
// Live Player Light / Multiplayer Role Light / Hand Lantern / Torch Intensity Control (Issue #33)
//
// Verified on CUSA03173 v1.09 eboot.bin & frpg_sfxbnd_commoneffects.ffxbnd.dcx:
//   - FFXPointLightAction::Update (0x0f1e660):
//       rbx           = FFXPointLightAction*
//       [rbx + 0x28]  = GXPointLight*
//       [rbx + 0x08]  = FFXNode* -> [node + 0x58] = FFXEffectInstance* -> *(u32*)(eff + 0x00) = fxr_id
//       FXR IDs:
//         210         = Default invisible Player Aura Light (radius 3.50 m)
//         211..215    = Multiplayer / Covenant Role Aura Light (Co-op / Invader / Vileblood / Executioner / HoH)
//         21052       = Hand Lantern (EquipParamGoods 1412 -> SpEff 2010 -> Vfx 102, radius 5.25 m)
//         21051       = Torch & Hunter's Torch (EquipParamWeapon 20000000/20100000 -> SpEff 404 -> Vfx 158, 8.50 m)
//   - GXPointLight layout (verified in sub_0ea0610 & 0x021bba30):
//       +0x70: vec4(srgb_r, srgb_g, srgb_b, linear_diffuse_power)  -> +0x7c = linear diffuse multiplier
//       +0x80: vec4(srgb_r, srgb_g, srgb_b, linear_specular_power) -> +0x8c = linear specular multiplier
//       +0x110: vec4(pos.x, pos.y, pos.z, radius)                  -> +0x11c = radius
//   - Hook site 0x0f1eff5 (8 B: `vmovaps xmm1, XMMWORD PTR [rbp-0xa0]`):
//       Runs right after vanilla freshly writes diffuse/specular/radius (never accumulates across frames)
//       and right before `vucomiss xmm0, xmm1` deactivates the light via LightManager::SetLightActive(..., 0)
//       whenever radius <= 0.0f (0.000 ms GPU cost when set to 0%, instant reactivation when raised > 0%).
// =================================================================================================
std::atomic<u32> g_player_light_seen_mask{0u};

void PS4_SYSV_ABI FfxPointLightControlHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rbx < 0x10000ull || r->rbp < 0x10000ull) {
        return;
    }
    const auto& s = BbSettings::Get();
    const float pl_scale = s.player_light_intensity.load(std::memory_order_relaxed);
    const float coop_scale = s.coop_light_intensity.load(std::memory_order_relaxed);
    const float lantern_scale = s.hand_lantern_intensity.load(std::memory_order_relaxed);
    const float torch_scale = s.torch_light_intensity.load(std::memory_order_relaxed);

    // Fast path: when all 4 sliders are at 100% default and we haven't disabled anything, exit in ~3 ns.
    const bool all_default =
        std::fabs(pl_scale - 1.0f) < 1e-4f && std::fabs(coop_scale - 1.0f) < 1e-4f &&
        std::fabs(lantern_scale - 1.0f) < 1e-4f && std::fabs(torch_scale - 1.0f) < 1e-4f;
    if (all_default && (g_player_light_seen_mask.load(std::memory_order_relaxed) & 1u) != 0u) {
        return;
    }

    const u64 light = *reinterpret_cast<const u64*>(r->rbx + 0x28ull);
    const u64 node = *reinterpret_cast<const u64*>(r->rbx + 0x08ull);
    if (light < 0x10000ull || node < 0x10000ull) {
        return;
    }
    const u64 eff = *reinterpret_cast<const u64*>(node + 0x58ull);
    if (eff < 0x10000ull) {
        return;
    }
    const u32 fxr_id = *reinterpret_cast<const u32*>(eff);

    float scale = 1.0f;
    u32 seen_bit = 0u;
    const char* tag = nullptr;
    if (fxr_id == 210u) {
        scale = pl_scale;
        seen_bit = 1u << 0;
        tag = "PlayerAura(210)";
    } else if (fxr_id >= 211u && fxr_id <= 215u) {
        scale = coop_scale;
        seen_bit = 1u << 1;
        tag = "CoopRole(211..215)";
    } else if (fxr_id == 21052u || fxr_id == 100021052u || fxr_id == 103021052u) {
        scale = lantern_scale;
        seen_bit = 1u << 2;
        tag = "HandLantern(21052)";
    } else if (IsTorchWeaponSfxId(fxr_id)) {
        scale = torch_scale;
        seen_bit = 1u << 3;
        tag = "Torch(21051)";
    } else {
        return;
    }

    if ((g_player_light_seen_mask.fetch_or(seen_bit, std::memory_order_relaxed) & seen_bit) == 0u) {
        const float orig_r = *reinterpret_cast<const float*>(light + 0x11cull);
        const float orig_dw = *reinterpret_cast<const float*>(light + 0x7cull);
        std::printf("PlayerLightControl: matched %s fxr=%u (vanilla radius=%.2fm, power=%.2f, scale=%.0f%%)\n",
                    tag, fxr_id, orig_r, orig_dw, double(scale * 100.0f));
    }

    if (std::fabs(scale - 1.0f) < 1e-4f) {
        return;
    }
    auto* diff_w = reinterpret_cast<float*>(light + 0x7cull);
    auto* spec_w = reinterpret_cast<float*>(light + 0x8cull);
    auto* light_rad = reinterpret_cast<float*>(light + 0x11cull);
    auto* stack_rad = reinterpret_cast<float*>(r->rbp - 0xa0ull);
    if (scale <= 0.001f) {
        *diff_w = 0.0f;
        *spec_w = 0.0f;
        *light_rad = 0.0f;
        *stack_rad = 0.0f;
    } else {
        *diff_w *= scale;
        *spec_w *= scale;
        const float new_rad = (*light_rad) * std::sqrt(scale);
        *light_rad = new_rad;
        *stack_rad = new_rad;
    }
}

bool InstallPlayerLightControlHook() {
    // 0x0f1eff5 (FFXPointLightAction::Update): vmovaps xmm1, XMMWORD PTR [rbp-0xa0] (8 bytes)
    constexpr std::array<u8, 8> code{0xc5, 0xf8, 0x28, 0x8d, 0x60, 0xff, 0xff, 0xff};
    return Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x0f1eff5ull), code, 0,
                                      FfxPointLightControlHook);
}

// =================================================================================================
// Organic Fire Flicker (replaces LightBlinkCtrl::Update robotic triangle wave)
//
// Verified on CUSA03173 v1.09 eboot.bin:
//   - LightBlinkCtrl::Update (0x00ea25f0), called by BOTH GXPointLight::Update (0x22494a0, +0x130)
//     and GXSpotLight::Update (0x2249da0, +0x1ac) for every flickering bonfire, torch, brazier,
//     sconce, and lantern in the game:
//       +0x14: float blinkCycleMin    +0x18: float blinkCycleMax (both 0 => early return at 0xea2615)
//       +0x1c: float blinkFactorMin   +0x20: float blinkFactorMax (typically 1.0)
//       +0x24: float currentCycleDur  +0x28: float timer
//       +0x2c: float outputFactor     (read by sub_0ea0610 at GXPointLight+0x15c)
//   - Vanilla writes a flat linear V-shaped triangle wave (`1.0 -> factorMin -> 1.0`), producing
//     the metronomic sine-like pulsing on every fire source.
//   - Hook at 0x00ea2700 (9 B: `vaddss xmm0, xmm1, xmm0; vmovss [rdi+0x28], xmm0`) runs ONLY on
//     lights that actually blink (0 ns cost on non-blinking lights!) and replaces `[rdi+0x2c]` with
//     a multi-octave irrational-frequency asymmetric fire-turbulence curve strictly clamped within
//     vanilla `[factorMin, factorMax]`, uniquely phase-seeded per light.
// =================================================================================================
void PS4_SYSV_ABI OrganicFireFlickerHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rdi < 0x10000ull ||
        !BbSettings::Get().realistic_fire_flicker.load(std::memory_order_relaxed)) {
        return;
    }
    const float cycle_min = *reinterpret_cast<const float*>(r->rdi + 0x14ull);
    const float cycle_max = *reinterpret_cast<const float*>(r->rdi + 0x18ull);
    const float f_min = *reinterpret_cast<const float*>(r->rdi + 0x1cull);
    const float f_max = *reinterpret_cast<const float*>(r->rdi + 0x20ull);
    if (!std::isfinite(f_min) || !std::isfinite(f_max) || std::fabs(f_max - f_min) < 1e-4f) {
        return;
    }

    // Unique deterministic irrational phase offsets per light instance (SplitMix64 on pointer).
    u64 h = r->rdi ^ 0x9e3779b97f4a7c15ull;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ull;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebull;
    h ^= (h >> 31);
    const float p1 = float(h & 0xFFFFu) * (6.2831853f / 65536.0f);
    const float p2 = float((h >> 16) & 0xFFFFu) * (6.2831853f / 65536.0f);
    const float p3 = float((h >> 32) & 0xFFFFu) * (6.2831853f / 65536.0f);
    const float p4 = float((h >> 48) & 0xFFFFu) * (6.2831853f / 65536.0f);

    static std::atomic<std::int64_t> s_frozen_fire_us{0};
    const std::int64_t now_us = SteadyNowUsDyn();
    std::int64_t eff_us = now_us;
    if (BbCheats::IsWorldFreezeAbLive()) [[unlikely]] {
        std::int64_t frozen = s_frozen_fire_us.load(std::memory_order_relaxed);
        if (frozen == 0) {
            frozen = now_us;
            s_frozen_fire_us.store(frozen, std::memory_order_relaxed);
        }
        eff_us = frozen;
    } else if (s_frozen_fire_us.load(std::memory_order_relaxed) != 0) {
        s_frozen_fire_us.store(0, std::memory_order_relaxed);
    }
    const double t_sec = double(eff_us) * 1e-6;
    const float cycle_avg = std::clamp(0.5f * (cycle_min + cycle_max), 0.20f, 4.0f);
    const float speed = std::clamp(1.25f / cycle_avg, 0.45f, 3.0f);
    const float u = static_cast<float>(std::fmod(t_sec * double(speed), 10000.0));

    // 3-layer combustion turbulence (1/f pink spectrum, irrational frequency ratios = never loops):
    //  1) Slow ember/draft swell
    const float w1 = 0.48f * std::sin(u * 3.47f + p1) + 0.30f * std::sin(u * 2.13f + p2);
    //  2) Mid-frequency FM flame-tongue dance
    const float fm = 0.65f * std::sin(u * 2.71f + p4);
    const float w2 = 0.38f * std::sin(u * 9.83f + p3 + fm) + 0.24f * std::sin(u * 16.37f + p1 * 1.7f);
    //  3) Intermittent high-frequency crackle bursts (gated by slow envelope so it never buzzes)
    const float burst = 0.5f + 0.5f * std::sin(u * 5.29f + p4);
    const float w3 = 0.16f * std::sin(u * 29.11f + p2 * 2.3f) * burst * burst;

    // Mean-preserving (avg 0.500 = exact 1:1 vanilla FromSoftware triangle-wave brightness parity)
    // multi-octave combustion turbulence so lamps/candles never get artificially brighter than vanilla.
    const float n = std::clamp((w1 + w2 + w3) * 0.38f + 0.50f, 0.0f, 1.0f);
    *reinterpret_cast<float*>(r->rdi + 0x2cull) = f_min + n * (f_max - f_min);
}

bool InstallOrganicFireFlickerHook() {
    // 0x00ea2700 (LightBlinkCtrl::Update): vaddss xmm0, xmm1, xmm0; vmovss [rdi+0x28], xmm0 (9 bytes)
    constexpr std::array<u8, 9> code{0xc5, 0xf2, 0x58, 0xc0, 0xc5, 0xfa, 0x11, 0x47, 0x28};
    return Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x00ea2700ull), code, 0,
                                      OrganicFireFlickerHook);
}

// =================================================================================================
// Visual-Only Moon Phase / Time-of-Day & Hunter's Dream Fire Override (Issue #62)
//
// Strictly visual: NEVER mutates EventFlagMan story flags (9800..9802, 9462, 9900, 12101852) or saves.
//   1. Hooks GetEventFlagRange (0x013CFD80) via Core::InstallGuestFunctionResult and overrides
//      the returned 3-bit flag mask ONLY when (base_flag == 0x2648 && bit_count == 3) AND the
//      guest return address (*r->rsp - ImageBase) matches one of the 8 verified visual-only
//      callers in BbMoonPhase::Vma::kVisualReturnVmas (MapBlockLoader GParam/BTAB/BTL/BTPB,
//      WorldMapPieceBlock, WorldObjBlock, RapidReentry). EMEVD, TalkESD, and saves read real flags.
//   2. On the guest main thread (TickVisualMoonPhaseOnGameThread, always active when hook installed),
//      live changes poke Bloodborne's native TimeZone reload flag ([CurrentMapListPtr + 0x81] = 1 ->
//      0x1549290 -> 0x155f790), update the 28 verified skybox MapPieces via SetEntityDisp (0x013CA580,
//      EMEVD 2012[1]), 5 sky Objects via SetObjEnable (0x013CABD0) + SetEntityDisp (0x013CA580,
//      EMEVD 2005[3]), 23 sky lightshaft SFX and 9 m21_00 Workshop fire SFX via DeleteMapSfx
//      (0x01315E50, 2006[1]) / CreateMapSfx (0x01315FA0, 2006[2]), and trigger StaticMeshRegistry
//      entity resync so Tier 2 Static G-Buffer MDI immediately samples fresh .btab lightmaps.
// =================================================================================================
std::atomic<bool> g_moon_phase_hook_installed{false};
std::atomic<int> g_visual_hook_override_phase{-1};        // -1 = pass-through to real story flags, 0..3 = force
std::atomic<int> g_moon_phase_last_loaded_phase{-1};      // -1 = real story phase loaded; 0..3 = overridden phase loaded
std::atomic<std::uint64_t> g_moon_phase_hook_hits{0ull};  // total visual overrides returned by 0x013CFD80 hook

bool PS4_SYSV_ABI VisualMoonPhaseEventFlagRangeHook(u64 /*tag*/, Core::GuestRegisterSnapshot* r) {
    if (!r) {
        return false;
    }
    if (static_cast<std::uint32_t>(r->rsi) != BbMoonPhase::Vma::MoonPhaseFlagBase ||
        static_cast<std::uint32_t>(r->rdx) != BbMoonPhase::Vma::MoonPhaseBitCount) {
        return false;
    }
    if (r->rsp < 0x10000ull) {
        return false;
    }
    const u64 ret_addr = *reinterpret_cast<const u64*>(r->rsp);
    if (ret_addr < ImageBase || ret_addr >= ImageBase + 0x5800000ull) {
        return false;
    }
    const u64 ret_vma = ret_addr - ImageBase;
    if (!BbMoonPhase::IsVisualMoonPhaseReturnVma(ret_vma)) {
        return false;
    }
    const int forced_phase = g_visual_hook_override_phase.load(std::memory_order_acquire);
    const bool is_map_load = (ret_vma == BbMoonPhase::Vma::MapBlockLoadRet0 ||
                              ret_vma == BbMoonPhase::Vma::MapBlockLoadRet1);
    if (forced_phase < 0 || forced_phase > 3) {
        if (is_map_load) {
            g_moon_phase_last_loaded_phase.store(-1, std::memory_order_relaxed);
        }
        return false;
    }
    if (is_map_load) {
        g_moon_phase_last_loaded_phase.store(forced_phase, std::memory_order_relaxed);
    }
    r->rax = static_cast<u64>(BbMoonPhase::VisualPhaseToFlagBits(forced_phase));
    g_moon_phase_hook_hits.fetch_add(1ull, std::memory_order_relaxed);
    return true;
}

bool InstallVisualMoonPhaseHook() {
    // Prime the hook override phase before the very first MapBlockLoader::Load so saved
    // moon_phase_override in bbport.ini takes effect directly during initial map load.
    const int init_moon = BbSettings::ClampMoonPhaseOverride(
        BbSettings::Get().moon_phase_override.load(std::memory_order_relaxed));
    g_visual_hook_override_phase.store(
        (init_moon >= BbSettings::MoonPhaseMorning && init_moon <= BbSettings::MoonPhaseBloodMoon)
            ? (init_moon - 1)
            : -1,
        std::memory_order_release);
    const bool ok = Core::InstallGuestFunctionResult(
        reinterpret_cast<void*>(ImageBase + BbMoonPhase::Vma::GetEventFlagRange),
        BbMoonPhase::Vma::kGetEventFlagRangePrologue, 0, VisualMoonPhaseEventFlagRangeHook);
    if (ok) {
        g_moon_phase_hook_installed.store(true, std::memory_order_release);
    }
    return ok;
}

template <typename T>
bool SafeReadMoon(u64 addr, T& out) noexcept {
    if (addr < 0x10000ull || (addr >> 48) != 0ull || addr + sizeof(T) < addr) {
        return false;
    }
    const bool in_elf = (addr >= ImageBase && addr + sizeof(T) <= ImageBase + 0x5800000ull);
    if (in_elf || runtime_memory_is_mapped(static_cast<std::uintptr_t>(addr), sizeof(T)) != 0) {
        std::memcpy(&out, reinterpret_cast<const void*>(addr), sizeof(T));
        return true;
    }
    // MAIN heap singletons (WorldChrMan, CurrentMapList, MenuMan, WorldMapPieceMan, WorldObjMan,
    // WorldSfxMan) live outside DMEM tracked by runtime_memory_is_mapped(): probe fault-safely
    // via process_vm_readv on Linux / ReadProcessMemory via posix_win32.cpp on Windows.
    iovec local_iov{&out, sizeof(T)};
    iovec remote_iov{reinterpret_cast<void*>(addr), sizeof(T)};
    return ::process_vm_readv(::getpid(), &local_iov, 1, &remote_iov, 1, 0) ==
           static_cast<ssize_t>(sizeof(T));
}

template <typename T>
bool SafeWriteMoon(u64 addr, const T& val) noexcept {
    T probe{};
    if (!SafeReadMoon(addr, probe)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(addr), &val, sizeof(T));
    return true;
}

std::uint32_t QueryRealStoryFlagRange(std::uint32_t flag_base, std::uint32_t bit_count) noexcept {
    u64 efm = 0;
    if (!SafeReadMoon(ImageBase + BbMoonPhase::Vma::EventFlagManPtr, efm) || efm < 0x10000ull) {
        return 0u;
    }
    using GetEventFlagRangeFn = std::uint32_t PS4_SYSV_ABI (*)(void*, std::int32_t, std::int32_t);
    auto fn = reinterpret_cast<GetEventFlagRangeFn>(ImageBase + BbMoonPhase::Vma::GetEventFlagRange);
    // Called from host code (return address outside ImageBase), so our hook passes straight
    // through and reads untouched real story flags.
    return fn(reinterpret_cast<void*>(efm), static_cast<std::int32_t>(flag_base),
              static_cast<std::int32_t>(bit_count));
}

int QueryRealStoryMoonPhase() noexcept {
    return BbMoonPhase::FlagBitsToVisualPhase(
        QueryRealStoryFlagRange(BbMoonPhase::Vma::MoonPhaseFlagBase,
                                BbMoonPhase::Vma::MoonPhaseBitCount));
}

bool QueryRealStoryDreamFire() noexcept {
    return QueryRealStoryFlagRange(BbMoonPhase::Vma::DreamFireStoryFlag, 1u) != 0u;
}

bool QueryRealStoryDreamEndgameSky() noexcept {
    return QueryRealStoryFlagRange(BbMoonPhase::Vma::DreamEndgameSkyStoryFlag, 1u) != 0u;
}

std::uint32_t ReadCurrentPackedMapForMoon() noexcept {
    u64 map_list = 0;
    std::int32_t active_idx = -1;
    u64 list_obj = 0;
    std::int32_t count = 0;
    u64 entries = 0;
    std::uint32_t packed = 0xFFFFFFFFu;
    if (!SafeReadMoon(ImageBase + BbMoonPhase::Vma::CurrentMapListPtr, map_list) ||
        map_list < 0x10000ull ||
        !SafeReadMoon(map_list + 0x20ull, active_idx) || active_idx < 0 || active_idx > 256 ||
        !SafeReadMoon(map_list + 0x10ull, list_obj) || list_obj < 0x10000ull ||
        !SafeReadMoon(list_obj + 0x18ull, count) || active_idx >= count ||
        !SafeReadMoon(list_obj + 0x20ull, entries) || entries < 0x10000ull ||
        !SafeReadMoon(entries + static_cast<u64>(active_idx) * 0xA0ull + 0x08ull, packed)) {
        return 0xFFFFFFFFu;
    }
    return packed;
}

struct VisualWorldApplyCounts {
    int sky_toggled = 0;
    int obj_toggled = 0;
    int sfx_toggled = 0;
    int fire_toggled = 0;
};

VisualWorldApplyCounts ApplyVisualWorldOverrides(std::uint32_t packed_map, int sky_phase,
                                                 int dream_sky_phase, int dream_fire_mode,
                                                 bool apply_sky, bool apply_fire) noexcept {
    VisualWorldApplyCounts out{};

    u64 map_list = 0;
    u64 map_piece_man = 0;
    u64 obj_man = 0;
    u64 sfx_man = 0;
    const bool have_map_list =
        SafeReadMoon(ImageBase + BbMoonPhase::Vma::CurrentMapListPtr, map_list) &&
        map_list >= 0x10000ull;
    const bool have_map_piece =
        SafeReadMoon(ImageBase + BbMoonPhase::Vma::WorldMapPieceManPtr, map_piece_man) &&
        map_piece_man >= 0x10000ull;
    const bool have_obj =
        SafeReadMoon(ImageBase + BbMoonPhase::Vma::WorldObjManPtr, obj_man) &&
        obj_man >= 0x10000ull;
    const bool have_sfx =
        have_map_list &&
        SafeReadMoon(ImageBase + BbMoonPhase::Vma::WorldSfxManPtr, sfx_man) &&
        sfx_man >= 0x10000ull;

    using SetEntityDispFn = bool PS4_SYSV_ABI (*)(std::int32_t, std::int32_t);
    using SetObjEnableFn  = bool PS4_SYSV_ABI (*)(std::int32_t, std::int32_t);
    using DeleteMapSfxFn  = bool PS4_SYSV_ABI (*)(void*, std::int32_t, std::int32_t);
    using CreateMapSfxFn  = bool PS4_SYSV_ABI (*)(void*, std::int32_t);

    auto set_entity_disp =
        reinterpret_cast<SetEntityDispFn>(ImageBase + BbMoonPhase::Vma::SetEntityDisp);
    auto set_obj_enable =
        reinterpret_cast<SetObjEnableFn>(ImageBase + BbMoonPhase::Vma::SetObjEnable);
    auto delete_map_sfx =
        reinterpret_cast<DeleteMapSfxFn>(ImageBase + BbMoonPhase::Vma::DeleteMapSfx);
    auto create_map_sfx =
        reinterpret_cast<CreateMapSfxFn>(ImageBase + BbMoonPhase::Vma::CreateMapSfx);

    if (apply_sky && sky_phase >= 0 && sky_phase <= 3) {
        // 1. Skybox & distant-vista MapPieces (EMEVD 2012[1] -> 0x013CA580).
        // 0x013CA580 reads both WorldObjMan (0x553b168) and WorldMapPieceMan (0x553b158).
        if (have_map_piece && have_obj) {
            for (const auto& rule : BbMoonPhase::kVisualSkyboxRules) {
                const std::int32_t enable =
                    BbMoonPhase::ShouldEnableSkyboxRule(rule, sky_phase) ? 1 : 0;
                if (set_entity_disp(rule.entity_id, enable)) {
                    ++out.sky_toggled;
                }
            }
            // 2. Sky / Moon Objects (EMEVD 2005[3] -> 0x013CABD0 + 0x013CA580).
            for (const auto& rule : BbMoonPhase::kVisualSkyObjectRules) {
                const int rule_phase =
                    (rule.packed_map == BbMoonPhase::Vma::PackedMapHuntersDream) ? dream_sky_phase
                                                                                  : sky_phase;
                const std::int32_t enable =
                    BbMoonPhase::ShouldEnableSkyboxRule(rule, rule_phase) ? 1 : 0;
                (void)set_obj_enable(rule.entity_id, enable);
                if (set_entity_disp(rule.entity_id, enable)) {
                    ++out.obj_toggled;
                }
            }
        }
        // 3. Sky lightshaft MapSFX emitters (EMEVD 2006[1]/[2] -> 0x01315E50 / 0x01315FA0).
        if (have_sfx) {
            for (const auto& rule : BbMoonPhase::kVisualSkySfxRules) {
                const bool enable = BbMoonPhase::ShouldEnableSkyboxRule(rule, sky_phase);
                const bool hit = enable ? create_map_sfx(nullptr, rule.entity_id)
                                        : delete_map_sfx(nullptr, rule.entity_id, 0);
                if (hit) {
                    ++out.sfx_toggled;
                }
            }
        }
    }

    // 4. Hunter's Dream (m21_00) Workshop fire & ash MapSFX emitters (EV 12100300).
    if (apply_fire && have_sfx && packed_map == BbMoonPhase::Vma::PackedMapHuntersDream) {
        const bool fire_on = (dream_fire_mode == BbSettings::DreamFireOn) ||
                             (dream_fire_mode == BbSettings::DreamFireStoryDefault &&
                              QueryRealStoryDreamFire());
        for (const std::int32_t eid : BbMoonPhase::kDreamFireSfxIds) {
            const bool hit = fire_on ? create_map_sfx(nullptr, eid)
                                     : delete_map_sfx(nullptr, eid, 0);
            if (hit) {
                ++out.fire_toggled;
            }
        }
    }

    return out;
}

// Bloodborne's SSAO2 render path (VMA 0xe67c00) gates ScreenSpaceAO2_BilateralUpScale (ps_c45c51cb,
// full-res R8Unorm at [r13+0xc0]) on GPARAM flag [r13+0x1b8]. While Hunter's Dream sets 0x1b8=1,
// heavy PS4 maps such as Central Yharnam / Iosefka's Clinic (m24_01) set 0x1b8=0 and feed the raw
// unfiltered half-res 1280x720 AO buffer ([r13+0x68]) directly into deferred lighting (exposing
// half-res 2x2 blockiness and raw 4x4 Bayer dither on close-up faces). Since [r13+0xc0] is always
// allocated unconditionally at startup (0xe667e8), forcing [r13+0x1b8]=1 when AO == Enhanced gives
// every zone in the game full-res plane-aware 4x4 bilateral XeGTAO denoise (~0.04 ms @ 1440p).
std::atomic<u8*> g_xegtao_upscale_ptr{nullptr};
std::atomic<bool> g_xegtao_upscale_forced{false};
std::atomic<bool> g_xegtao_upscale_forced_189{false};
std::atomic<u8> g_xegtao_upscale_orig_1b8{0u};
std::atomic<u8> g_xegtao_upscale_orig_189{0u};
std::atomic<u32> g_xegtao_draw_log_state{0xFFFFFFFFu};
std::atomic<u32> g_xegtao_draw_log_count{0u};
std::atomic<u32> g_xegtao_get_log_state{0xFFFFFFFFu};
std::atomic<u32> g_xegtao_get_log_count{0u};

void PS4_SYSV_ABI XeGtaoBilateralUpscaleHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->r13 < 0x10000ull) {
        return;
    }
    auto* ssao = reinterpret_cast<u8*>(r->r13);
    const u64 full_rt = *reinterpret_cast<const u64*>(ssao + 0xc0);
    const u64 half_rt = *reinterpret_cast<const u64*>(ssao + 0x68);
    const u8 in_1b8 = ssao[0x1b8];
    const u8 in_189 = ssao[0x189];
    const int ao_mode = BbSettings::EffectiveAoMode();
    bool forced_now = false;
    if (full_rt >= 0x10000ull && half_rt >= 0x10000ull) {
        if (ao_mode >= 2) {
            if (!g_xegtao_upscale_forced.load(std::memory_order_relaxed) ||
                g_xegtao_upscale_ptr.load(std::memory_order_relaxed) != ssao || in_1b8 == 0u) {
                g_xegtao_upscale_orig_1b8.store(in_1b8, std::memory_order_relaxed);
                g_xegtao_upscale_ptr.store(ssao, std::memory_order_release);
                g_xegtao_upscale_forced.store(true, std::memory_order_release);
            }
            ssao[0x1b8] = 1u;
            forced_now = true;
        } else if (g_xegtao_upscale_forced.load(std::memory_order_relaxed) &&
                   g_xegtao_upscale_ptr.load(std::memory_order_relaxed) == ssao) {
            ssao[0x1b8] = g_xegtao_upscale_orig_1b8.load(std::memory_order_relaxed);
            if (g_xegtao_upscale_forced_189.exchange(false, std::memory_order_relaxed)) {
                ssao[0x189] = g_xegtao_upscale_orig_189.load(std::memory_order_relaxed);
            }
            g_xegtao_upscale_forced.store(false, std::memory_order_release);
        }
    }
    const u32 state_key = (u32(forced_now) << 2) | (u32(full_rt >= 0x10000ull) << 1) |
                          u32(ao_mode >= 2);
    if (g_xegtao_draw_log_state.exchange(state_key, std::memory_order_relaxed) != state_key &&
        g_xegtao_draw_log_count.fetch_add(1u, std::memory_order_relaxed) < 8u) {
        std::printf("[XeGTAO-Hook] 0xe68639 DrawSSAO2: ssao=%p in(1b8=%u,189=%u) -> out_1b8=%u "
                    "(ao_mode=%d full=0x%llx half=0x%llx)\n",
                    static_cast<void*>(ssao), u32(in_1b8), u32(in_189), u32(ssao[0x1b8]), ao_mode,
                    static_cast<unsigned long long>(full_rt),
                    static_cast<unsigned long long>(half_rt));
    }
}

void PS4_SYSV_ABI XeGtaoGetTextureHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rdi < 0x10000ull) {
        return;
    }
    auto* ssao = reinterpret_cast<u8*>(r->rdi);
    const u64 full_rt = *reinterpret_cast<const u64*>(ssao + 0xc0);
    const u64 half_rt = *reinterpret_cast<const u64*>(ssao + 0x68);
    const u8 in_1b8 = ssao[0x1b8];
    const u8 in_189 = ssao[0x189];
    const int ao_mode = BbSettings::EffectiveAoMode();
    const bool rendered_here = (g_xegtao_upscale_ptr.load(std::memory_order_acquire) == ssao);
    if (rendered_here && full_rt >= 0x10000ull) {
        if (ao_mode >= 2) {
            if (in_1b8 == 0u) {
                g_xegtao_upscale_orig_1b8.store(0u, std::memory_order_relaxed);
                g_xegtao_upscale_forced.store(true, std::memory_order_release);
                ssao[0x1b8] = 1u;
            }
            if (in_189 == 0u) {
                g_xegtao_upscale_orig_189.store(0u, std::memory_order_relaxed);
                g_xegtao_upscale_forced_189.store(true, std::memory_order_release);
                ssao[0x189] = 1u;
            }
        } else {
            if (g_xegtao_upscale_forced.exchange(false, std::memory_order_relaxed)) {
                ssao[0x1b8] = g_xegtao_upscale_orig_1b8.load(std::memory_order_relaxed);
            }
            if (g_xegtao_upscale_forced_189.exchange(false, std::memory_order_relaxed)) {
                ssao[0x189] = g_xegtao_upscale_orig_189.load(std::memory_order_relaxed);
            }
        }
    }
    const bool ret_full = (ssao[0x1b8] != 0u && ssao[0x189] != 0u);
    const u32 state_key =
        (u32(ret_full) << 2) | (u32(rendered_here) << 1) | u32(ao_mode >= 2);
    if (g_xegtao_get_log_state.exchange(state_key, std::memory_order_relaxed) != state_key &&
        g_xegtao_get_log_count.fetch_add(1u, std::memory_order_relaxed) < 8u) {
        std::printf("[XeGTAO-Hook] 0xe669a0 GetAOTexture: ssao=%p in(1b8=%u,189=%u) -> "
                    "out(1b8=%u,189=%u) returning %s (rt=0x%llx)\n",
                    static_cast<void*>(ssao), u32(in_1b8), u32(in_189), u32(ssao[0x1b8]),
                    u32(ssao[0x189]), ret_full ? "FULL-RES[0xc0]" : "HALF-RES[0x68]",
                    static_cast<unsigned long long>(ret_full ? full_rt : half_rt));
    }
}

bool InstallXeGtaoUpscaleHook() {
    // 0xe68639: cmp byte ptr [r13 + 0x1b8], 0 (right after ScreenSpaceAO2_WithNormal/ReProj call)
    constexpr std::array<u8, 8> draw_code{0x41, 0x80, 0xbd, 0xb8, 0x01, 0x00, 0x00, 0x00};
    // 0xe669a0: cmp byte ptr [rdi + 0x1b8], 0 (GetAOTexture: selects [rdi+0xc0] vs [rdi+0x68])
    constexpr std::array<u8, 7> get_code{0x80, 0xbf, 0xb8, 0x01, 0x00, 0x00, 0x00};
    const bool ok_draw = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0xe68639ull), draw_code, 0, XeGtaoBilateralUpscaleHook);
    const bool ok_get = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0xe669a0ull), get_code, 0, XeGtaoGetTextureHook);
    return ok_draw && ok_get;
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
    const bool has_rot = g_loc_has_rot.load(std::memory_order_relaxed);
    if (!has_pos && !has_cam) {
        return {};
    }
    char buf[160]{};
    if (has_pos && has_cam && has_rot) {
        std::snprintf(buf, sizeof(buf),
                      " | Pos=(%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f, rot=%.2f)",
                      g_loc_px.load(std::memory_order_relaxed),
                      g_loc_py.load(std::memory_order_relaxed),
                      g_loc_pz.load(std::memory_order_relaxed),
                      g_loc_cam_yaw_deg.load(std::memory_order_relaxed),
                      g_loc_cam_pitch_deg.load(std::memory_order_relaxed),
                      g_loc_char_rot_deg.load(std::memory_order_relaxed));
    } else if (has_pos && has_cam) {
        std::snprintf(buf, sizeof(buf), " | Pos=(%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f)",
                      g_loc_px.load(std::memory_order_relaxed),
                      g_loc_py.load(std::memory_order_relaxed),
                      g_loc_pz.load(std::memory_order_relaxed),
                      g_loc_cam_yaw_deg.load(std::memory_order_relaxed),
                      g_loc_cam_pitch_deg.load(std::memory_order_relaxed));
    } else if (has_pos) {
        std::snprintf(buf, sizeof(buf), " | Pos=(%.2f, %.2f, %.2f)",
                      g_loc_px.load(std::memory_order_relaxed),
                      g_loc_py.load(std::memory_order_relaxed),
                      g_loc_pz.load(std::memory_order_relaxed));
    } else {
        std::snprintf(buf, sizeof(buf), " | Cam=(yaw=%.2f, pitch=%+.2f)",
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

bool GetCurrentCameraAnglesDeg(float& out_yaw_deg, float& out_pitch_deg) noexcept {
    if (!g_loc_has_cam.load(std::memory_order_relaxed)) {
        return false;
    }
    const float y = g_loc_cam_yaw_deg.load(std::memory_order_relaxed);
    const float p = g_loc_cam_pitch_deg.load(std::memory_order_relaxed);
    if (!std::isfinite(y) || !std::isfinite(p)) {
        return false;
    }
    out_yaw_deg = y;
    out_pitch_deg = p;
    return true;
}

bool ComputeAdaptiveLightGrid(std::uint32_t& out_w, std::uint32_t& out_h) noexcept {
    return ComputeAdaptiveLightGridImpl(out_w, out_h);
}

void SnapCameraPivot() noexcept {
    g_pivot_snap_deadline_ms.store(SteadyNowMsLoc() + 500ull, std::memory_order_relaxed);
    g_pivot_snap_frames.store(4, std::memory_order_release);
}

void SnapCameraAnglesDeg(float yaw_deg, float pitch_deg) noexcept {
    if (!std::isfinite(yaw_deg) || !std::isfinite(pitch_deg)) {
        return;
    }
    const float wrapped_yaw = std::remainder(yaw_deg, 360.0f);
    const float clamped_pitch = std::clamp(pitch_deg, -89.0f, 89.0f);
    g_cam_snap_yaw_rad.store(wrapped_yaw * BbCameraFollow::kDegToRad, std::memory_order_relaxed);
    g_cam_snap_pitch_rad.store(clamped_pitch * BbCameraFollow::kDegToRad,
                               std::memory_order_relaxed);
    const u64 deadline = SteadyNowMsLoc() + 500ull;
    g_cam_snap_deadline_ms.store(deadline, std::memory_order_relaxed);
    g_pivot_snap_deadline_ms.store(deadline, std::memory_order_relaxed);
    // Hold for 4 follow-camera updates so teleport pivot/eye settle cleanly on exact angles.
    g_pivot_snap_frames.store(4, std::memory_order_release);
    g_cam_snap_frames.store(4, std::memory_order_release);
}

std::size_t GetPointLightInspectSnapshot(PointLightInspectEntry* out, std::size_t cap) noexcept {
    if (!out || cap == 0) {
        return 0;
    }
    std::lock_guard<std::mutex> lk(g_light_inspect_mutex);
    const std::size_t n = std::min(cap, g_light_inspect_count);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = g_light_inspect_snap[i];
    }
    return n;
}

bool ToggleMutedLightKey(std::uint64_t key) noexcept {
    if (key == 0ull) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_light_mute_mutex);
    for (std::size_t i = 0; i < g_light_mute_len; ++i) {
        if (g_light_mute_keys[i] == key) {
            g_light_mute_keys[i] = g_light_mute_keys[--g_light_mute_len];
            g_light_mute_count.store(g_light_mute_len, std::memory_order_release);
            g_light_mute_epoch.fetch_add(1ull, std::memory_order_release);
            return false;
        }
    }
    if (g_light_mute_len >= kMaxMutedLightKeys) {
        return false;
    }
    g_light_mute_keys[g_light_mute_len++] = key;
    g_light_mute_count.store(g_light_mute_len, std::memory_order_release);
    g_light_mute_epoch.fetch_add(1ull, std::memory_order_release);
    return true;
}

bool IsMutedLightKey(std::uint64_t key) noexcept {
    if (key == 0ull || g_light_mute_count.load(std::memory_order_acquire) == 0u) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_light_mute_mutex);
    for (std::size_t i = 0; i < g_light_mute_len; ++i) {
        if (g_light_mute_keys[i] == key) {
            return true;
        }
    }
    return false;
}

void ClearMutedLightKeys() noexcept {
    std::lock_guard<std::mutex> lk(g_light_mute_mutex);
    if (g_light_mute_len != 0u) {
        g_light_mute_len = 0u;
        g_light_mute_count.store(0u, std::memory_order_release);
        g_light_mute_epoch.fetch_add(1ull, std::memory_order_release);
    }
}

std::size_t GetMutedLightKeyCount() noexcept {
    return g_light_mute_count.load(std::memory_order_acquire);
}

std::uint64_t GetMutedLightKeysEpoch() noexcept {
    return g_light_mute_epoch.load(std::memory_order_acquire);
}

std::size_t SnapshotMutedLightKeys(std::uint64_t* out, std::size_t cap) noexcept {
    if (!out || cap == 0u || g_light_mute_count.load(std::memory_order_acquire) == 0u) {
        return 0u;
    }
    std::lock_guard<std::mutex> lk(g_light_mute_mutex);
    const std::size_t n = std::min(cap, g_light_mute_len);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = g_light_mute_keys[i];
    }
    return n;
}

void GetLocalShadowTimeSliceInfo(LocalShadowTimeSliceInfo& out) noexcept {
    for (int tries = 0; tries < 8; ++tries) {
        const u32 s0 = g_local_shadow_ts_box.seq.load(std::memory_order_acquire);
        if ((s0 & 1u) != 0u) {
            continue;
        }
        const LocalShadowTimeSliceInfo snap = g_local_shadow_ts_box.data;
        std::atomic_thread_fence(std::memory_order_acquire);
        const u32 s1 = g_local_shadow_ts_box.seq.load(std::memory_order_acquire);
        if (s0 == s1) {
            out = snap;
            return;
        }
    }
    out = {};
    out.stride = 1u;
}

std::uint64_t ConsumeLastClusteredLightSnapSeqOnThread() noexcept {
    g_clustered_captured_rbp = 0ull;
    const std::uint64_t seq = g_clustered_last_snap_seq;
    g_clustered_last_snap_seq = 0ull;
    return seq;
}

void PublishDynShadowHizQuery(const DynShadowHizQueryBatch& batch) noexcept {
    if (batch.count == 0u || batch.count > kDynShadowHizMaxLights) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_dyn_hiz_query_mutex);
    g_dyn_hiz_query_box = batch;
    g_dyn_hiz_query_pending.store(true, std::memory_order_release);
}

bool ConsumeDynShadowHizQuery(DynShadowHizQueryBatch& out) noexcept {
    if (!g_dyn_hiz_query_pending.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_dyn_hiz_query_mutex);
    if (!g_dyn_hiz_query_pending.load(std::memory_order_relaxed) ||
        g_dyn_hiz_query_box.count == 0u) {
        g_dyn_hiz_query_pending.store(false, std::memory_order_relaxed);
        return false;
    }
    out = g_dyn_hiz_query_box;
    g_dyn_hiz_query_pending.store(false, std::memory_order_release);
    return true;
}

void PublishDynShadowHizResult(const DynShadowHizResult& result) noexcept {
    if (result.count == 0u || result.count > kDynShadowHizMaxLights) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_dyn_hiz_result_mutex);
    if (result.query_gen >= g_dyn_hiz_result_box.query_gen) {
        g_dyn_hiz_result_box = result;
        g_dyn_hiz_result_valid.store(true, std::memory_order_release);
    }
}

bool ReadDynShadowHizResult(DynShadowHizResult& out) noexcept {
    if (!g_dyn_hiz_result_valid.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_dyn_hiz_result_mutex);
    if (!g_dyn_hiz_result_valid.load(std::memory_order_relaxed) ||
        g_dyn_hiz_result_box.count == 0u) {
        return false;
    }
    out = g_dyn_hiz_result_box;
    return true;
}

bool NeedsVisualMoonPhaseTick() noexcept {
    // Always tick while the visual hook is installed (~3 pointer reads/frame) so map entry,
    // loading transitions, and actual loaded phase stay tracked even while overrides are Default.
    return g_moon_phase_hook_installed.load(std::memory_order_acquire);
}

void TickVisualMoonPhaseOnGameThread() noexcept {
    static bool was_loading_or_menu = true;
    static std::uint32_t last_packed_map = 0xFFFFFFFFu;
    static int applied_gparam_phase = -1; // effective visual phase 0..3 currently loaded in map
    static int last_moon_mode = BbSettings::MoonPhaseStoryDefault;
    static int last_fire_mode = BbSettings::DreamFireStoryDefault;
    static bool tz_reload_waiting = false;
    static bool tz_reload_saw_busy = false;
    static int tz_reload_wait_frames = 0;
    static std::uint64_t tz_reload_hits_before = 0ull;
    static int post_load_apply_ticks = 0;
    static int periodic_apply_ticks = 0;

    if (!g_moon_phase_hook_installed.load(std::memory_order_acquire)) {
        return;
    }

    const int desired_moon = BbSettings::ClampMoonPhaseOverride(
        BbSettings::Get().moon_phase_override.load(std::memory_order_relaxed));
    const int desired_fire = BbSettings::ClampDreamFireOverride(
        BbSettings::Get().dream_fire_override.load(std::memory_order_relaxed));

    u8 now_loading = 0u;
    const bool have_now_loading =
        SafeReadMoon(ImageBase + BbMoonPhase::Vma::NowLoadingOpenFlag, now_loading);
    u64 menu_man = 0;
    std::uint32_t load_state = 0u;
    const bool have_load_state =
        SafeReadMoon(ImageBase + BbMoonPhase::Vma::MenuManPtr, menu_man) &&
        menu_man >= 0x10000ull &&
        SafeReadMoon(menu_man + BbMoonPhase::Vma::MenuManLoadingOff, load_state);
    const bool loading = BbMoonPhase::IsLoadingScreenActive(have_now_loading, now_loading,
                                                            have_load_state, load_state);

    u64 world_chr_man = 0;
    u64 local_player = 0;
    const bool in_world =
        !loading &&
        SafeReadMoon(ImageBase + BbMoonPhase::Vma::WorldChrManPtr, world_chr_man) &&
        world_chr_man >= 0x10000ull &&
        SafeReadMoon(world_chr_man + 0x60ull, local_player) && local_player >= 0x10000ull;

    if (!in_world) {
        // Keep hook synced to global moon_phase_override during loading screens (do not leak
        // m21_00's dream_fire_override onto the destination map during MapBlockLoader::Load).
        g_visual_hook_override_phase.store(
            (desired_moon >= BbSettings::MoonPhaseMorning &&
             desired_moon <= BbSettings::MoonPhaseBloodMoon)
                ? (desired_moon - 1)
                : -1,
            std::memory_order_release);
        was_loading_or_menu = true;
        tz_reload_waiting = false;
        tz_reload_saw_busy = false;
        tz_reload_wait_frames = 0;
        post_load_apply_ticks = 0;
        periodic_apply_ticks = 0;
        return;
    }

    u64 map_list = 0;
    if (!SafeReadMoon(ImageBase + BbMoonPhase::Vma::CurrentMapListPtr, map_list) ||
        map_list < 0x10000ull) {
        return;
    }
    const std::uint32_t packed_map = ReadCurrentPackedMapForMoon();
    if (packed_map == 0xFFFFFFFFu) {
        return;
    }

    u8 tz_busy = 0u;
    SafeReadMoon(map_list + BbMoonPhase::Vma::MapListTzBusyOff, tz_busy);

    const int desired_hook_phase =
        BbMoonPhase::ComputeDesiredGparamHookPhase(desired_moon, desired_fire, packed_map);
    const int real_story_phase = QueryRealStoryMoonPhase();
    const int eff_gparam_phase = (desired_hook_phase >= 0) ? desired_hook_phase : real_story_phase;
    const int eff_sky_phase =
        (desired_moon >= BbSettings::MoonPhaseMorning &&
         desired_moon <= BbSettings::MoonPhaseBloodMoon)
            ? (desired_moon - 1)
            : real_story_phase;
    const int eff_dream_sky_phase =
        (desired_moon >= BbSettings::MoonPhaseMorning &&
         desired_moon <= BbSettings::MoonPhaseBloodMoon)
            ? (desired_moon - 1)
            : (QueryRealStoryDreamEndgameSky() ? 3 : 0);

    const bool entered_or_changed_map = was_loading_or_menu || (packed_map != last_packed_map);
    if (entered_or_changed_map) {
        was_loading_or_menu = false;
        last_packed_map = packed_map;
        const int loaded_ov = g_moon_phase_last_loaded_phase.load(std::memory_order_relaxed);
        applied_gparam_phase = (loaded_ov >= 0 && loaded_ov <= 3) ? loaded_ov : real_story_phase;
        last_moon_mode = desired_moon;
        last_fire_mode = desired_fire;
        tz_reload_waiting = false;
        tz_reload_saw_busy = false;
        tz_reload_wait_frames = 0;
        const bool any_override =
            (desired_moon != BbSettings::MoonPhaseStoryDefault) ||
            (packed_map == BbMoonPhase::Vma::PackedMapHuntersDream &&
             desired_fire != BbSettings::DreamFireStoryDefault);
        post_load_apply_ticks = any_override ? 65 : 0;
        periodic_apply_ticks = 0;
        if (any_override && applied_gparam_phase == eff_gparam_phase) {
            const auto counts = ApplyVisualWorldOverrides(
                packed_map, eff_sky_phase, eff_dream_sky_phase, desired_fire,
                desired_moon != BbSettings::MoonPhaseStoryDefault,
                desired_fire != BbSettings::DreamFireStoryDefault);
            if (counts.sky_toggled > 0 || counts.obj_toggled > 0) {
                Vulkan::StaticMeshRegistry::RequestAllEntitiesResyncGlobal();
            }
            BbGoldenEngine::NoteDolStreamBurst(240u);
            std::fprintf(stderr,
                         "[bb-moon] Map enter: mode=%s dream_fire=%s eff_phase=%d map=0x%08x "
                         "hook_hits=%llu sky_toggled=%d obj_toggled=%d sfx_toggled=%d fire_toggled=%d\n",
                         BbSettings::MoonPhaseOverrideIniValue(desired_moon),
                         BbSettings::DreamFireOverrideIniValue(desired_fire), eff_gparam_phase,
                         packed_map,
                         static_cast<unsigned long long>(
                             g_moon_phase_hook_hits.load(std::memory_order_relaxed)),
                         counts.sky_toggled, counts.obj_toggled, counts.sfx_toggled,
                         counts.fire_toggled);
        }
    }

    if (tz_reload_waiting) {
        if (tz_busy != 0u) {
            tz_reload_saw_busy = true;
        }
        ++tz_reload_wait_frames;
        const bool finished = (tz_reload_saw_busy && tz_busy == 0u) ||
                              (!tz_reload_saw_busy && tz_reload_wait_frames >= 12) ||
                              tz_reload_wait_frames >= 180;
        if (finished) {
            const bool saw_busy = tz_reload_saw_busy;
            const int waited = tz_reload_wait_frames;
            const std::uint64_t hits_now = g_moon_phase_hook_hits.load(std::memory_order_relaxed);
            tz_reload_waiting = false;
            tz_reload_saw_busy = false;
            tz_reload_wait_frames = 0;
            const auto counts = ApplyVisualWorldOverrides(
                packed_map, eff_sky_phase, eff_dream_sky_phase, desired_fire, true,
                packed_map == BbMoonPhase::Vma::PackedMapHuntersDream);
            Vulkan::StaticMeshRegistry::RequestAllEntitiesResyncGlobal();
            BbGoldenEngine::NoteDolStreamBurst(240u);
            std::fprintf(stderr,
                         "[bb-moon] TimeZone reload done: mode=%s dream_fire=%s eff_phase=%d "
                         "map=0x%08x hook_hits=%llu (+%llu) tz_busy_seen=%d wait_frames=%d "
                         "sky_toggled=%d obj_toggled=%d sfx_toggled=%d fire_toggled=%d\n",
                         BbSettings::MoonPhaseOverrideIniValue(desired_moon),
                         BbSettings::DreamFireOverrideIniValue(desired_fire), eff_gparam_phase,
                         packed_map, static_cast<unsigned long long>(hits_now),
                         static_cast<unsigned long long>(hits_now - tz_reload_hits_before),
                         saw_busy ? 1 : 0, waited, counts.sky_toggled, counts.obj_toggled,
                         counts.sfx_toggled, counts.fire_toggled);
        }
    }

    const bool gparam_needs_reload = (eff_gparam_phase != applied_gparam_phase);
    const bool moon_changed = (desired_moon != last_moon_mode);
    const bool fire_changed = (desired_fire != last_fire_mode);

    if ((gparam_needs_reload || moon_changed || fire_changed) && !tz_reload_waiting &&
        tz_busy == 0u) {
        g_visual_hook_override_phase.store(desired_hook_phase, std::memory_order_release);
        const bool apply_sky = gparam_needs_reload || moon_changed;
        const bool apply_fire =
            (packed_map == BbMoonPhase::Vma::PackedMapHuntersDream) &&
            (fire_changed || gparam_needs_reload ||
             desired_fire != BbSettings::DreamFireStoryDefault);
        const auto counts = ApplyVisualWorldOverrides(packed_map, eff_sky_phase,
                                                      eff_dream_sky_phase, desired_fire, apply_sky,
                                                      apply_fire);
        if (counts.sky_toggled > 0 || counts.obj_toggled > 0) {
            Vulkan::StaticMeshRegistry::RequestAllEntitiesResyncGlobal();
        }
        const std::uint64_t hits_before = g_moon_phase_hook_hits.load(std::memory_order_relaxed);
        if (gparam_needs_reload) {
            const u8 req_one = 1u;
            SafeWriteMoon(map_list + BbMoonPhase::Vma::MapListTzRequestOff, req_one);
            tz_reload_waiting = true;
            tz_reload_saw_busy = false;
            tz_reload_wait_frames = 0;
            tz_reload_hits_before = hits_before;
            applied_gparam_phase = eff_gparam_phase;
        }
        last_moon_mode = desired_moon;
        last_fire_mode = desired_fire;
        std::fprintf(stderr,
                     "[bb-moon] Apply: mode=%s dream_fire=%s eff_phase=%d (tz_req=%d) map=0x%08x "
                     "hook_hits=%llu sky_toggled=%d obj_toggled=%d sfx_toggled=%d fire_toggled=%d "
                     "(story flags untouched)\n",
                     BbSettings::MoonPhaseOverrideIniValue(desired_moon),
                     BbSettings::DreamFireOverrideIniValue(desired_fire), eff_gparam_phase,
                     gparam_needs_reload ? 1 : 0, packed_map,
                     static_cast<unsigned long long>(hits_before), counts.sky_toggled,
                     counts.obj_toggled, counts.sfx_toggled, counts.fire_toggled);
    }

    const bool any_active_override =
        (desired_moon != BbSettings::MoonPhaseStoryDefault) ||
        (packed_map == BbMoonPhase::Vma::PackedMapHuntersDream &&
         desired_fire != BbSettings::DreamFireStoryDefault);

    if (post_load_apply_ticks > 0) {
        --post_load_apply_ticks;
        if (any_active_override &&
            (post_load_apply_ticks == 63 || post_load_apply_ticks == 45 ||
             post_load_apply_ticks == 0)) {
            const auto counts = ApplyVisualWorldOverrides(
                packed_map, eff_sky_phase, eff_dream_sky_phase, desired_fire,
                desired_moon != BbSettings::MoonPhaseStoryDefault,
                desired_fire != BbSettings::DreamFireStoryDefault);
            if (counts.sky_toggled > 0 || counts.obj_toggled > 0) {
                Vulkan::StaticMeshRegistry::RequestAllEntitiesResyncGlobal();
            }
            BbGoldenEngine::NoteDolStreamBurst(240u);
            periodic_apply_ticks = 0;
        }
    } else if (any_active_override && !tz_reload_waiting) {
        // Re-apply idempotently every ~120 ticks (~1-2 s) so seamlessly streamed adjacent map
        // blocks (e.g. Tomb of Oedon -> Cathedral Ward -> Hemwick / Old Yharnam) also pick up
        // the visual skybox, sky objects, and lightshaft SFX right after map-init EMEVD runs.
        if (++periodic_apply_ticks >= 120) {
            periodic_apply_ticks = 0;
            (void)ApplyVisualWorldOverrides(
                packed_map, eff_sky_phase, eff_dream_sky_phase, desired_fire,
                desired_moon != BbSettings::MoonPhaseStoryDefault,
                desired_fire != BbSettings::DreamFireStoryDefault);
        }
    } else {
        periodic_apply_ticks = 0;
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

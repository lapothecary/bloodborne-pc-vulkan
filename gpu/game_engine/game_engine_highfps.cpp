// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine — High-FPS Parity & Fast Memcpy Pack (D1)
// File: gpu/game_engine/game_engine_highfps.cpp
// ============================================================================

#include "game_engine/game_engine_highfps.h"

#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <emmintrin.h>

#include "bbport_frame_rate.h"
#include "game_engine/game_engine_registry.h"
#include "shim/bbport_cheats.h"

extern "C" void runtime_memory_note_write(std::uintptr_t address, std::uint64_t size);

namespace BbGameEngine {
namespace {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using s32 = std::int32_t;
using u64 = std::uint64_t;
using s64 = std::int64_t;

bool EnvEnabledDefaultOn(const char* name) noexcept {
    const char* env = std::getenv(name);
    return !(env && env[0] == '0' && env[1] == '\0');
}

bool BlinkHoldEnabled() noexcept {
    static const bool enabled = EnvEnabledDefaultOn("BB_BLINK_HOLD");
    return enabled;
}

bool RagdollStepEnabled() noexcept {
    static const bool enabled = EnvEnabledDefaultOn("BB_RAGDOLL_STEP");
    return enabled;
}

bool ReplayStepEnabled() noexcept {
    static const bool enabled = EnvEnabledDefaultOn("BB_REPLAY_STEP");
    return enabled;
}

bool ChrSyncStepEnabled() noexcept {
    static const bool enabled = EnvEnabledDefaultOn("BB_CHR_SYNC_STEP");
    return enabled;
}

bool SfxHighFpsFixEnabled() noexcept {
    static const bool enabled = EnvEnabledDefaultOn("BB_SFX_HIGHFPS_FIX");
    return enabled;
}

bool FastMemcpyEnabled() noexcept {
    static const bool enabled = EnvEnabledDefaultOn("BB_FAST_MEMCPY");
    return enabled;
}

bool SnappyMenuCloseEnabled() noexcept {
    static const bool enabled = EnvEnabledDefaultOn("BB_SNAPPY_MENU_CLOSE");
    return enabled;
}

template <typename T>
inline T LoadMem(std::uintptr_t addr) noexcept {
    T val{};
    std::memcpy(&val, reinterpret_cast<const void*>(addr), sizeof(T));
    return val;
}

template <typename T>
inline void StoreMem(std::uintptr_t addr, T val) noexcept {
    std::memcpy(reinterpret_cast<void*>(addr), &val, sizeof(T));
}

// Guest VMAs (PS4 eboot relative offsets, verified against out/boot.bin).
constexpr u64 kVmaGxBlinkUpdate = 0x00ea25f0ULL;
constexpr u64 kVmaRagdollDrive = 0x006e4600ULL;
constexpr u64 kVmaRagdollKeyFrameStep = 0x006e9b90ULL;
constexpr u64 kVmaReplayManipUpdate = 0x0152c390ULL;
constexpr u64 kVmaReplayManipVtable = 0x053707d0ULL;
constexpr u64 kVmaChrSyncUpdate = 0x01529470ULL;
constexpr u64 kVmaSprjSfxSingleton = 0x05540370ULL;
constexpr u64 kVmaSfxPrerollContext = 0x052dbd80ULL;
constexpr u64 kVmaSfxWobbleA = 0x02a89d10ULL;
constexpr u64 kVmaSfxWobbleABase = 0x02a866f0ULL;
constexpr u64 kVmaSfxWobbleB = 0x02a8e430ULL;
constexpr u64 kVmaSfxWobbleBBase = 0x02a8bfd0ULL;
constexpr u64 kVmaSfxWobbleFollow = 0x02a896f0ULL;
constexpr u64 kVmaSfxLightUpdate = 0x00f1e660ULL;
constexpr u64 kVmaSfxWindReceivers = 0x023174e0ULL;
constexpr u64 kVmaSfxGxRecordUpdate = 0x028bcf50ULL;
constexpr u64 kVmaGxTypeRibbon = 0x052e3620ULL;
constexpr u64 kVmaGxTypeStandard = 0x052eb1d0ULL;
constexpr u64 kVmaGxTypeSpark = 0x052eb120ULL;
constexpr u64 kVmaGuestMemcpy = 0x0261a1b0ULL;
constexpr u64 kVmaMenuStillFading = 0x01ad7580ULL;
constexpr u64 kVmaLoadingScreenVtable = 0x0539c460ULL;

constexpr u32 kThirtiethBits = 0x3d088889u; // float(1.0f / 30.0f)
constexpr std::size_t kRibbonDefinitionBytes = 0x12cu;
constexpr u64 kSfxManagerOff = 0x70ULL;
constexpr u64 kTypeSimulationOff = 0x6b0ULL;

inline bool IsSfxStillFrame() noexcept {
    if (BbCheats::IsWorldFreezeAbLive()) [[unlikely]] {
        return true;
    }
    const std::uintptr_t sfx = LoadMem<std::uintptr_t>(ResolveVma(kVmaSprjSfxSingleton));
    return sfx != 0 && LoadMem<u32>(sfx + 0x8cu) != 0u;
}

inline bool IsSfxBetweenTicks30() noexcept {
    return BbFrameRate::BetweenTicks30() && !IsSfxStillFrame();
}

inline bool Same16(std::uintptr_t a, std::uintptr_t b) noexcept {
    return LoadMem<u64>(a) == LoadMem<u64>(b) && LoadMem<u64>(a + 8u) == LoadMem<u64>(b + 8u);
}

inline void Scaled4(std::uintptr_t to, std::uintptr_t from, float frames) noexcept {
    for (std::uintptr_t k = 0; k < 16u; k += 4u) {
        StoreMem<float>(to + k, LoadMem<float>(from + k) * frames);
    }
}

inline float AddSs(float x, float y) noexcept {
    return _mm_cvtss_f32(_mm_add_ss(_mm_set_ss(x), _mm_set_ss(y)));
}

// ============================================================================
// StandardParticle & Spark 30 Hz emission-cap window (zero host TLS)
// ============================================================================
struct alignas(64) EmitSlot {
    std::atomic<u64> sim{0};
    std::atomic<u32> touched{0};
    std::atomic<u32> busy{0};
    double time = 0.0;
    float total = 0.0f;
    s64 window = -1;
    s32 counts = 0;
    s32 emitted = 0;
    s32 cap = 0;
    s32 events = 0;
    u32 interval = 0;
    u32 rolled = 0;
    u8 open = 0;
    u8 capped = 0;
    u8 counted = 0;
    u8 ended = 0;
    u8 drew = 0;
};

constexpr std::size_t kEmitSlots = 4096u;
EmitSlot g_emit_slots[kEmitSlots];

EmitSlot* AcquireEmitSlot(u64 sim) noexcept {
    const u32 now = static_cast<u32>(BbFrameRate::FrameSeq());
    std::size_t h =
        static_cast<std::size_t>(((sim >> 4) * 0x9E3779B97F4A7C15ULL) >> 52) & (kEmitSlots - 1u);
    for (int k = 0; k < 8; ++k, h = (h + 1u) & (kEmitSlots - 1u)) {
        EmitSlot& s = g_emit_slots[h];
        const u64 owner = s.sim.load(std::memory_order_relaxed);
        if (owner != sim && owner != 0 && (now - s.touched.load(std::memory_order_relaxed)) < 32u) {
            continue;
        }
        if (s.busy.exchange(1u, std::memory_order_acquire) != 0u) {
            continue;
        }
        const u64 o = s.sim.load(std::memory_order_relaxed);
        if (o != sim) {
            if (o != 0 && (now - s.touched.load(std::memory_order_relaxed)) < 32u) {
                s.busy.store(0u, std::memory_order_release);
                continue;
            }
            s.sim.store(sim, std::memory_order_relaxed);
            s.open = 0;
            s.window = -1;
        }
        s.touched.store(now, std::memory_order_relaxed);
        return &s;
    }
    return nullptr;
}

inline s32 ComputeEmissionCap(std::uintptr_t sim) noexcept {
    const s32 hi = LoadMem<s32>(sim + 0x25e4u);
    const u32 sum = static_cast<u32>(LoadMem<s32>(sim + 0x29c4u)) +
                    static_cast<u32>(LoadMem<s32>(sim + 0x25dcu)) +
                    static_cast<u32>(hi >= 0 ? hi : 0);
    const float a = LoadMem<float>(sim + 0x29a8u);
    const float b = LoadMem<float>(sim + 0x29acu);
    const float f = (a > b) ? a : b;
    double factor = 1.0;
    if (!(1.0f > f)) {
        factor = static_cast<double>(f > 50.0f ? 50.0f : f);
    }
    double x = static_cast<double>(static_cast<s32>(sum));
    x = x + x;
    const s32 r = _mm_cvttsd_si32(_mm_set_sd(x * factor));
    if (r < 4) {
        return 20;
    }
    const s32 limit = LoadMem<s32>(sim + 0x2890u);
    return (r > limit ? limit : r) + 16;
}

inline s32 ComputeEmissionOf(s32 total, float mult, s32 cap) noexcept {
    const s32 e = _mm_cvttss_si32(_mm_set_ss(static_cast<float>(total) * mult));
    return e < 0 ? 0 : (e > cap ? cap : e);
}

using GxRecordFn = void(PS4_SYSV_ABI*)(void*, void*);

bool RunEmissionWindowCall(GxRecordFn game, void* record_ptr, void* item_ptr,
                           std::uintptr_t type) noexcept {
    if (BbCheats::IsWorldFreezeAbLive()) [[unlikely]] {
        return false;
    }
    const std::uintptr_t sfx = LoadMem<std::uintptr_t>(ResolveVma(kVmaSprjSfxSingleton));
    if (sfx == 0 || LoadMem<u32>(sfx + 0x8cu) != 0u) {
        return false;
    }
    const float frame = BbFrameRate::LiveDt();
    if (!(frame > 0.0f && frame < (1.0f / 30.0f) - 1e-5f)) {
        return false;
    }
    const std::uintptr_t manager = LoadMem<std::uintptr_t>(sfx + kSfxManagerOff);
    const std::uintptr_t record = reinterpret_cast<std::uintptr_t>(record_ptr);
    const std::uintptr_t item = reinterpret_cast<std::uintptr_t>(item_ptr);
    const std::uintptr_t node = LoadMem<std::uintptr_t>(record + 0x10u);
    const std::uintptr_t instance = node ? LoadMem<std::uintptr_t>(node + 0x58u) : 0u;
    if (manager == 0 || instance == 0 || LoadMem<u8>(manager + 0x5ceu) != 0u) {
        return false;
    }
    const float time_scale = LoadMem<float>(manager + 0x5d8u);
    const float scale = LoadMem<float>(instance + 8u);
    const float step = LoadMem<float>(item + 0x60u);
    if (!(step > 0.0f)) {
        return false;
    }
    const float expected_step = frame * time_scale * scale;
    const float diff = step - expected_step;
    if (!(expected_step > 0.0f) || (diff > expected_step * 0.05f) ||
        (diff < -expected_step * 0.05f)) {
        return false;
    }
    const float whole = (1.0f / 30.0f) * time_scale * scale;
    if (!(whole > 0.0f)) {
        return false;
    }
    const std::uintptr_t sim = type + kTypeSimulationOff;
    EmitSlot* slot = AcquireEmitSlot(static_cast<u64>(sim));
    if (!slot) {
        return false;
    }

    const float own_time = LoadMem<float>(sim + 0x387cu);
    const bool begun = !slot->open || own_time < slot->total;
    if (begun) {
        slot->time = 0.0;
    }
    const double time_end = slot->time + static_cast<double>(step);
    const double at = time_end / static_cast<double>(whole) - 1e-4;
    const s64 window = at > 0.0 ? static_cast<s64>(at) : 0;
    const double to_end = static_cast<double>(window + 1) * static_cast<double>(whole) - slot->time;
    slot->time = time_end;

    if (begun || slot->window != window) {
        if (!begun && slot->drew) {
            StoreMem<u32>(sim + 0x3888u, slot->rolled);
        }
        slot->open = 1;
        slot->window = window;
        slot->counts = 0;
        slot->emitted = 0;
        slot->cap = 0;
        slot->capped = 0;
        slot->counted = 0;
        slot->ended = 0;
        slot->drew = 0;
        slot->events = LoadMem<s32>(sim + 0x3884u);
        slot->interval = LoadMem<u32>(sim + 0x3888u);
    }

    if (slot->capped || slot->ended) {
        const u8 on = LoadMem<u8>(sim + 0x3872u);
        StoreMem<u8>(sim + 0x3872u, 0u);
        game(record_ptr, item_ptr);
        const bool ended =
            slot->ended ||
            (LoadMem<u32>(sim + 0x253cu) == 0u &&
             !(LoadMem<float>(sim + 0x387cu) < LoadMem<float>(sim + 0x2540u)));
        StoreMem<u8>(sim + 0x3872u, ended ? 0u : on);
        if (slot->capped) {
            StoreMem<float>(sim + 0x3880u, 0.0f);
        }
        slot->total = LoadMem<float>(sim + 0x387cu);
        slot->busy.store(0u, std::memory_order_release);
        return true;
    }

    const float mult = LoadMem<float>(sim + 0x3940u);
    const s32 limit = LoadMem<s32>(sim + 0x2890u);
    const s32 addend = LoadMem<s32>(sim + 0x29c4u);
    const bool later = slot->counted != 0;
    s32 left = 0;

    std::uintptr_t max_at[2] = {0x2620u, 0x2620u};
    s32 max_was[2] = {0, 0};
    const u8 mode = LoadMem<u8>(sim + 0x3860u) ? LoadMem<u8>(sim + 0x3811u) : 0u;
    if (mode == 1u) max_at[1] = 0x2cb0u;
    if (mode == 2u) max_at[1] = 0x3340u;

    StoreMem<float>(sim + 0x3940u, 1.0f);
    if (slot->drew) {
        StoreMem<u32>(sim + 0x3888u, slot->interval);
    }
    if (later) {
        left = slot->cap - slot->counts;
        StoreMem<s32>(sim + 0x29c4u, 0x800000);
        StoreMem<s32>(sim + 0x2890u, left - 16);
        if (slot->counted == 2u) {
            for (int i = 0; i < 2; ++i) {
                max_was[i] = LoadMem<s32>(sim + max_at[i]);
                StoreMem<s32>(sim + max_at[i], 0x7fffffff);
            }
        }
    }

    const u32 timer = LoadMem<u32>(sim + 0x3880u);
    const u32 events = LoadMem<u32>(sim + 0x3884u);
    const u32 interval = LoadMem<u32>(sim + 0x3888u);
    game(record_ptr, item_ptr);
    const s32 n = LoadMem<s32>(sim + 0x3878u);
    StoreMem<float>(sim + 0x3940u, mult);

    if (LoadMem<u32>(sim + 0x3884u) != events) {
        slot->drew = 1;
        slot->rolled = LoadMem<u32>(sim + 0x3888u);
    }
    if (later) {
        StoreMem<s32>(sim + 0x29c4u, addend);
        StoreMem<s32>(sim + 0x2890u, limit);
        if (slot->counted == 2u) {
            for (int i = 1; i >= 0; --i) {
                StoreMem<s32>(sim + max_at[i], max_was[i]);
            }
        }
    } else {
        left = slot->cap = ComputeEmissionCap(sim);
        const bool limits = LoadMem<u32>(sim + 0x253cu) == 0u;
        const float end = static_cast<float>(static_cast<double>(own_time) + to_end);
        if (limits && !(end < LoadMem<float>(sim + 0x2540u))) {
            StoreMem<u32>(sim + 0x3880u,
                          std::bit_cast<u32>(AddSs(std::bit_cast<float>(timer), step)));
            StoreMem<u32>(sim + 0x3884u, events);
            StoreMem<u32>(sim + 0x3888u, interval);
            StoreMem<s32>(sim + 0x3878u, 0);
            StoreMem<u8>(sim + 0x3872u, 0u);
            slot->ended = 1;
            slot->drew = 0;
            slot->total = LoadMem<float>(sim + 0x387cu);
            slot->busy.store(0u, std::memory_order_release);
            return true;
        }
        slot->counted =
            (limits && LoadMem<u32>(sim + 0x261cu) == 1u &&
             LoadMem<s32>(sim + 0x2620u) > slot->events)
                ? 2u
                : 1u;
    }

    slot->total = LoadMem<float>(sim + 0x387cu);
    const s32 total = slot->counts + n;
    const s32 want = ComputeEmissionOf(total, mult, slot->cap);
    const s32 emit = want > slot->emitted ? (want - slot->emitted) : 0;
    StoreMem<s32>(sim + 0x3878u, emit);
    slot->counts = total;
    slot->emitted += emit;
    if (n > 0 && n >= left) {
        slot->capped = 1;
    }
    slot->busy.store(0u, std::memory_order_release);
    return true;
}

template <std::uint64_t Vma, typename Fn>
[[gnu::always_inline]] inline Fn CachedOrigTrampoline() noexcept {
    static std::atomic<void*> cached{nullptr};
    void* fn = cached.load(std::memory_order_acquire);
    if (!fn) [[unlikely]] {
        fn = GetOriginalTrampolineByVma(Vma);
        if (fn) {
            cached.store(fn, std::memory_order_release);
        }
    }
    return reinterpret_cast<Fn>(fn);
}

} // namespace

// ============================================================================
// M4-2: GX Torch / Brazier / Candle 30 Hz Blink Hold (`0x00ea25f0`)
// ============================================================================
void PS4_SYSV_ABI GameEngine_GxBlink_Update(void* blink_ptr, float step) noexcept {
    if (BbCheats::IsWorldFreezeAbLive()) [[unlikely]] {
        return;
    }
    using BlinkFn = void(PS4_SYSV_ABI*)(void*, float);
    auto orig = CachedOrigTrampoline<kVmaGxBlinkUpdate, BlinkFn>();
    if (!orig) {
        return;
    }
    if (!BlinkHoldEnabled() || !blink_ptr || !BbFrameRate::BetweenTicks30()) {
        orig(blink_ptr, step);
        return;
    }
    const auto blink = reinterpret_cast<std::uintptr_t>(blink_ptr);
    if (LoadMem<float>(blink + 0x14u) == 0.0f && LoadMem<float>(blink + 0x18u) == 0.0f) {
        orig(blink_ptr, step);
        return;
    }
    const float length = LoadMem<float>(blink + 0x24u);
    const float time = LoadMem<float>(blink + 0x28u);
    if (!(time > length)) {
        orig(blink_ptr, step);
        return;
    }
    alignas(16) u8 copy[0x30];
    std::memcpy(copy, blink_ptr, sizeof(copy));
    orig(copy, 0.0f);
    StoreMem<float>(blink + 0x2cu, LoadMem<float>(reinterpret_cast<std::uintptr_t>(copy) + 0x2cu));
    StoreMem<float>(blink + 0x28u, time + step);
}

// ============================================================================
// M5-2: Havok Ragdoll Keyframe Controller Drive (`0x006e4600`)
// ============================================================================
void PS4_SYSV_ABI GameEngine_Ragdoll_Drive(void* self_ptr) noexcept {
    using DriveFn = void(PS4_SYSV_ABI*)(void*);
    if (!self_ptr || !RagdollStepEnabled()) {
        if (auto orig = CachedOrigTrampoline<kVmaRagdollDrive, DriveFn>()) {
            orig(self_ptr);
        }
        return;
    }
    const auto self = reinterpret_cast<std::uintptr_t>(self_ptr);
    if (LoadMem<float>(self + 0x18u) <= 0.0f) {
        return;
    }
    const std::uintptr_t bodies_obj = LoadMem<std::uintptr_t>(self + 0x50u);
    if (bodies_obj == 0 || LoadMem<u64>(bodies_obj + 0x18u) == 0u) {
        return;
    }
    const float step = LoadMem<float>(self + 0x60u);
    if (step <= 0.0f) {
        return;
    }
    StoreMem<u64>(self + 0xb0u, LoadMem<u64>(self + 0x20u));
    StoreMem<u64>(self + 0x70u, LoadMem<u64>(self + 0x30u));

    using KeyFrameStepFn = u64(PS4_SYSV_ABI*)(std::uintptr_t, std::uintptr_t, u64, u64);
    auto key_frame_step = ResolveFn<KeyFrameStepFn>(kVmaRagdollKeyFrameStep);
    const u64 palette = LoadMem<u64>(self + 0x40u);
    const u64 indices = LoadMem<u64>(self + 0xd0u);

    float drive_dt = step;
    if (std::bit_cast<u32>(step) == kThirtiethBits && BbFrameRate::Unlocked()) {
        const float live_dt = BbFrameRate::LiveDt();
        if (live_dt > 0.0005f && live_dt < 0.25f) {
            drive_dt = live_dt;
        }
    }
    if (std::bit_cast<u32>(drive_dt) == std::bit_cast<u32>(step)) {
        key_frame_step(self + 0x80u, self + 0x50u, palette, indices);
        return;
    }
    StoreMem<float>(self + 0x60u, drive_dt);
    key_frame_step(self + 0x80u, self + 0x50u, palette, indices);
    StoreMem<float>(self + 0x60u, step);
}

// ============================================================================
// M5-3a: Bloodstain / Ghost ReplayManipulator (`0x0152c390`)
// ============================================================================
std::uint64_t PS4_SYSV_ABI GameEngine_ReplayManipulator_Update(void* self_ptr, void* chr,
                                                               float step) noexcept {
    using ReplayFn = u64(PS4_SYSV_ABI*)(void*, void*, float);
    auto orig = CachedOrigTrampoline<kVmaReplayManipUpdate, ReplayFn>();
    if (!orig) {
        return 0u;
    }
    if (!ReplayStepEnabled() || !self_ptr || !BbFrameRate::Unlocked()) {
        return orig(self_ptr, chr, step);
    }
    const auto self = reinterpret_cast<std::uintptr_t>(self_ptr);
    if (LoadMem<u64>(self) != ResolveVma(kVmaReplayManipVtable)) {
        return orig(self_ptr, chr, step);
    }
    const std::uintptr_t recording = LoadMem<std::uintptr_t>(self + 0xf0u);
    const bool plays = recording != 0 && LoadMem<s32>(recording + 0x90u) > 0;
    const s32 countdown = LoadMem<s32>(self + 0xf8u);
    const bool hold = BbFrameRate::BetweenTicks30() && countdown > 0;
    if (hold) {
        StoreMem<s32>(self + 0xf8u, 2);
    }
    const u64 result = orig(self_ptr, chr, step);
    if (hold) {
        StoreMem<s32>(self + 0xf8u, countdown);
    }
    const float frames = BbFrameRate::CurrentFramesPer30();
    if (!plays || frames == 1.0f) {
        return result;
    }
    if (Same16(self + 0x70u, self + 0xd0u)) {
        Scaled4(self + 0x70u, self + 0xd0u, frames);
    }
    Scaled4(self + 0x20u, self + 0xe0u, frames);
    return result;
}

// ============================================================================
// M5-3b: Local Player ChrSync Packet Cadence (`0x01529470`)
// ============================================================================
std::uint64_t PS4_SYSV_ABI GameEngine_ChrSync_Update(void* self_ptr, void* chr) noexcept {
    using SyncFn = u64(PS4_SYSV_ABI*)(void*, void*);
    auto orig = CachedOrigTrampoline<kVmaChrSyncUpdate, SyncFn>();
    if (!orig) {
        return 0u;
    }
    if (!ChrSyncStepEnabled() || !self_ptr || !BbFrameRate::BetweenTicks30()) {
        return orig(self_ptr, chr);
    }
    const auto self = reinterpret_cast<std::uintptr_t>(self_ptr);
    const s32 countdown = LoadMem<s32>(self + 0xc8u);
    StoreMem<s32>(self + 0xc8u, 2);
    const u64 result = orig(self_ptr, chr);
    StoreMem<s32>(self + 0xc8u, countdown);
    return result;
}

// ============================================================================
// M5-4: High-FPS SFX Wobble, FFX Light Flicker, Wind Settle & GX Record Update
// ============================================================================
void PS4_SYSV_ABI GameEngine_SfxWobbleA_Update(void* motion, void* node, const float* step,
                                               void* local) noexcept {
    using MotionFn = void(PS4_SYSV_ABI*)(void*, void*, const float*, void*);
    if (!SfxHighFpsFixEnabled() || !IsSfxBetweenTicks30()) {
        if (auto orig = CachedOrigTrampoline<kVmaSfxWobbleA, MotionFn>()) {
            orig(motion, node, step, local);
        }
        return;
    }
    ResolveFn<MotionFn>(kVmaSfxWobbleABase)(motion, node, step, local);
}

void PS4_SYSV_ABI GameEngine_SfxWobbleB_Update(void* motion, void* node, const float* step,
                                               void* local) noexcept {
    using MotionFn = void(PS4_SYSV_ABI*)(void*, void*, const float*, void*);
    if (!SfxHighFpsFixEnabled() || !IsSfxBetweenTicks30()) {
        if (auto orig = CachedOrigTrampoline<kVmaSfxWobbleB, MotionFn>()) {
            orig(motion, node, step, local);
        }
        return;
    }
    ResolveFn<MotionFn>(kVmaSfxWobbleBBase)(motion, node, step, local);
}

void PS4_SYSV_ABI GameEngine_SfxWobbleFollow_Update(void* motion_ptr, void* node, const float* step,
                                                    void* local) noexcept {
    using MotionFn = void(PS4_SYSV_ABI*)(void*, void*, const float*, void*);
    auto orig = CachedOrigTrampoline<kVmaSfxWobbleFollow, MotionFn>();
    if (!orig) {
        return;
    }
    if (!SfxHighFpsFixEnabled() || !motion_ptr || !IsSfxBetweenTicks30()) {
        orig(motion_ptr, node, step, local);
        return;
    }
    // Keep smooth per-frame parent following while holding the counted RNG re-roll to 30 Hz.
    const auto motion = reinterpret_cast<std::uintptr_t>(motion_ptr);
    const u32 count = LoadMem<u32>(motion + 0x6cu);
    const u32 period = LoadMem<u32>(motion + 0x68u);
    StoreMem<u32>(motion + 0x68u, 0xffffffffu);
    orig(motion_ptr, node, step, local);
    StoreMem<u32>(motion + 0x68u, period);
    StoreMem<u32>(motion + 0x6cu, count);
}

void PS4_SYSV_ABI GameEngine_SfxLight_Update(void* module_ptr, void* params,
                                             void* context_ptr) noexcept {
    using LightFn = void(PS4_SYSV_ABI*)(void*, void*, void*);
    auto orig = CachedOrigTrampoline<kVmaSfxLightUpdate, LightFn>();
    if (!orig) {
        return;
    }
    if (!SfxHighFpsFixEnabled() || !module_ptr || !IsSfxBetweenTicks30()) {
        orig(module_ptr, params, context_ptr);
        return;
    }
    if (context_ptr &&
        LoadMem<u64>(reinterpret_cast<std::uintptr_t>(context_ptr)) ==
            ResolveVma(kVmaSfxPrerollContext)) {
        orig(module_ptr, params, context_ptr);
        return;
    }
    // Update GX light curves smoothly at frame time, holding the counted flicker phase & blend.
    const auto module = reinterpret_cast<std::uintptr_t>(module_ptr);
    const u32 rate = LoadMem<u32>(module + 0x80u);
    const u32 phase = LoadMem<u32>(module + 0x30u);
    const u32 mode = LoadMem<u32>(module + 0x38u);
    const u32 colour_mode = LoadMem<u32>(module + 0x3cu);
    StoreMem<float>(module + 0x80u, 0.0f);
    if (mode == 2u) {
        StoreMem<u32>(module + 0x38u, 1u);
    }
    if (colour_mode == 2u) {
        StoreMem<u32>(module + 0x3cu, 1u);
    }
    orig(module_ptr, params, context_ptr);
    StoreMem<u32>(module + 0x80u, rate);
    StoreMem<u32>(module + 0x38u, mode);
    StoreMem<u32>(module + 0x3cu, colour_mode);
    StoreMem<u32>(module + 0x30u, phase);
}

void PS4_SYSV_ABI GameEngine_SfxWindReceivers_Update(void* system_ptr, float step) noexcept {
    using WindFn = void(PS4_SYSV_ABI*)(void*, float);
    auto orig = CachedOrigTrampoline<kVmaSfxWindReceivers, WindFn>();
    if (!orig) {
        return;
    }
    if (!SfxHighFpsFixEnabled() || !system_ptr || !IsSfxBetweenTicks30()) {
        orig(system_ptr, step);
        return;
    }
    const auto system = reinterpret_cast<std::uintptr_t>(system_ptr);
    const u8 on = LoadMem<u8>(system + 0x4du);
    const u32 left = LoadMem<u32>(system + 0x50u);
    orig(system_ptr, step);
    StoreMem<u8>(system + 0x4du, on);
    StoreMem<u32>(system + 0x50u, left);
}

void PS4_SYSV_ABI GameEngine_SfxGxRecord_Update(void* record_ptr, void* item_ptr) noexcept {
    auto orig = CachedOrigTrampoline<kVmaSfxGxRecordUpdate, GxRecordFn>();
    if (!orig) {
        return;
    }
    if (!SfxHighFpsFixEnabled() || !record_ptr || !item_ptr || !BbFrameRate::Unlocked()) {
        orig(record_ptr, item_ptr);
        return;
    }
    const auto record = reinterpret_cast<std::uintptr_t>(record_ptr);
    const auto item = reinterpret_cast<std::uintptr_t>(item_ptr);
    const std::uintptr_t type = LoadMem<std::uintptr_t>(record + 8u);
    if (type == 0) {
        orig(record_ptr, item_ptr);
        return;
    }
    const u64 vtbl = LoadMem<u64>(type);
    // FFX Ribbon: keep head tracking the emitter smoothly every frame while holding counted point
    // insertion and smoothing to 30 Hz (prevents 60-insert history buffer overflow at 120-240 FPS).
    if (vtbl == ResolveVma(kVmaGxTypeRibbon)) {
        if (IsSfxBetweenTicks30() && LoadMem<float>(item + 0x60u) > 0.0f) {
            const std::uintptr_t def = LoadMem<std::uintptr_t>(type + 8u);
            if (def != 0) {
                alignas(16) u8 copy[0x130];
                std::memcpy(copy, reinterpret_cast<const void*>(def), kRibbonDefinitionBytes);
                const auto at = reinterpret_cast<std::uintptr_t>(copy);
                StoreMem<u32>(at + 0x88u, 0x7f800000u); // +inf interval: no point insert
                StoreMem<u32>(at + 0x98u, 0u);          // zero smoothing between ticks
                StoreMem<std::uintptr_t>(type + 8u, at);
                orig(record_ptr, item_ptr);
                if (LoadMem<std::uintptr_t>(type + 8u) == at) {
                    StoreMem<std::uintptr_t>(type + 8u, def);
                }
                return;
            }
        }
        orig(record_ptr, item_ptr);
        return;
    }
    // StandardParticle / Spark: enforce PS4 30 Hz per-window emission cap on dense bursts.
    if (vtbl == ResolveVma(kVmaGxTypeStandard) || vtbl == ResolveVma(kVmaGxTypeSpark)) {
        if (RunEmissionWindowCall(orig, record_ptr, item_ptr, type)) {
            return;
        }
    }
    orig(record_ptr, item_ptr);
}

// ============================================================================
// M5-5: Guest `memcpy` (`0x0261a1b0`) -> Host AVX2/ERMS `memmove` + Bulk Note
// ============================================================================
void* PS4_SYSV_ABI GameEngine_FastMemcpy(void* dst, const void* src, std::size_t n) noexcept {
    if (!FastMemcpyEnabled()) {
        using MemcpyFn = void*(PS4_SYSV_ABI*)(void*, const void*, std::size_t);
        if (auto orig = CachedOrigTrampoline<kVmaGuestMemcpy, MemcpyFn>()) {
            return orig(dst, src, n);
        }
    }
    if (!dst || !src || n == 0u) {
        return dst;
    }
    constexpr std::size_t kBulkNoteBytes = 16u * 1024u;
    if (n >= kBulkNoteBytes) {
        const auto addr = reinterpret_cast<std::uintptr_t>(dst);
        runtime_memory_note_write(addr, static_cast<std::uint64_t>(n));
        std::memmove(dst, src, n);
        runtime_memory_note_write(addr, static_cast<std::uint64_t>(n));
        return dst;
    }
    std::memmove(dst, src, n);
    return dst;
}

// ============================================================================
// M6-8: Snappy Menu Close (`0x01ad7580`, preserves loading screen fade-out)
// ============================================================================
std::uint64_t PS4_SYSV_ABI GameEngine_Menu_StillFading(void* functor_ptr) noexcept {
    using StillFadingFn = u64(PS4_SYSV_ABI*)(void*);
    auto orig = CachedOrigTrampoline<kVmaMenuStillFading, StillFadingFn>();
    if (!SnappyMenuCloseEnabled() || !functor_ptr) {
        return orig ? orig(functor_ptr) : 0u;
    }
    const std::uintptr_t window =
        LoadMem<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(functor_ptr) + 8u);
    if (window == 0 || LoadMem<u64>(window) == ResolveVma(kVmaLoadingScreenVtable)) {
        return orig ? orig(functor_ptr) : 0u;
    }
    return 0u;
}

} // namespace BbGameEngine

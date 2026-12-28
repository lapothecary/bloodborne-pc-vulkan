// SPDX-License-Identifier: GPL-2.0-or-later
// Bloodborne (1.09) Portrait & Character Creation Remaster + FaceGen Synchronization Fix.
#include "bbport_portrait_remaster.h"
#include "bb_guest_mem.h"

#include "bbport_effect_flags.h"
#include "bbport_guest_code_hooks.h"
#include "bbport_settings.h"
#include "common/elf_info.h"
#include "common/path_util.h"
#include "common/types.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <xxhash.h>
#include <zlib.h>

extern "C" int runtime_memory_is_mapped(std::uint64_t addr, std::uint64_t size);
extern "C" int runtime_pad_prompt_device(void);

namespace BbPortraitRemaster {
namespace {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;
using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;

std::atomic<bool> g_remaster_enabled{true};
std::atomic<bool> g_cache_enabled{true};
std::atomic<bool> g_ssaa_enabled{true};
std::atomic<bool> g_scaleform_uv_ready{false};
std::atomic<bool> g_fix_enabled{true};
std::atomic<bool> g_installed{false};
std::atomic<u64> g_image_base{0};
std::atomic<u32> g_active_profile_bakes{0};
std::array<std::atomic<u32>, 10> g_profile_bake_gen{};
std::array<std::atomic<bool>, 10> g_profile_ssaa_complete{};
std::array<std::atomic<u64>, 10> g_profile_renderers{};
// Zero-TLS pool of FrameStepInfo copies with dt=0.0f used by OnMenuModelRendUpdate for
// TargetKind::Profile so idle skeleton/facial animations stay frozen at exact t=0.0f across
// variable FaceGen wait times and all 16 Halton SSAA frames (0 B PT_TLS).
alignas(16) std::array<FrameStepInfoLayout, 4> g_zero_dt_step_pool{};
std::atomic<u32> g_zero_dt_step_cursor{0};
std::atomic<s64> g_chrmake_active_ms{0};
std::atomic<s64> g_chrmake_rot_dx_fp{0};     // 1/10000 stage-px fixed-point accumulator
std::atomic<s64> g_chrmake_rot_dy_fp{0};
std::atomic<s64> g_chrmake_pan_dx_fp{0};     // 1/10000 stage-px MMB orbit-pivot pan accumulator
std::atomic<s64> g_chrmake_pan_dy_fp{0};
std::atomic<s64> g_chrmake_zoom_notch_fp{0}; // 1/10000 notch fixed-point accumulator
std::atomic<bool> g_chrmake_reset_req{false}; // Middle-click -> native ResetCamera (0x1db1730)
std::atomic<bool> g_has_registered_gpu_targets{false};
std::atomic<u32> g_resize_logged_count{0};
std::atomic<u32> g_uv_scale_logged_count{0};
std::atomic<u32> g_studio_fx_logged_count{0};
std::atomic<u32> g_live_fx_logged_count{0};
std::atomic<u32> g_sync_logged_count{0};

// Captured on the guest menu thread at 0x1f3007e (`rsi = const Gnm::Texture*`) and consumed
// immediately 10 instructions later at 0x1f301a4 (`OnScaleformSysTexImageCreated`).
std::atomic<u64> g_pending_sf_gnm_addr{0};

enum class SyncPhase : u8 {
    Idle = 0,
    InitWait = 1,     // Step_InitPlay: waiting for FaceGen jobs + GPU DMA upload settle
    CloseRender = 2,  // Step_WaitPlay: close_flag deferred while portrait renders cleanly
    CloseDrain = 3,   // Step_WaitPlay: freeze_flag=1 detaches RT while keeping ChrAsmModel alive
    ReloadDrain = 4,  // Step_WaitPlay: freeze_flag=1 drains GPU before Step 1 destroys ChrAsmModel
};

// Wall-clock + minimum frame thresholds: completely independent of menu FPS (30 .. 10,000+ FPS).
constexpr s32 kMaxFaceGenWaitMs = 5000;      // Safety timeout for FaceGen mesh/tex baking
constexpr s32 kPostReadySettleMs = 60;       // Wall-clock settle after state==4 && ready==1
constexpr u32 kPostReadySettleFrames = 4;    // Minimum frames after ready before Enable()
constexpr s32 kCloseRenderMs = 80;           // Active studio render window before freezing
constexpr u32 kCloseRenderFrames = 6;        // Minimum rendered frames (non-Profile targets)
constexpr u32 kProfileCloseRenderFrames = 18; // Minimum frames before freezing Profile (16x SSAA)
constexpr s32 kProfileCloseRenderMaxMs = 1500; // Safety cap waiting for 16x SSAA completion
constexpr u32 kProfileCloseRenderMaxFrames = 90;
constexpr s32 kCloseDrainMs = 160;           // Frozen GPU drain window before DestroyChrAsmModel
constexpr u32 kCloseDrainFrames = 8;         // Minimum frozen frames before DestroyChrAsmModel
constexpr s32 kReloadDrainMs = 80;           // Frozen GPU drain window before Step 1 reload
constexpr u32 kReloadDrainFrames = 4;        // Minimum frozen frames before Step 1 reload

// Per-renderer tracking slots (at most ~28 CSMenuModelRend instances exist across the entire game).
struct RendererState {
    u64 renderer = 0;
    char name[48]{};
    TargetKind kind = TargetKind::Unknown;
    u32 slot_index = 0;
    SyncPhase phase = SyncPhase::Idle;
    TimePoint phase_start{};
    TimePoint ready_start{};
    u32 phase_frames = 0;
    u32 ready_frames = 0;
    u32 facegen_wait_frames = 0;
    bool ready_armed = false;
    bool saw_facegen_pending = false;
    bool stashed_close = false;
    bool rearm_close_on_init = false;
    bool counted_profile_bake = false;
};

struct OffscreenRegistryEntry {
    char name[48]{};
    RegisteredOffscreenTarget info{};
};

constexpr std::size_t kMaxTrackedRenderers = 40;
constexpr std::size_t kMaxOffscreenRegistry = 64;

std::mutex g_state_mutex;
std::array<RendererState, kMaxTrackedRenderers> g_states{};
u32 g_state_cursor = 0;

std::mutex g_registry_mutex;
std::array<OffscreenRegistryEntry, kMaxOffscreenRegistry> g_registry{};
u32 g_registry_cursor = 0;

// Lock-free 4-slot ring snapshot + 256-bit Bloom filter of active `PortraitStudio`-managed GPU VAs
// so `Rasterizer` fast paths and `TextureCache::ResolveOverlap` reject non-portraits in ~1-2 ns
// without taking `g_registry_mutex`.
struct FastAddrSnapshot {
    std::array<u64, 4> bloom{};
    std::array<u64, kMaxOffscreenRegistry> addrs{};
    u32 count = 0;
};
std::array<FastAddrSnapshot, 4> g_fast_snaps{};
std::atomic<u32> g_fast_snap_idx{0};
std::atomic<u32> g_registry_epoch{1};

inline u64 HashPortraitAddr(u64 gpu_addr) noexcept {
    return (gpu_addr >> 12) * 0x9e3779b97f4a7c15ull;
}

void RebuildFastAddrSnapshotLocked() noexcept {
    const u32 next_idx = (g_fast_snap_idx.load(std::memory_order_relaxed) + 1u) & 3u;
    auto& dst = g_fast_snaps[next_idx];
    dst.bloom = {};
    u32 n = 0;
    for (const auto& e : g_registry) {
        if (e.info.gnm_tex_addr != 0ull && e.info.kind != TargetKind::Unknown &&
            e.info.kind != TargetKind::RankingBody) {
            const u64 addr = e.info.gnm_tex_addr;
            dst.addrs[n++] = addr;
            const u64 h = HashPortraitAddr(addr);
            const u64 mask = (1ull << ((h >> 52) & 63u)) | (1ull << ((h >> 46) & 63u));
            dst.bloom[(h >> 58) & 3u] |= mask;
        }
    }
    dst.count = n;
    g_fast_snap_idx.store(next_idx, std::memory_order_release);
    g_has_registered_gpu_targets.store(n != 0u, std::memory_order_release);
    g_registry_epoch.fetch_add(1u, std::memory_order_release);
}

// Step 5: Persistent disk portrait cache (`user/cache/<serial>/portraits/<hash32>.bbp`).
// Verified exact 357 boot-invariant appearance bytes on CSMenuProfileModelRend (SetEquipData
// 0x1db4340..0x1db4725 + CopyEquipSummary 0x14d7f60 + CopyField 0x1a8bd80):
//   - [+0x4b0..+0x4cb] (28 B): plain equip header/style fields
//   - (skips [+0x4cc..+0x50b] 64 B: per-boot salted runtime handles via 0x553e990!)
//   - [+0x50c..+0x563] (88 B): decrypted raw integer item/armor/weapon IDs
//   - [+0x568..+0x658] (241 B): FaceGen morph/hair/skin/eye/makeup (240 B) + gender (1 B)
//   - (skips [+0x659..+0x65c] 4 B: uninitialized trailing struct padding)
constexpr u32 kPortraitCacheMagic = 0x43504242u; // 'BBPC'
constexpr u32 kPortraitCacheVersion = 3u; // v3: frozen t=0.0f statue pose + FXAA-off 16x Halton SSAA
constexpr std::size_t kPortraitCacheMaxFiles = 64u;
constexpr u32 kProfileEquipHeaderOffset = 0x4b0u;
constexpr u32 kProfileEquipHeaderBytes = 0x1cu;  // 28 B
constexpr u32 kProfileEquipIdsOffset = 0x50cu;
constexpr u32 kProfileEquipIdsBytes = 0x58u;     // 88 B
constexpr u32 kProfileFaceGenOffset = 0x568u;
constexpr u32 kProfileFaceGenBytes = 0xf1u;      // 241 B (240 B FaceGen + 1 B gender)

struct PortraitCacheFileHeader {
    u32 magic;
    u32 version;
    u32 width;
    u32 height;
    u32 raw_bytes;
    u32 comp_bytes;
    u32 raw_crc32;
    u32 reserved;
};
static_assert(sizeof(PortraitCacheFileHeader) == 32);

std::mutex g_cache_mutex;
std::array<CachedPortraitPayload, 10> g_profile_cache{};
std::atomic<u32> g_cache_gen_counter{1};

std::filesystem::path ResolvePortraitCacheDir() noexcept {
    std::string serial{Common::ElfInfo::Instance().GameSerial()};
    if (serial.empty()) {
        serial = "CUSA03173";
    }
    return Common::FS::GetUserPath(Common::FS::PathType::CacheDir) / serial / "portraits";
}

std::string FormatHashHex(u64 hi, u64 lo) noexcept {
    char buf[33];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx", static_cast<unsigned long long>(hi),
                  static_cast<unsigned long long>(lo));
    return std::string{buf};
}

bool LoadPortraitFromDisk(u64 hash_hi, u64 hash_lo, u32 expected_w, u32 expected_h,
                          std::shared_ptr<const std::vector<u8>>& out_pixels) noexcept {
    const auto path = ResolvePortraitCacheDir() / (FormatHashHex(hash_hi, hash_lo) + ".bbp");
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    PortraitCacheFileHeader hdr{};
    if (!in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr))) {
        return false;
    }
    const u32 expected_raw = expected_w * expected_h * 4u;
    if (hdr.magic != kPortraitCacheMagic || hdr.version != kPortraitCacheVersion ||
        hdr.width != expected_w || hdr.height != expected_h || hdr.raw_bytes != expected_raw ||
        hdr.comp_bytes == 0u || hdr.comp_bytes > expected_raw * 2u) {
        return false;
    }
    std::vector<u8> comp(hdr.comp_bytes);
    if (!in.read(reinterpret_cast<char*>(comp.data()), hdr.comp_bytes)) {
        return false;
    }
    auto raw = std::make_shared<std::vector<u8>>(expected_raw);
    uLongf dst_len = expected_raw;
    if (::uncompress(raw->data(), &dst_len, comp.data(), hdr.comp_bytes) != Z_OK ||
        dst_len != expected_raw) {
        return false;
    }
    const u32 crc =
        static_cast<u32>(::crc32(::crc32(0L, Z_NULL, 0), raw->data(), expected_raw));
    if (crc != hdr.raw_crc32) {
        return false;
    }
    out_pixels = std::move(raw);
    return true;
}

void PrunePortraitCacheDir(const std::filesystem::path& dir) noexcept {
    std::error_code ec;
    struct Entry {
        std::filesystem::path path;
        std::filesystem::file_time_type mtime;
    };
    std::vector<Entry> files;
    for (const auto& de : std::filesystem::directory_iterator(dir, ec)) {
        if (!de.is_regular_file(ec)) {
            continue;
        }
        if (de.path().extension() == ".bbp") {
            // Reclaim stale older-version .bbp cache files immediately on upgrade.
            std::ifstream probe(de.path(), std::ios::binary);
            PortraitCacheFileHeader hdr{};
            if (probe && probe.read(reinterpret_cast<char*>(&hdr), sizeof(hdr)) &&
                hdr.magic == kPortraitCacheMagic && hdr.version < kPortraitCacheVersion) {
                probe.close();
                std::filesystem::remove(de.path(), ec);
                continue;
            }
            files.push_back({de.path(), de.last_write_time(ec)});
        }
    }
    if (files.size() <= kPortraitCacheMaxFiles) {
        return;
    }
    std::sort(files.begin(), files.end(),
              [](const Entry& a, const Entry& b) { return a.mtime < b.mtime; });
    const std::size_t to_remove = files.size() - kPortraitCacheMaxFiles;
    for (std::size_t i = 0; i < to_remove; ++i) {
        std::filesystem::remove(files[i].path, ec);
    }
}

s32 ElapsedMs(TimePoint since, TimePoint now) noexcept {
    return static_cast<s32>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now - since).count());
}

bool StartsWith(const char* str, const char* prefix) noexcept {
    return str && prefix && std::strncmp(str, prefix, std::strlen(prefix)) == 0;
}

u32 ParseTrailingDigits(const char* str, std::size_t prefix_len) noexcept {
    if (!str) {
        return 0;
    }
    const char* p = str + prefix_len;
    u32 val = 0;
    while (*p >= '0' && *p <= '9') {
        val = val * 10u + static_cast<u32>(*p - '0');
        ++p;
    }
    return val;
}

TargetKind ClassifyTargetName(const char* name, u32& slot_index, u32& logical_w,
                              u32& logical_h) noexcept {
    slot_index = 0;
    logical_w = 0;
    logical_h = 0;
    if (!name || name[0] == '\0') {
        return TargetKind::Unknown;
    }
    if (std::strcmp(name, "SYSTEX_Menu_RankingBody") == 0) {
        logical_w = 560u;
        logical_h = 768u;
        return TargetKind::RankingBody;
    }
    if (StartsWith(name, "SYSTEX_Menu_Profile")) {
        slot_index = ParseTrailingDigits(name, std::strlen("SYSTEX_Menu_Profile"));
        logical_w = 128u;
        logical_h = 128u;
        return TargetKind::Profile;
    }
    if (StartsWith(name, "SYSTEX_Menu_ChrMakeGrid")) {
        slot_index = ParseTrailingDigits(name, std::strlen("SYSTEX_Menu_ChrMakeGrid"));
        logical_w = 128u;
        logical_h = 128u;
        return TargetKind::ChrMakeGrid;
    }
    if (StartsWith(name, "SYSTEX_Menu_ChrMake")) {
        if (std::strcmp(name, "SYSTEX_Menu_ChrMakeNudePreview") == 0) {
            slot_index = 1u;
        } else if (std::strcmp(name, "SYSTEX_Menu_ChrMakePreview2") == 0) {
            slot_index = 2u;
        } else if (std::strcmp(name, "SYSTEX_Menu_ChrMakeNudePreview2") == 0) {
            slot_index = 3u;
        } else {
            slot_index = 0u;
        }
        logical_w = 784u;
        logical_h = 784u;
        return TargetKind::ChrMakePreview;
    }
    if (std::strcmp(name, "SYSTEX_Menu_StatusBody") == 0) {
        logical_w = 560u;
        logical_h = 768u;
        return TargetKind::StatusBody;
    }
    if (std::strcmp(name, "SYSTEX_Menu_StatusFace") == 0 ||
        std::strcmp(name, "SYSTEX_Menu_RankingFace") == 0) {
        slot_index = (std::strcmp(name, "SYSTEX_Menu_RankingFace") == 0) ? 1u : 0u;
        logical_w = 560u;
        logical_h = 256u;
        return TargetKind::StatusFace;
    }
    return TargetKind::Unknown;
}

void SetProfileBakeActiveLocked(RendererState& st, bool active) noexcept {
    if (st.kind != TargetKind::Profile) {
        return;
    }
    if (active && !st.counted_profile_bake) {
        st.counted_profile_bake = true;
        g_active_profile_bakes.fetch_add(1u, std::memory_order_release);
    } else if (!active && st.counted_profile_bake) {
        st.counted_profile_bake = false;
        g_active_profile_bakes.fetch_sub(1u, std::memory_order_release);
    }
}

RendererState& GetOrCreateStateLocked(u64 renderer) noexcept {
    for (auto& s : g_states) {
        if (s.renderer == renderer) {
            return s;
        }
    }
    for (auto& s : g_states) {
        if (s.renderer == 0) {
            s = RendererState{};
            s.renderer = renderer;
            return s;
        }
    }
    auto& victim = g_states[g_state_cursor++ % kMaxTrackedRenderers];
    SetProfileBakeActiveLocked(victim, false);
    victim = RendererState{};
    victim.renderer = renderer;
    return victim;
}

void ResetStatePreserveName(u64 renderer, const char* new_name) noexcept {
    std::lock_guard<std::mutex> lk(g_state_mutex);
    auto& st = GetOrCreateStateLocked(renderer);
    SetProfileBakeActiveLocked(st, false);
    char saved_name[sizeof(st.name)]{};
    if (new_name && new_name[0] != '\0') {
        std::snprintf(saved_name, sizeof(saved_name), "%s", new_name);
    } else {
        std::memcpy(saved_name, st.name, sizeof(saved_name));
    }
    st = RendererState{};
    st.renderer = renderer;
    std::memcpy(st.name, saved_name, sizeof(st.name));
    u32 lw = 0, lh = 0;
    st.kind = ClassifyTargetName(st.name, st.slot_index, lw, lh);
}

OffscreenRegistryEntry& GetOrCreateRegistryByNameLocked(const char* name) noexcept {
    for (auto& e : g_registry) {
        if (e.name[0] != '\0' && std::strcmp(e.name, name) == 0) {
            return e;
        }
    }
    for (auto& e : g_registry) {
        if (e.name[0] == '\0') {
            e = OffscreenRegistryEntry{};
            std::snprintf(e.name, sizeof(e.name), "%s", name);
            return e;
        }
    }
    auto& victim = g_registry[g_registry_cursor++ % kMaxOffscreenRegistry];
    victim = OffscreenRegistryEntry{};
    std::snprintf(victim.name, sizeof(victim.name), "%s", name);
    return victim;
}

bool IsGuestReadable(u64 addr, std::size_t size) noexcept {
    return BbGuestMem::IsReadableRange(static_cast<std::uintptr_t>(addr), size,
                                       static_cast<std::uintptr_t>(g_image_base.load(std::memory_order_acquire)),
                                       static_cast<std::size_t>(Vma::GuestImageSpanBytes));
}

bool SafeReadU64(u64 addr, u64& out) noexcept {
    return BbGuestMem::SafeRead(static_cast<std::uintptr_t>(addr), out,
                                static_cast<std::uintptr_t>(g_image_base.load(std::memory_order_acquire)),
                                static_cast<std::size_t>(Vma::GuestImageSpanBytes));
}

bool SafeReadS32(u64 addr, s32& out) noexcept {
    return BbGuestMem::SafeRead(static_cast<std::uintptr_t>(addr), out,
                                static_cast<std::uintptr_t>(g_image_base.load(std::memory_order_acquire)),
                                static_cast<std::size_t>(Vma::GuestImageSpanBytes));
}

bool SafeReadU8(u64 addr, u8& out) noexcept {
    return BbGuestMem::SafeRead(static_cast<std::uintptr_t>(addr), out,
                                static_cast<std::uintptr_t>(g_image_base.load(std::memory_order_acquire)),
                                static_cast<std::size_t>(Vma::GuestImageSpanBytes));
}

// Reads a guest UTF-16LE ASCII identifier (such as `SYSTEX_Menu_Profile00`) into `dst`.
bool ReadGuestUtf16Ascii(u64 guest_ptr, char* dst, std::size_t dst_cap) noexcept {
    if (!dst || dst_cap == 0) {
        return false;
    }
    dst[0] = '\0';
    if (!IsGuestReadable(guest_ptr, sizeof(std::uint16_t))) {
        return false;
    }
    std::size_t out_len = 0;
    for (; out_len + 1 < dst_cap; ++out_len) {
        const u64 ch_addr = guest_ptr + out_len * sizeof(std::uint16_t);
        if (!IsGuestReadable(ch_addr, sizeof(std::uint16_t))) {
            dst[0] = '\0';
            return false;
        }
        std::uint16_t ch = 0;
        std::memcpy(&ch, reinterpret_cast<const void*>(ch_addr), sizeof(ch));
        if (ch == 0u) {
            dst[out_len] = '\0';
            return out_len > 0;
        }
        dst[out_len] = (ch > 0x7fu) ? '?' : static_cast<char>(ch);
    }
    dst[out_len] = '\0';
    return out_len > 0;
}

// Checks whether EVERY FaceGen-bearing part of `chr_asm_model` has finished BOTH:
//   - FaceGenTexJob::ready  (+0x18 -> +0x91 != 0)
//   - FaceGenMeshJob::state (+0x10 -> +0x54 == 4, uploaded via 0x1449190 -> MapBuffer 0x26d0d30)
// Matches FromSoftware's own CSMenuModelRend::IsReady (0x1daaf50..0x1daafc8).
bool AreAllFaceGenJobsReady(u64 chr_asm_model, bool& has_any_facegen) noexcept {
    has_any_facegen = false;
    if (!IsGuestReadable(chr_asm_model, sizeof(ChrAsmModelLayout))) {
        return true;
    }
    for (std::size_t i = 0; i < ChrAsmModelLayout::kMaxParts; ++i) {
        u64 part = 0;
        if (!SafeReadU64(chr_asm_model + offsetof(ChrAsmModelLayout, parts) + i * sizeof(u64),
                         part) ||
            part < 0x10000ull) {
            continue;
        }
        u64 fg_pair = 0;
        if (!SafeReadU64(part + offsetof(ChrAsmPartLayout, fg_pair), fg_pair) ||
            fg_pair < 0x10000ull) {
            continue;
        }
        u64 tex_job = 0;
        if (SafeReadU64(fg_pair + offsetof(ChrAsmPartFaceGenPairLayout, tex_job), tex_job) &&
            tex_job >= 0x10000ull) {
            has_any_facegen = true;
            u8 ready = 0;
            if (SafeReadU8(tex_job + offsetof(FaceGenTexJobLayout, ready), ready) && ready == 0u) {
                return false;
            }
        }
        u64 mesh_job = 0;
        if (SafeReadU64(fg_pair + offsetof(ChrAsmPartFaceGenPairLayout, mesh_job), mesh_job) &&
            mesh_job >= 0x10000ull) {
            has_any_facegen = true;
            s32 state = 0;
            if (SafeReadS32(mesh_job + offsetof(FaceGenMeshJobLayout, state), state) &&
                state != 4) {
                return false;
            }
        }
    }
    return true;
}

bool IsOffscreenEnabled(u64 self) noexcept {
    u64 offscreen = 0;
    if (!SafeReadU64(self + offsetof(CSMenuModelRendLayout, offscreen), offscreen) ||
        offscreen < 0x10000ull) {
        return false;
    }
    u8 enabled = 0;
    return SafeReadU8(offscreen + offsetof(CSEzOffscreenRendLayout, enabled), enabled) &&
           enabled != 0u;
}

// Publishes `[offscreen+0x48]->GetSceneTargets()->gx_tex (+0x148)` into `TexRepositoryEntry (+0x18)`
// with exact refcounting (matching `CSEzOffscreenRend::Enable` 0x1da87d5..0x1da885e), WITHOUT
// registering `scene_rend` with `RendMan`. This lets Scaleform bind `SYSTEX_Menu_ProfileXX` on
// Frame 1 for a `PortraitCache: HIT` while skipping 100% of FaceGen and 3D offscreen rendering!
bool PublishOffscreenTexToRepo(u64 self) noexcept {
    u64 offscreen = 0;
    if (!SafeReadU64(self + offsetof(CSMenuModelRendLayout, offscreen), offscreen) ||
        !IsGuestReadable(offscreen, sizeof(CSEzOffscreenRendLayout))) {
        return false;
    }
    u64 repo_entry = 0;
    u64 scene_rend = 0;
    if (!SafeReadU64(offscreen + offsetof(CSEzOffscreenRendLayout, tex_repo_entry), repo_entry) ||
        !SafeReadU64(offscreen + offsetof(CSEzOffscreenRendLayout, scene_rend), scene_rend) ||
        !IsGuestReadable(repo_entry, 0x20ull) || !IsGuestReadable(scene_rend, 0x10ull)) {
        return false;
    }
    u64 vtable = 0;
    u64 getter = 0;
    if (!SafeReadU64(scene_rend, vtable) || !SafeReadU64(vtable + 0x20ull, getter) ||
        getter < 0x10000ull) {
        return false;
    }
    using GetSceneTargetsFn = u64(PS4_SYSV_ABI*)(void* scene_rend);
    const u64 scene_targets =
        reinterpret_cast<GetSceneTargetsFn>(getter)(reinterpret_cast<void*>(scene_rend));
    if (!IsGuestReadable(scene_targets, 0x150ull)) {
        return false;
    }
    u64 gx_tex = 0;
    if (!SafeReadU64(scene_targets + 0x148ull, gx_tex) || !IsGuestReadable(gx_tex, 0x10ull)) {
        return false;
    }
    u64 cur_tex = 0;
    if (!SafeReadU64(repo_entry + 0x18ull, cur_tex)) {
        return false;
    }
    if (cur_tex != gx_tex) {
        if (cur_tex != 0ull && IsGuestReadable(cur_tex, 0x10ull)) {
            auto* old_ref = reinterpret_cast<s32*>(cur_tex + 0x08ull);
            const s32 prev = *old_ref;
            *old_ref = prev - 1;
            if (prev <= 1) {
                u64 old_vt = 0, old_dtor = 0;
                if (SafeReadU64(cur_tex, old_vt) && SafeReadU64(old_vt, old_dtor) &&
                    old_dtor >= 0x10000ull) {
                    using DtorFn = void(PS4_SYSV_ABI*)(void*);
                    reinterpret_cast<DtorFn>(old_dtor)(reinterpret_cast<void*>(cur_tex));
                }
            }
        }
        *reinterpret_cast<u64*>(repo_entry + 0x18ull) = gx_tex;
        auto* new_ref = reinterpret_cast<s32*>(gx_tex + 0x08ull);
        *new_ref = *new_ref + 1;
    }
    return true;
}

// Hook 0: CSEzOffscreenRend::ctor (0x1da6f30)
//   rdi = CSEzOffscreenRend*, rsi = const char16_t* tex_name
// Links each CSEzOffscreenRend instance to its exact SYSTEX_Menu_* name and TargetKind so
// OnOffscreenSceneTargetsReady (0x1da8394) knows whether a SceneTargets belongs to Load Game
// Studio (Profile00..09) vs Live Settings Preview (ChrMakePreview / ChrMakeGrid / Status*).
void PS4_SYSV_ABI OnEzOffscreenRendCtor(u64, const Core::GuestRegisterSnapshot* reg_in) {
    char name_buf[48]{};
    if (!ReadGuestUtf16Ascii(reg_in->rsi, name_buf, sizeof(name_buf))) {
        return;
    }
    u32 slot_index = 0, lw = 0, lh = 0;
    const TargetKind kind = ClassifyTargetName(name_buf, slot_index, lw, lh);
    if (kind == TargetKind::Unknown) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_registry_mutex);
    auto& entry = GetOrCreateRegistryByNameLocked(name_buf);
    entry.info.kind = kind;
    entry.info.slot_index = slot_index;
    entry.info.logical_w = lw;
    entry.info.logical_h = lh;
    entry.info.offscreen = reg_in->rdi;
}

// Hook 1: CSMenuModelRend::ctor (0x1da9520)
//   rdi = this, rsi = const char16_t* tex_name (.rodata), edx = width, ecx = height, r8 = clear_color*
void PS4_SYSV_ABI OnMenuModelRendCtor(u64, const Core::GuestRegisterSnapshot* reg_in) {
    auto* r = const_cast<Core::GuestRegisterSnapshot*>(reg_in);
    char name_buf[48]{};
    const bool has_name = ReadGuestUtf16Ascii(r->rsi, name_buf, sizeof(name_buf));
    ResetStatePreserveName(r->rdi, has_name ? name_buf : nullptr);

    if (!has_name) {
        return;
    }
    const u32 orig_w = static_cast<u32>(r->rdx & 0xffffffffull);
    const u32 orig_h = static_cast<u32>(r->rcx & 0xffffffffull);
    u32 slot_index = 0, lw = 0, lh = 0;
    const TargetKind kind = ClassifyTargetName(name_buf, slot_index, lw, lh);

    u32 new_w = orig_w;
    u32 new_h = orig_h;
    if (g_remaster_enabled.load(std::memory_order_relaxed) &&
        g_scaleform_uv_ready.load(std::memory_order_relaxed) && kind != TargetKind::RankingBody) {
        switch (kind) {
        case TargetKind::Profile:
            // Load Game save portraits: 128x128 -> 512x512 (4x exact integer SSAA = 16x pixels).
            new_w = 512u;
            new_h = 512u;
            break;
        case TargetKind::ChrMakeGrid:
            // Character Creation preset grid thumbnails: 128x128 -> 256x256 (2x SSAA).
            new_w = 256u;
            new_h = 256u;
            break;
        case TargetKind::ChrMakePreview:
            // Character Creation hero preview (4 targets): 784x784 -> 1344x1344 (64-px aligned).
            new_w = 1344u;
            new_h = 1344u;
            break;
        case TargetKind::StatusBody:
            // Status page full-body preview: 560x768 -> 1120x1536 (2x SSAA).
            new_w = 1120u;
            new_h = 1536u;
            break;
        case TargetKind::StatusFace:
            // Status / Ranking face banner: 560x256 -> 1120x512 (2x SSAA).
            new_w = 1120u;
            new_h = 512u;
            break;
        default:
            break;
        }
    }

    if (kind == TargetKind::Profile && slot_index < g_profile_renderers.size()) {
        g_profile_renderers[slot_index].store(r->rdi, std::memory_order_release);
    }

    if (kind != TargetKind::Unknown) {
        std::lock_guard<std::mutex> lk(g_registry_mutex);
        auto& entry = GetOrCreateRegistryByNameLocked(name_buf);
        const bool had_addr = (entry.info.gnm_tex_addr != 0ull);
        entry.info.kind = kind;
        entry.info.slot_index = slot_index;
        entry.info.logical_w = lw ? lw : orig_w;
        entry.info.logical_h = lh ? lh : orig_h;
        entry.info.gpu_w = new_w;
        entry.info.gpu_h = new_h;
        entry.info.model_rend = r->rdi;
        // Clear any stale GPU VA from a previous Title/Menu lifecycle before the new offscreen
        // target is published so recycled gameplay VRAM at the old address cannot alias this slot.
        entry.info.gnm_tex_addr = 0ull;
        if (had_addr) {
            RebuildFastAddrSnapshotLocked();
        }
    }

    if (new_w != orig_w || new_h != orig_h) {
        r->rdx = new_w;
        r->rcx = new_h;
        const u32 logged = g_resize_logged_count.fetch_add(1, std::memory_order_relaxed);
        if (logged < 8u || StartsWith(name_buf, "SYSTEX_Menu_ChrMakePreview") ||
            std::strcmp(name_buf, "SYSTEX_Menu_StatusBody") == 0) {
            std::printf("PortraitRemaster: %s %ux%u -> %ux%u\n", name_buf, orig_w, orig_h, new_w,
                        new_h);
        }
    }
}

// Hook 1b: CSMenuModelRend::Update (0x1daa530)
//   rdi = CSMenuModelRend* self, rsi = const FrameStepInfoLayout* step_info (dt at +0x08)
// For Load Game static portraits (TargetKind::Profile) ONLY, freezes the Havok idle skeleton
// (native HkxAnimPlayer::paused +0xe4 = 1, checked at 0x1836d82) and substitutes a dt = 0.0f
// FrameStepInfo copy so:
//   1. Different FaceGen completion latencies across Profile00..09 never capture different phases
//      of the Hunter's breathing/head-sway cycle (eliminating random left/right pixel offsets).
//   2. All 16 Halton(2, 3) sub-pixel SSAA frames photograph an identical rigid statue at t = 0.0f
//      (eliminating horizontal motion-blur smearing when a slot bakes mid-sway).
void PS4_SYSV_ABI OnMenuModelRendUpdate(u64, const Core::GuestRegisterSnapshot* reg_in) {
    if (!g_fix_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const u64 self = reg_in->rdi;
    bool is_profile = false;
    for (const auto& slot_ptr : g_profile_renderers) {
        if (slot_ptr.load(std::memory_order_acquire) == self && self != 0ull) {
            is_profile = true;
            break;
        }
    }
    if (!is_profile) {
        return;
    }
    u64 hkx_player = 0;
    if (SafeReadU64(self + offsetof(CSMenuModelRendLayout, hkx_anim_player), hkx_player) &&
        IsGuestReadable(hkx_player, sizeof(HkxAnimPlayerLayout))) {
        *reinterpret_cast<u8*>(hkx_player + offsetof(HkxAnimPlayerLayout, paused)) = 1u;
    }
    const u64 step_addr = reg_in->rsi;
    if (IsGuestReadable(step_addr, sizeof(FrameStepInfoLayout))) {
        auto& copy = g_zero_dt_step_pool[g_zero_dt_step_cursor.fetch_add(1u,
                                                                         std::memory_order_relaxed) &
                                         3u];
        std::memcpy(&copy, reinterpret_cast<const void*>(step_addr), sizeof(FrameStepInfoLayout));
        copy.dt = 0.0f;
        const_cast<Core::GuestRegisterSnapshot*>(reg_in)->rsi =
            reinterpret_cast<u64>(&copy);
    }
}

// Hook 2: CSMenuModelRend::Step_InitPlay (0x1dac170)
//   rdi = CSMenuModelRend* self
// Wall-clock FPS-independent synchronization: waits for BOTH FaceGenTexJob::ready (+0x91) AND
// FaceGenMeshJob::state == 4 (+0x54), then holds for >= 60 ms AND >= 4 frames so deferred MapBuffer
// (0x26d0d30) DMA vertex copies and baked skin textures are 100% resident on GPU before Enable().
void PS4_SYSV_ABI OnMenuModelRendStepInitPlay(u64, const Core::GuestRegisterSnapshot* reg_in) {
    if (!g_fix_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const u64 self = reg_in->rdi;
    if (!IsGuestReadable(self, sizeof(CSMenuModelRendLayout))) {
        return;
    }
    u64 chr_asm_model = 0;
    if (!SafeReadU64(self + offsetof(CSMenuModelRendLayout, chr_asm_model), chr_asm_model) ||
        chr_asm_model < 0x10000ull) {
        return;
    }

    bool has_facegen = false;
    const bool fg_ready = AreAllFaceGenJobsReady(chr_asm_model, has_facegen);
    auto* wait_ptr =
        reinterpret_cast<s32*>(self + offsetof(CSMenuModelRendLayout, wait_frames));
    auto* close_ptr =
        reinterpret_cast<u8*>(self + offsetof(CSMenuModelRendLayout, close_flag));
    const TimePoint now = Clock::now();

    std::lock_guard<std::mutex> lk(g_state_mutex);
    auto& st = GetOrCreateStateLocked(self);
    SetProfileBakeActiveLocked(st, true);
    if (st.rearm_close_on_init) {
        *close_ptr = 1u;
        st.rearm_close_on_init = false;
    }
    if (st.phase != SyncPhase::InitWait) {
        st.phase = SyncPhase::InitWait;
        st.phase_start = now;
        st.ready_start = TimePoint{};
        st.phase_frames = 0;
        st.ready_frames = 0;
        st.facegen_wait_frames = 0;
        st.ready_armed = false;
        st.saw_facegen_pending = false;
        if (st.kind == TargetKind::Profile && st.slot_index < g_profile_bake_gen.size()) {
            g_profile_ssaa_complete[st.slot_index].store(false, std::memory_order_release);
            g_profile_bake_gen[st.slot_index].fetch_add(1u, std::memory_order_release);
        }
    }
    ++st.phase_frames;

    if (!fg_ready) {
        st.saw_facegen_pending = true;
        st.ready_armed = false;
        st.ready_frames = 0;
        ++st.facegen_wait_frames;
        if (ElapsedMs(st.phase_start, now) < kMaxFaceGenWaitMs) {
            if (*wait_ptr < 2) {
                *wait_ptr = 2;
            }
            return;
        }
    }

    if (!st.ready_armed) {
        st.ready_armed = true;
        st.ready_start = now;
        st.ready_frames = 1;
    } else {
        ++st.ready_frames;
    }

    const s32 settle_ms = ElapsedMs(st.ready_start, now);
    if (settle_ms < kPostReadySettleMs || st.ready_frames < kPostReadySettleFrames) {
        if (*wait_ptr < 2) {
            *wait_ptr = 2;
        }
        return;
    }

    if (*wait_ptr > 0) {
        *wait_ptr = 0;
    }
    if (st.saw_facegen_pending) {
        const u32 logged = g_sync_logged_count.fetch_add(1, std::memory_order_relaxed);
        if (logged < 12u) {
            std::printf("PortraitRemaster: %s FaceGen synced in %d ms (%u frames) + %d ms settle\n",
                        st.name[0] ? st.name : "slot", ElapsedMs(st.phase_start, st.ready_start),
                        st.facegen_wait_frames, settle_ms);
        }
    }
    st.phase = SyncPhase::Idle;
    // Note: keep counted_profile_bake active across immediate tail-call into Step_WaitPlay
    // (CloseRender / CloseDrain) so LOD stays high throughout the entire portrait snapshot!
}

// Hook 3: CSMenuModelRend::Step_WaitPlay (0x1dac2d0)
//   rdi = CSMenuModelRend* self
// 3-phase FPS-independent teardown & reload guard using freeze_flag (+0x663) GPU drain.
void PS4_SYSV_ABI OnMenuModelRendStepWaitPlay(u64, const Core::GuestRegisterSnapshot* reg_in) {
    if (!g_fix_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const u64 self = reg_in->rdi;
    if (!IsGuestReadable(self, sizeof(CSMenuModelRendLayout))) {
        return;
    }
    auto* req_ptr =
        reinterpret_cast<u8*>(self + offsetof(CSMenuModelRendLayout, request_flag));
    auto* close_ptr =
        reinterpret_cast<u8*>(self + offsetof(CSMenuModelRendLayout, close_flag));
    auto* freeze_ptr =
        reinterpret_cast<u8*>(self + offsetof(CSMenuModelRendLayout, freeze_flag));
    const TimePoint now = Clock::now();

    std::lock_guard<std::mutex> lk(g_state_mutex);
    auto& st = GetOrCreateStateLocked(self);

    if (st.phase == SyncPhase::ReloadDrain) {
        if (*close_ptr != 0u) {
            st.stashed_close = true;
        }
        ++st.phase_frames;
        if (ElapsedMs(st.phase_start, now) < kReloadDrainMs ||
            st.phase_frames < kReloadDrainFrames) {
            *req_ptr = 0u;
            *close_ptr = 0u;
            *freeze_ptr = 1u;
            return;
        }
        *freeze_ptr = 0u;
        *close_ptr = 0u;
        *req_ptr = 1u;
        st.rearm_close_on_init = st.stashed_close;
        st.stashed_close = false;
        st.phase = SyncPhase::Idle;
        SetProfileBakeActiveLocked(st, false);
        return;
    }

    if (*req_ptr != 0u) {
        const bool already_draining = (st.phase == SyncPhase::CloseDrain);
        if (!already_draining && IsOffscreenEnabled(self)) {
            st.phase = SyncPhase::ReloadDrain;
            st.phase_start = now;
            st.phase_frames = 1;
            st.stashed_close = (*close_ptr != 0u);
            *req_ptr = 0u;
            *close_ptr = 0u;
            *freeze_ptr = 1u;
            return;
        }
        if (already_draining &&
            (ElapsedMs(st.phase_start, now) < kReloadDrainMs ||
             st.phase_frames < kReloadDrainFrames)) {
            st.phase = SyncPhase::ReloadDrain;
            st.stashed_close = (*close_ptr != 0u);
            *req_ptr = 0u;
            *close_ptr = 0u;
            *freeze_ptr = 1u;
            return;
        }
        *freeze_ptr = 0u;
        st.rearm_close_on_init = (*close_ptr != 0u);
        *close_ptr = 0u;
        st.phase = SyncPhase::Idle;
        SetProfileBakeActiveLocked(st, false);
        return;
    }

    if (st.phase == SyncPhase::CloseDrain) {
        ++st.phase_frames;
        if (ElapsedMs(st.phase_start, now) < kCloseDrainMs ||
            st.phase_frames < kCloseDrainFrames) {
            *close_ptr = 0u;
            *freeze_ptr = 1u;
            return;
        }
        *freeze_ptr = 0u;
        *close_ptr = 1u;
        st.phase = SyncPhase::Idle;
        SetProfileBakeActiveLocked(st, false);
        return;
    }

    if (st.kind == TargetKind::ChrMakePreview) {
        const s64 now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               now.time_since_epoch())
                               .count();
        g_chrmake_active_ms.store(now_ms, std::memory_order_relaxed);
    }

    if (st.phase == SyncPhase::CloseRender) {
        ++st.phase_frames;
        const s32 elapsed = ElapsedMs(st.phase_start, now);
        if (st.kind == TargetKind::Profile && g_ssaa_enabled.load(std::memory_order_relaxed) &&
            st.slot_index < g_profile_ssaa_complete.size()) {
            const bool ssaa_done =
                g_profile_ssaa_complete[st.slot_index].load(std::memory_order_acquire);
            const bool timed_out =
                elapsed >= kProfileCloseRenderMaxMs || st.phase_frames >= kProfileCloseRenderMaxFrames;
            if (!timed_out && !ssaa_done) {
                *close_ptr = 0u;
                *freeze_ptr = 0u;
                return;
            }
            if (timed_out && !ssaa_done) {
                std::printf("PortraitRemaster: %s CloseRender timed out before 16x SSAA (%d ms, "
                            "%u frames)\n",
                            st.name[0] ? st.name : "Profile", elapsed, st.phase_frames);
            }
        } else if (elapsed < kCloseRenderMs || st.phase_frames < kCloseRenderFrames) {
            *close_ptr = 0u;
            *freeze_ptr = 0u;
            return;
        }
        st.phase = SyncPhase::CloseDrain;
        st.phase_start = now;
        st.phase_frames = 1;
        *close_ptr = 0u;
        *freeze_ptr = 1u;
        return;
    }

    if (*close_ptr != 0u) {
        st.phase = SyncPhase::CloseRender;
        st.phase_start = now;
        st.phase_frames = 1;
        SetProfileBakeActiveLocked(st, true);
        *close_ptr = 0u;
        *freeze_ptr = 0u;
        return;
    }

    // Continuous interactive preview (ChrMakePreview / StatusBody) settled in WaitPlay:
    // not a one-shot Profile bake.
    SetProfileBakeActiveLocked(st, false);
}

// Hook 4: CSEzOffscreenRend::Setup post-SceneTargets init (0x1da8394)
//   r13 = CSEzOffscreenRend*, rax = newly initialized SceneTargets*
// Registers SceneTargets* -> TargetKind and configures effects:
//   - Load Game Profile portraits (TargetKind::Profile): ALWAYS Studio FX (FXAA+SSAO+DynShadow ON).
//   - Character Creation & Status views: LIVE player settings from BbSettings::Get().
void PS4_SYSV_ABI OnOffscreenSceneTargetsReady(u64 image_base,
                                               const Core::GuestRegisterSnapshot* reg_in) {
    const u64 obj = reg_in->rax;
    const u64 offscreen = reg_in->r13;
    if (!IsGuestReadable(obj, 0x29a0ull)) {
        return;
    }
    constexpr u64 kSceneTargetsVtable0 = 0x053b8450ull;
    constexpr u64 kSceneTargetsVtable1 = 0x053b8480ull;
    u64 vt0 = 0, vt1 = 0;
    if (!SafeReadU64(obj + 0x00, vt0) || !SafeReadU64(obj + 0x08, vt1) ||
        vt0 != image_base + kSceneTargetsVtable0 || vt1 != image_base + kSceneTargetsVtable1) {
        return;
    }
    u64 ctx_flags = 0;
    if (!SafeReadU64(obj + 0x48, ctx_flags) || !IsOffscreenPortraitSceneTargets(ctx_flags)) {
        return;
    }

    TargetKind kind = TargetKind::Unknown;
    {
        std::lock_guard<std::mutex> lk(g_registry_mutex);
        for (auto& e : g_registry) {
            if (e.info.offscreen == offscreen && offscreen != 0ull) {
                e.info.scene_targets = obj;
                kind = e.info.kind;
                break;
            }
        }
    }

    const bool has_ssao_target = BbEffectFlags::SsaoEnabled(
        {reinterpret_cast<const std::uint8_t*>(obj), 0x29a0ull}, true);
    if (kind == TargetKind::Profile && g_remaster_enabled.load(std::memory_order_relaxed)) {
        // Load Game studio portrait: always maximum studio lighting/SSAO/shadows. Disable Yebis2
        // post-process FXAA blur when 16x Halton SSAA is active so all 16 sub-pixel samples keep
        // crisp eyelashes/skin/fabric detail without FXAA softening or per-jitter edge shifts.
        const u8 studio_fxaa = g_ssaa_enabled.load(std::memory_order_relaxed) ? u8(0) : u8(1);
        __atomic_store_n(reinterpret_cast<u8*>(obj + 0x2968), u8(has_ssao_target ? 1 : 0),
                         __ATOMIC_RELAXED);
        __atomic_store_n(reinterpret_cast<u8*>(obj + 0x296a), studio_fxaa, __ATOMIC_RELAXED);
        __atomic_store_n(reinterpret_cast<u8*>(obj + 0x296e), u8(1), __ATOMIC_RELAXED);
        if (g_studio_fx_logged_count.fetch_add(1, std::memory_order_relaxed) == 0u) {
            std::printf("PortraitRemaster: LoadGame studio SceneTargets active (ctx=0x%llx, "
                        "FXAA=%u, SSAO=%d, DynShadow=1)\n",
                        static_cast<unsigned long long>(ctx_flags), studio_fxaa,
                        has_ssao_target ? 1 : 0);
        }
    } else {
        // Character Creation / Status live preview: strictly follow player's Graphics settings!
        const auto& settings = BbSettings::Get();
        const u8 want_ssao =
            u8((has_ssao_target && settings.effects[3].load(std::memory_order_relaxed)) ? 1 : 0);
        const u8 want_fxaa = u8(settings.effects[4].load(std::memory_order_relaxed) ? 1 : 0);
        const u8 want_shad = u8(settings.effects[5].load(std::memory_order_relaxed) ? 1 : 0);
        const u8 want_bloom =
            u8((settings.effects[7].load(std::memory_order_relaxed) &&
                !BbSettings::NativePostFxActive())
                   ? 1
                   : 0);
        __atomic_store_n(reinterpret_cast<u8*>(obj + 0x2968), want_ssao, __ATOMIC_RELAXED);
        __atomic_store_n(reinterpret_cast<u8*>(obj + 0x296a), want_fxaa, __ATOMIC_RELAXED);
        __atomic_store_n(reinterpret_cast<u8*>(obj + 0x296e), want_shad, __ATOMIC_RELAXED);
        __atomic_store_n(reinterpret_cast<u8*>(obj + 0x2979), want_bloom, __ATOMIC_RELAXED);
        if (kind == TargetKind::ChrMakePreview &&
            g_live_fx_logged_count.fetch_add(1, std::memory_order_relaxed) == 0u) {
            std::printf("PortraitRemaster: ChrMake live-settings SceneTargets active (ctx=0x%llx, "
                        "SSAO=%u, GameAA=%u, DynShadow=%u, Bloom=%u)\n",
                        static_cast<unsigned long long>(ctx_flags), want_ssao, want_fxaa, want_shad,
                        want_bloom);
        }
    }
}

// Hook 5a: Scaleform TexRepository Gnm::Texture* capture (0x1f3007e)
//   rsi = const Gnm::Texture* (GCN T#, dword[0..1] bits 0..37 = 256-byte-aligned GPU base address).
void PS4_SYSV_ABI OnScaleformSysTexGnmCapture(u64, const Core::GuestRegisterSnapshot* reg_in) {
    u64 t0 = 0;
    if (SafeReadU64(reg_in->rsi, t0)) {
        const u64 gpu_addr = (t0 & 0x0000003fffffffffull) << 8;
        g_pending_sf_gnm_addr.store(gpu_addr, std::memory_order_release);
    } else {
        g_pending_sf_gnm_addr.store(0ull, std::memory_order_release);
    }
}

// Hook 5b: Scaleform TexRepository TextureImage init (0x1f301a4)
//   r14 = ScaleformSysTexImageLayout* (vtable 0x53aae90, name DLString at +0x38, GPU dims at +0x2c/+0x30)
void PS4_SYSV_ABI OnScaleformSysTexImageCreated(u64 image_base,
                                                const Core::GuestRegisterSnapshot* reg_in) {
    const u64 gnm_addr = g_pending_sf_gnm_addr.exchange(0ull, std::memory_order_acq_rel);
    const u64 img_addr = reg_in->r14;
    if (!IsGuestReadable(img_addr, sizeof(ScaleformSysTexImageLayout))) {
        return;
    }
    auto* img = reinterpret_cast<ScaleformSysTexImageLayout*>(img_addr);
    if (img->vtable != image_base + Vma::Scaleform_SysTexImage_Vtable) {
        return;
    }
    const u64 name_ptr = (img->name_cap >= 8ull)
                             ? img->name_buf_or_ptr
                             : (img_addr + offsetof(ScaleformSysTexImageLayout, name_buf_or_ptr));
    char name_buf[48]{};
    if (!ReadGuestUtf16Ascii(name_ptr, name_buf, sizeof(name_buf))) {
        return;
    }
    u32 slot_index = 0, logical_w = 0, logical_h = 0;
    const TargetKind kind = ClassifyTargetName(name_buf, slot_index, logical_w, logical_h);
    if (kind == TargetKind::Unknown) {
        return;
    }
    const u32 gpu_w = img->size_w;
    const u32 gpu_h = img->size_h;

    if (gnm_addr != 0ull) {
        std::lock_guard<std::mutex> lk(g_registry_mutex);
        auto& entry = GetOrCreateRegistryByNameLocked(name_buf);
        // Clear any stale duplicate ownership of `gnm_addr` on another menu slot whose memory was
        // freed and reassigned to this target.
        for (auto& other : g_registry) {
            if (&other != &entry && other.info.gnm_tex_addr == gnm_addr) {
                other.info.gnm_tex_addr = 0ull;
            }
        }
        entry.info.kind = kind;
        entry.info.slot_index = slot_index;
        entry.info.logical_w = logical_w ? logical_w : gpu_w;
        entry.info.logical_h = logical_h ? logical_h : gpu_h;
        entry.info.gpu_w = gpu_w;
        entry.info.gpu_h = gpu_h;
        entry.info.gnm_tex_addr = gnm_addr;
        RebuildFastAddrSnapshotLocked();
    }

    if (!g_remaster_enabled.load(std::memory_order_relaxed) || kind == TargetKind::RankingBody) {
        return;
    }
    if (logical_w == 0u || logical_h == 0u || (gpu_w <= logical_w && gpu_h <= logical_h)) {
        return;
    }

    img->size_w = logical_w;
    img->size_h = logical_h;

    ScaleformMatrix2F inv_mat{};
    inv_mat.m00 = static_cast<float>(gpu_w) / static_cast<float>(logical_w);
    inv_mat.m11 = static_cast<float>(gpu_h) / static_cast<float>(logical_h);

    using SetMatrixInvFn = void(PS4_SYSV_ABI*)(void* image, const ScaleformMatrix2F* mat,
                                               void* heap);
    const auto set_matrix_inv =
        reinterpret_cast<SetMatrixInvFn>(image_base + Vma::Scaleform_Image_SetMatrixInv);
    set_matrix_inv(img, &inv_mat, nullptr);

    const u32 logged = g_uv_scale_logged_count.fetch_add(1, std::memory_order_relaxed);
    if (logged < 6u || StartsWith(name_buf, "SYSTEX_Menu_ChrMakePreview") ||
        std::strcmp(name_buf, "SYSTEX_Menu_StatusBody") == 0) {
        std::printf("PortraitRemaster: Scaleform UV %s %ux%u -> logical %ux%u (%.2fx, %.2fx, "
                    "gpu_va=0x%llx)\n",
                    name_buf, gpu_w, gpu_h, logical_w, logical_h, inv_mat.m00, inv_mat.m11,
                    static_cast<unsigned long long>(gnm_addr));
    }
}

// Hook 6: LoadGameMenu slot arm post-pad (0x1b405f7, 9-byte NOP immediately after
// `mov word ptr [rbx+0x660], 0x101`).
//   rbx = CSMenuProfileModelRend*, r14 = slot_index (0..9)
// Computes deterministic XXH3-128 over the exact 425 appearance bytes (180 B equip summary +
// 245 B FaceGen/gender). On disk cache hit: loads 512x512 RGBA8, skips FaceGen/3D bake completely
// (`request_flag=0, close_flag=0, ready_flag=1`) for instant Frame-1 display!
void PS4_SYSV_ABI OnProfileSlotPostArm(u64, const Core::GuestRegisterSnapshot* reg_in) {
    if (!g_remaster_enabled.load(std::memory_order_relaxed) ||
        !g_cache_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    const u64 self = reg_in->rbx;
    const u64 slot_u64 = reg_in->r14;
    if (slot_u64 >= 10ull || !IsGuestReadable(self, sizeof(CSMenuModelRendLayout))) {
        return;
    }
    const u32 slot_idx = static_cast<u32>(slot_u64);
    s32 gpu_w_s = 0, gpu_h_s = 0;
    if (!SafeReadS32(self + offsetof(CSMenuModelRendLayout, width), gpu_w_s) ||
        !SafeReadS32(self + offsetof(CSMenuModelRendLayout, height), gpu_h_s) ||
        gpu_w_s != 512 || gpu_h_s != 512) {
        return;
    }
    const u32 gpu_w = static_cast<u32>(gpu_w_s);
    const u32 gpu_h = static_cast<u32>(gpu_h_s);

    // Assemble deterministic 369-byte key: version + dims + 357 boot-invariant appearance bytes.
    std::array<u8, 12u + kProfileEquipHeaderBytes + kProfileEquipIdsBytes + kProfileFaceGenBytes>
        key_buf{};
    std::memcpy(key_buf.data() + 0, &kPortraitCacheVersion, 4);
    std::memcpy(key_buf.data() + 4, &gpu_w, 4);
    std::memcpy(key_buf.data() + 8, &gpu_h, 4);
    std::size_t off = 12u;
    std::memcpy(key_buf.data() + off,
                reinterpret_cast<const void*>(self + kProfileEquipHeaderOffset),
                kProfileEquipHeaderBytes);
    off += kProfileEquipHeaderBytes;
    std::memcpy(key_buf.data() + off,
                reinterpret_cast<const void*>(self + kProfileEquipIdsOffset),
                kProfileEquipIdsBytes);
    off += kProfileEquipIdsBytes;
    std::memcpy(key_buf.data() + off,
                reinterpret_cast<const void*>(self + kProfileFaceGenOffset),
                kProfileFaceGenBytes);

    const XXH128_hash_t h = XXH3_128bits(key_buf.data(), key_buf.size());
    const u64 hash_hi = h.high64;
    const u64 hash_lo = h.low64;

    // Fast path: check in-memory decoded payload first before touching disk.
    std::shared_ptr<const std::vector<u8>> pixels;
    {
        std::lock_guard<std::mutex> lk(g_cache_mutex);
        const auto& cur = g_profile_cache[slot_idx];
        if (cur.rgba_pixels && cur.hash_hi == hash_hi && cur.hash_lo == hash_lo &&
            cur.width == gpu_w && cur.height == gpu_h) {
            pixels = cur.rgba_pixels;
        }
    }
    if (!pixels) {
        LoadPortraitFromDisk(hash_hi, hash_lo, gpu_w, gpu_h, pixels);
    }

    const u32 gen = g_cache_gen_counter.fetch_add(1u, std::memory_order_acq_rel);
    if (pixels && PublishOffscreenTexToRepo(self)) {
        {
            std::lock_guard<std::mutex> lk(g_cache_mutex);
            auto& entry = g_profile_cache[slot_idx];
            entry.hash_hi = hash_hi;
            entry.hash_lo = hash_lo;
            entry.width = gpu_w;
            entry.height = gpu_h;
            entry.cache_gen = gen;
            entry.want_save = false;
            entry.rgba_pixels = std::move(pixels);
        }
        g_profile_ssaa_complete[slot_idx].store(true, std::memory_order_release);
        g_profile_bake_gen[slot_idx].fetch_add(1u, std::memory_order_release);

        // Skip FaceGen & 3D offscreen bake completely: TexRepository now exposes the 512x512
        // handle immediately so Scaleform binds it on Frame 1 and PortraitStudio uploads the
        // cached 16x SSAA pixels directly!
        *reinterpret_cast<u8*>(self + offsetof(CSMenuModelRendLayout, request_flag)) = 0u;
        *reinterpret_cast<u8*>(self + offsetof(CSMenuModelRendLayout, close_flag)) = 0u;
        *reinterpret_cast<u8*>(self + offsetof(CSMenuModelRendLayout, ready_flag)) = 1u;

        std::printf("PortraitCache: HIT slot %u (%016llx%016llx, %ux%u -> instant Frame-1 load)\n",
                    slot_idx, static_cast<unsigned long long>(hash_hi),
                    static_cast<unsigned long long>(hash_lo), gpu_w, gpu_h);
    } else {
        {
            std::lock_guard<std::mutex> lk(g_cache_mutex);
            auto& entry = g_profile_cache[slot_idx];
            entry.hash_hi = hash_hi;
            entry.hash_lo = hash_lo;
            entry.width = gpu_w;
            entry.height = gpu_h;
            entry.cache_gen = gen;
            entry.want_save = true;
            entry.rgba_pixels.reset();
        }
        std::printf("PortraitCache: MISS slot %u (%016llx%016llx, %ux%u -> 16x SSAA bake)\n",
                    slot_idx, static_cast<unsigned long long>(hash_hi),
                    static_cast<unsigned long long>(hash_lo), gpu_w, gpu_h);
    }
}

// Hook 7: FEChrMakeMenu::StepCamera (0x1b07870)
//   rdi = FEChrMakeMenu* (preview_models[4] at +0xac8..+0xae0)
// Injects 1:1 mouse orbit, 0-latency wheel zoom, and middle-click camera reset directly via
// FromSoftware's native CSMenuAsmModelRend::Rotate (0x1db2780), Zoom (0x1db2990), and
// ResetCamera (0x1db1730), completely bypassing PS4 digital right-stick thresholds.
void PS4_SYSV_ABI OnChrMakeStepCamera(u64 image_base,
                                      const Core::GuestRegisterSnapshot* reg_in) {
    const u64 menu = reg_in->rdi;
    if (!IsGuestReadable(menu, sizeof(FEChrMakeMenuLayout))) {
        return;
    }
    const TimePoint now = Clock::now();
    const s64 now_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    g_chrmake_active_ms.store(now_ms, std::memory_order_relaxed);

    const bool do_reset = g_chrmake_reset_req.exchange(false, std::memory_order_acq_rel);
    const float dx_stage =
        static_cast<float>(g_chrmake_rot_dx_fp.exchange(0, std::memory_order_acq_rel)) * 1e-4f;
    const float dy_stage =
        static_cast<float>(g_chrmake_rot_dy_fp.exchange(0, std::memory_order_acq_rel)) * 1e-4f;
    const float pan_dx_stage =
        static_cast<float>(g_chrmake_pan_dx_fp.exchange(0, std::memory_order_acq_rel)) * 1e-4f;
    const float pan_dy_stage =
        static_cast<float>(g_chrmake_pan_dy_fp.exchange(0, std::memory_order_acq_rel)) * 1e-4f;
    const float wheel_notches =
        static_cast<float>(g_chrmake_zoom_notch_fp.exchange(0, std::memory_order_acq_rel)) * 1e-4f;

    const bool do_rot = !do_reset && (std::fabs(dx_stage) > 1e-4f || std::fabs(dy_stage) > 1e-4f);
    const bool do_pan =
        !do_reset && (std::fabs(pan_dx_stage) > 1e-4f || std::fabs(pan_dy_stage) > 1e-4f);
    const bool do_zoom = !do_reset && (std::fabs(wheel_notches) > 1e-4f);
    if (!do_reset && !do_rot && !do_pan && !do_zoom) {
        return;
    }

    // Respect the user's Mouse Sensitivity setting (`mouse_sensitivity`, default 1.0).
    // CSMenuAsmModelRend::Rotate multiplies both inputs by 1.5f internally (0x4928dfc):
    //   0.0165 * 1.5 = 0.02475 rad/stage-px -> ~127 px = 180 deg, ~254 px = full 360 deg.
    //   0.0115 * 1.5 = 0.01725 rad/stage-px -> responsive vertical tilt within table pitch bounds.
    const float user_sens = std::clamp(
        BbSettings::Get().mouse_sensitivity.load(std::memory_order_relaxed), 0.25f, 4.0f);
    constexpr float kYawRadPerStagePx = 0.0165f;
    constexpr float kPitchRadPerStagePx = 0.0115f;
    const float dyaw = dx_stage * kYawRadPerStagePx * user_sens;
    const float dpitch = dy_stage * kPitchRadPerStagePx * user_sens;

    using ResetFn = void(PS4_SYSV_ABI*)(void* self);
    using RotateFn = void(PS4_SYSV_ABI*)(void* self, float dyaw, float dpitch);
    const auto reset_fn =
        reinterpret_cast<ResetFn>(image_base + Vma::CSMenuAsmModelRend_ResetCam);
    const auto rotate_fn =
        reinterpret_cast<RotateFn>(image_base + Vma::CSMenuAsmModelRend_Rotate);

    for (std::size_t i = 0; i < 4; ++i) {
        u64 model = 0;
        if (!SafeReadU64(menu + offsetof(FEChrMakeMenuLayout, preview_models) + i * sizeof(u64),
                         model) ||
            !IsGuestReadable(model, sizeof(CSMenuAsmModelRendCameraLayout))) {
            continue;
        }
        u64 offscreen = 0;
        if (!SafeReadU64(model + offsetof(CSMenuAsmModelRendCameraLayout, offscreen), offscreen) ||
            !IsGuestReadable(offscreen, 0x38ull)) {
            continue;
        }
        u64 cam_owner = 0, cam_arg = 0, cam_obj = 0;
        if (!SafeReadU64(offscreen + 0x20, cam_owner) ||
            !SafeReadU64(offscreen + 0x28, cam_arg) ||
            !SafeReadU64(offscreen + 0x30, cam_obj) || cam_owner < 0x10000ull ||
            cam_obj < 0x10000ull) {
            continue;
        }
        if (do_reset) {
            reset_fn(reinterpret_cast<void*>(model));
            continue;
        }
        bool matrix_dirty = false;
        if (do_pan) {
            s32 tbl_s = 0, cam_s = 0;
            if (SafeReadS32(model + offsetof(CSMenuAsmModelRendCameraLayout, table_index), tbl_s) &&
                SafeReadS32(model + offsetof(CSMenuAsmModelRendCameraLayout, cam_index), cam_s) &&
                tbl_s >= 0 && tbl_s < 6 && cam_s >= 0 && cam_s < 2) {
                ChrMakeTargetPanInput pan{};
                std::memcpy(pan.target,
                            reinterpret_cast<const void*>(
                                model + offsetof(CSMenuAsmModelRendCameraLayout, target)),
                            sizeof(pan.target));
                std::memcpy(pan.base_target, pan.target, sizeof(pan.base_target));
                const u64 base_addr = image_base + Vma::AsmModelTableBss +
                                      static_cast<u64>(tbl_s) * 0x78ull +
                                      static_cast<u64>(cam_s) * 0x10ull + 0x14ull;
                if (IsGuestReadable(base_addr, sizeof(pan.base_target))) {
                    float tbl_target[3]{};
                    std::memcpy(tbl_target, reinterpret_cast<const void*>(base_addr),
                                sizeof(tbl_target));
                    if (std::isfinite(tbl_target[0]) && std::isfinite(tbl_target[1]) &&
                        std::isfinite(tbl_target[2])) {
                        std::memcpy(pan.base_target, tbl_target, sizeof(pan.base_target));
                    }
                }
                const u64 mat_addr = model + offsetof(CSMenuAsmModelRendCameraLayout, cam_matrix);
                std::memcpy(pan.cam_right, reinterpret_cast<const void*>(mat_addr),
                            sizeof(pan.cam_right));
                std::memcpy(pan.cam_up, reinterpret_cast<const void*>(mat_addr + 0x10ull),
                            sizeof(pan.cam_up));
                std::memcpy(&pan.fov_y_rad,
                            reinterpret_cast<const void*>(
                                model + offsetof(CSMenuAsmModelRendCameraLayout, fov_y_rad)),
                            sizeof(float));
                const u64 dist_addr = model + offsetof(CSMenuAsmModelRendCameraLayout, cam_params) +
                                      static_cast<u64>(cam_s) * 12ull;
                std::memcpy(&pan.dist, reinterpret_cast<const void*>(dist_addr), sizeof(float));
                pan.dx_stage = pan_dx_stage;
                pan.dy_stage = pan_dy_stage;
                pan.sensitivity = user_sens;

                const auto new_target = ComputeChrMakeTargetPan(pan);
                std::memcpy(reinterpret_cast<void*>(
                                model + offsetof(CSMenuAsmModelRendCameraLayout, target)),
                            new_target.data(), sizeof(new_target));
                matrix_dirty = true;
            }
        }
        if (do_zoom) {
            // Update orbit distance directly with 2x expanded [d_min * 0.5, d_max * 2.0] limits
            // (CSMenuAsmModelRend::Zoom at 0x1db2990 clamps strictly to [d_min, d_max], whereas
            // CSMenuAsmModelRend::Rotate at 0x1db2780 rebuilds the camera matrix via 0x1db2d00
            // without clamping dist, keeping AsmModelTableBss untouched for ResetCamera).
            s32 tbl_s = 0, cam_s = 0;
            if (SafeReadS32(model + offsetof(CSMenuAsmModelRendCameraLayout, table_index), tbl_s) &&
                SafeReadS32(model + offsetof(CSMenuAsmModelRendCameraLayout, cam_index), cam_s) &&
                tbl_s >= 0 && tbl_s < 6 && cam_s >= 0 && cam_s < 2) {
                float d_min = 0.8f, d_max = 2.3f;
                const u64 entry =
                    image_base + Vma::AsmModelTableBss + static_cast<u64>(tbl_s) * 0x78ull;
                const u64 min_addr = entry + static_cast<u64>(cam_s) * 4ull + 0x54ull;
                const u64 max_addr = entry + static_cast<u64>(cam_s) * 4ull + 0x5cull;
                if (IsGuestReadable(min_addr, 4) && IsGuestReadable(max_addr, 4)) {
                    std::memcpy(&d_min, reinterpret_cast<const void*>(min_addr), sizeof(float));
                    std::memcpy(&d_max, reinterpret_cast<const void*>(max_addr), sizeof(float));
                }
                const u64 dist_addr = model + offsetof(CSMenuAsmModelRendCameraLayout, cam_params) +
                                      static_cast<u64>(cam_s) * 12ull;
                float cur_dist = d_min;
                std::memcpy(&cur_dist, reinterpret_cast<const void*>(dist_addr), sizeof(float));
                const float next_dist = ComputeChrMakeZoomDist(cur_dist, d_min, d_max, wheel_notches);
                if (std::fabs(next_dist - cur_dist) > 1e-6f) {
                    std::memcpy(reinterpret_cast<void*>(dist_addr), &next_dist, sizeof(float));
                    matrix_dirty = true;
                }
            }
        }
        if (do_rot) {
            rotate_fn(reinterpret_cast<void*>(model), dyaw, dpitch);
            matrix_dirty = false;
        }
        if (matrix_dirty) {
            // Rebuild camera matrix around the shifted target (+0x808) & expanded dist (+0x880)
            // without clamping dist back to [d_min, d_max].
            rotate_fn(reinterpret_cast<void*>(model), 0.0f, 0.0f);
        }
    }
}

// Hook 8: FormatKeyGuideHtml (0x1adf0d0)
//   rsi = KeyGuideList* (16 entries x 0x88 bytes, count at +0x888)
// Detects Character Creation preview guides (containing KG_RS Rotate + combined KG_L2/KG_R2 Zoom)
// and appends native KBM prompts for MMB-drag Move (KG_LS -> MiddleDrag) and MMB-click Reset
// (KG_R3 -> Middle) whenever not already present.
void PS4_SYSV_ABI OnFormatKeyGuideHtml(u64 /*image_base*/,
                                       const Core::GuestRegisterSnapshot* reg_in) {
    // KeyGuideList lives on the calling thread's stack (`UpdatePageButtonGuide` [rbp - 0x8f8]),
    // which is outside PS4 dmem/flexible memory (`runtime_memory_is_mapped` returns 0 for thread
    // stacks). Validate canonical pointer + 8-byte alignment directly; FormatKeyGuideHtml itself
    // immediately dereferences `rsi` on the same thread.
    const u64 list_addr = reg_in->rsi;
    if (list_addr < 0x10000ull || (list_addr >> 48) != 0ull || (list_addr & 7ull) != 0ull) {
        return;
    }
    auto& list = *reinterpret_cast<KeyGuideListLayout*>(list_addr);
    const bool is_kbm = runtime_pad_prompt_device() == 2;
    const bool ru_fallback = BbSettings::GameLanguage() == BbSettings::MenuLanguage::Russian;
    if (AugmentChrMakeKeyGuideList(list, is_kbm, ru_fallback)) {
        // Also prime ChrMake preview activity on frame 0 (before the first StepCamera tick)
        // so bbport_button_prompts renders LeftDrag / MiddleDrag / Wheel / Middle immediately.
        const s64 now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               Clock::now().time_since_epoch())
                               .count();
        g_chrmake_active_ms.store(now_ms, std::memory_order_relaxed);
    }
}

bool PatchPassMaskWithSsao(u64 image_base) noexcept {
    // 0x1da82aa: 48 c7 45 a8 14 20 42 00   mov QWORD PTR [rbp-0x58], 0x422014
    constexpr std::array<u8, 8> expected{0x48, 0xc7, 0x45, 0xa8, 0x14, 0x20, 0x42, 0x00};
    constexpr std::array<u8, 8> patched{0x48, 0xc7, 0x45, 0xa8, 0x1c, 0x20, 0x42, 0x00};
    const u64 addr = image_base + Vma::CSEzOffscreenRend_PassMaskIm;
    if (std::memcmp(reinterpret_cast<const void*>(addr), expected.data(), expected.size()) != 0) {
        return false;
    }
    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(addr & ~u64(page_size - 1));
    const std::size_t span = (addr + patched.size()) - reinterpret_cast<u64>(page);
    if (mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(addr), patched.data(), patched.size());
    mprotect(page, span, Core::GuestCodeProtection());
    return true;
}

} // namespace

bool RemasterEnabled() noexcept {
    return g_remaster_enabled.load(std::memory_order_relaxed);
}

TargetKind LookupSceneTargetsKind(u64 scene_targets_ptr) noexcept {
    if (scene_targets_ptr == 0ull) {
        return TargetKind::Unknown;
    }
    std::lock_guard<std::mutex> lk(g_registry_mutex);
    for (const auto& e : g_registry) {
        if (e.info.scene_targets == scene_targets_ptr) {
            return e.info.kind;
        }
    }
    return TargetKind::Unknown;
}

bool IsStudioProfileSceneTargets(u64 scene_targets_ptr) noexcept {
    return g_remaster_enabled.load(std::memory_order_relaxed) &&
           LookupSceneTargetsKind(scene_targets_ptr) == TargetKind::Profile;
}

bool HasActiveProfileBake() noexcept {
    return g_active_profile_bakes.load(std::memory_order_acquire) != 0u;
}

bool IsChrMakePreviewActive() noexcept {
    const s64 last_ms = g_chrmake_active_ms.load(std::memory_order_relaxed);
    if (last_ms <= 0) {
        return false;
    }
    const s64 now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                           Clock::now().time_since_epoch())
                           .count();
    return (now_ms - last_ms) <= 250;
}

void AddChrMakeMouseRotate(float dx_stage, float dy_stage) noexcept {
    if (std::isfinite(dx_stage) && dx_stage != 0.0f) {
        const s64 v = static_cast<s64>(std::llround(static_cast<double>(dx_stage) * 10000.0));
        g_chrmake_rot_dx_fp.fetch_add(v, std::memory_order_relaxed);
    }
    if (std::isfinite(dy_stage) && dy_stage != 0.0f) {
        const s64 v = static_cast<s64>(std::llround(static_cast<double>(dy_stage) * 10000.0));
        g_chrmake_rot_dy_fp.fetch_add(v, std::memory_order_relaxed);
    }
}

void AddChrMakeMousePan(float dx_stage, float dy_stage) noexcept {
    if (std::isfinite(dx_stage) && dx_stage != 0.0f) {
        const s64 v = static_cast<s64>(std::llround(static_cast<double>(dx_stage) * 10000.0));
        g_chrmake_pan_dx_fp.fetch_add(v, std::memory_order_relaxed);
    }
    if (std::isfinite(dy_stage) && dy_stage != 0.0f) {
        const s64 v = static_cast<s64>(std::llround(static_cast<double>(dy_stage) * 10000.0));
        g_chrmake_pan_dy_fp.fetch_add(v, std::memory_order_relaxed);
    }
}

void AddChrMakeMouseZoomNotches(float notches) noexcept {
    if (std::isfinite(notches) && notches != 0.0f) {
        const s64 v = static_cast<s64>(std::llround(static_cast<double>(notches) * 10000.0));
        g_chrmake_zoom_notch_fp.fetch_add(v, std::memory_order_relaxed);
    }
}

void RequestChrMakeCameraReset() noexcept {
    g_chrmake_reset_req.store(true, std::memory_order_release);
}

void ClearChrMakeMouseInput() noexcept {
    g_chrmake_rot_dx_fp.store(0, std::memory_order_relaxed);
    g_chrmake_rot_dy_fp.store(0, std::memory_order_relaxed);
    g_chrmake_pan_dx_fp.store(0, std::memory_order_relaxed);
    g_chrmake_pan_dy_fp.store(0, std::memory_order_relaxed);
    g_chrmake_zoom_notch_fp.store(0, std::memory_order_relaxed);
    g_chrmake_reset_req.store(false, std::memory_order_relaxed);
}

void NotifyProfileSsaaComplete(u32 slot_index) noexcept {
    if (slot_index < g_profile_ssaa_complete.size()) {
        g_profile_ssaa_complete[slot_index].store(true, std::memory_order_release);
    }
}

bool HasRegisteredTargets() noexcept {
    return g_has_registered_gpu_targets.load(std::memory_order_acquire);
}

bool IsRegisteredTargetFast(u64 gpu_addr) noexcept {
    if (gpu_addr == 0ull || !g_has_registered_gpu_targets.load(std::memory_order_acquire)) {
        return false;
    }
    const auto& snap = g_fast_snaps[g_fast_snap_idx.load(std::memory_order_acquire) & 3u];
    const u64 h = HashPortraitAddr(gpu_addr);
    const u64 mask = (1ull << ((h >> 52) & 63u)) | (1ull << ((h >> 46) & 63u));
    if ((snap.bloom[(h >> 58) & 3u] & mask) != mask) [[likely]] {
        return false;
    }
    const u32 n = snap.count;
    for (u32 i = 0; i < n; ++i) {
        if (snap.addrs[i] == gpu_addr) {
            return true;
        }
    }
    return false;
}

u32 RegistrationEpoch() noexcept {
    return g_registry_epoch.load(std::memory_order_relaxed);
}

bool LookupTargetByGpuAddr(u64 gpu_addr, RegisteredOffscreenTarget& out) noexcept {
    if (gpu_addr == 0ull) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_registry_mutex);
    for (const auto& e : g_registry) {
        if (e.info.gnm_tex_addr == gpu_addr && e.info.kind != TargetKind::Unknown) {
            out = e.info;
            if (out.kind == TargetKind::Profile && out.slot_index < g_profile_bake_gen.size()) {
                out.bake_generation =
                    g_profile_bake_gen[out.slot_index].load(std::memory_order_acquire);
            }
            return true;
        }
    }
    return false;
}

bool PortraitCacheEnabled() noexcept {
    return g_remaster_enabled.load(std::memory_order_relaxed) &&
           g_cache_enabled.load(std::memory_order_relaxed);
}

bool GetProfileCacheState(u32 slot_index, CachedPortraitPayload& out) noexcept {
    if (slot_index >= g_profile_cache.size() || !PortraitCacheEnabled()) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_cache_mutex);
    out = g_profile_cache[slot_index];
    return (out.hash_hi != 0ull || out.hash_lo != 0ull);
}

void SaveProfilePortraitToDisk(u32 slot_index, u64 hash_hi, u64 hash_lo, u32 width, u32 height,
                               const void* rgba_data, std::size_t rgba_bytes) noexcept {
    if (!PortraitCacheEnabled() || !rgba_data || width == 0u || height == 0u ||
        rgba_bytes != std::size_t(width) * height * 4u) {
        return;
    }
    const auto dir = ResolvePortraitCacheDir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return;
    }

    const u8* raw_ptr = reinterpret_cast<const u8*>(rgba_data);
    uLongf comp_bound = ::compressBound(static_cast<uLong>(rgba_bytes));
    std::vector<u8> comp(comp_bound);
    if (::compress2(comp.data(), &comp_bound, raw_ptr, static_cast<uLong>(rgba_bytes), 4) != Z_OK) {
        return;
    }
    comp.resize(comp_bound);

    PortraitCacheFileHeader hdr{};
    hdr.magic = kPortraitCacheMagic;
    hdr.version = kPortraitCacheVersion;
    hdr.width = width;
    hdr.height = height;
    hdr.raw_bytes = static_cast<u32>(rgba_bytes);
    hdr.comp_bytes = static_cast<u32>(comp_bound);
    hdr.raw_crc32 = static_cast<u32>(
        ::crc32(::crc32(0L, Z_NULL, 0), raw_ptr, static_cast<uInt>(rgba_bytes)));
    hdr.reserved = 0u;

    const std::string hex = FormatHashHex(hash_hi, hash_lo);
    const auto final_path = dir / (hex + ".bbp");
    const auto tmp_path = dir / (hex + ".bbp.tmp");
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out) {
            return;
        }
        out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        out.write(reinterpret_cast<const char*>(comp.data()),
                  static_cast<std::streamsize>(comp.size()));
        out.flush();
        if (!out.good()) {
            std::filesystem::remove(tmp_path, ec);
            return;
        }
    }
    std::filesystem::rename(tmp_path, final_path, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        return;
    }
    PrunePortraitCacheDir(dir);

    if (slot_index < g_profile_cache.size()) {
        auto copy = std::make_shared<std::vector<u8>>(raw_ptr, raw_ptr + rgba_bytes);
        std::lock_guard<std::mutex> lk(g_cache_mutex);
        auto& entry = g_profile_cache[slot_index];
        if (entry.hash_hi == hash_hi && entry.hash_lo == hash_lo) {
            entry.want_save = false;
            entry.rgba_pixels = std::move(copy);
        }
    }

    std::printf("PortraitCache: SAVED slot %u (%s.bbp, %ux%u, %.1f KiB zlib)\n", slot_index,
                hex.c_str(), width, height, static_cast<double>(comp.size()) / 1024.0);
}

void Install(u64 image_base) noexcept {
    if (g_installed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    g_image_base.store(image_base, std::memory_order_release);

    if (const char* env = std::getenv("BB_PORTRAIT_REMASTER"); env && env[0] == '0') {
        g_remaster_enabled.store(false, std::memory_order_release);
    }
    if (const char* env = std::getenv("BB_PORTRAIT_CACHE"); env && env[0] == '0') {
        g_cache_enabled.store(false, std::memory_order_release);
    }
    if (const char* env = std::getenv("BB_PORTRAIT_SSAA"); env && env[0] == '0') {
        g_ssaa_enabled.store(false, std::memory_order_release);
    }
    if (const char* env = std::getenv("BB_PORTRAIT_FIX"); env && env[0] == '0') {
        g_fix_enabled.store(false, std::memory_order_release);
    }

    // Verified exact entry bytes from decrypted PS4 CUSA03173 1.09 eboot.bin.
    constexpr std::array<u8, 6> kOffscreenCtorEntry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    constexpr std::array<u8, 6> kCtorEntry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    constexpr std::array<u8, 6> kUpdateEntry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    constexpr std::array<u8, 6> kInitPlayEntry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56};
    constexpr std::array<u8, 6> kWaitPlayEntry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    constexpr std::array<u8, 7> kPostInitCode{0xc7, 0x40, 0x68, 0x02, 0x00, 0x00, 0x00};
    constexpr std::array<u8, 11> kSfGnmCode{0x48, 0xc7, 0x85, 0xc8, 0xfd, 0xff,
                                            0xff, 0x00, 0x00, 0x00, 0x00};
    constexpr std::array<u8, 10> kSfTexImgCode{0x45, 0x89, 0x66, 0x70, 0x8b,
                                               0x85, 0x20, 0xfb, 0xff, 0xff};
    constexpr std::array<u8, 9> kProfilePostArmNop{0x66, 0x0f, 0x1f, 0x84, 0x00,
                                                   0x00, 0x00, 0x00, 0x00};
    constexpr std::array<u8, 6> kChrMakeCamEntry{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};

    const bool off_ok = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(image_base + Vma::CSEzOffscreenRend_Ctor), kOffscreenCtorEntry, 0,
        OnEzOffscreenRendCtor);
    const bool ctor_ok = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(image_base + Vma::CSMenuModelRend_Ctor), kCtorEntry, 0,
        OnMenuModelRendCtor);
    const bool update_ok = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(image_base + Vma::CSMenuModelRend_Update), kUpdateEntry, 0,
        OnMenuModelRendUpdate);
    const bool init_ok = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(image_base + Vma::CSMenuModelRend_Step_InitPl), kInitPlayEntry, 0,
        OnMenuModelRendStepInitPlay);
    const bool wait_ok = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(image_base + Vma::CSMenuModelRend_Step_WaitPl), kWaitPlayEntry, 0,
        OnMenuModelRendStepWaitPlay);
    const bool post_init_ok = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(image_base + Vma::CSEzOffscreenRend_PostInit), kPostInitCode,
        image_base, OnOffscreenSceneTargetsReady);
    const bool sf_gnm_ok = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(image_base + Vma::Scaleform_SysTexGnmCapture), kSfGnmCode, 0,
        OnScaleformSysTexGnmCapture);
    const bool sf_uv_ok = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(image_base + Vma::Scaleform_SysTexImage_Init), kSfTexImgCode,
        image_base, OnScaleformSysTexImageCreated);
    const bool cache_hook_ok = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(image_base + Vma::LoadGameMenu_ProfilePostArm), kProfilePostArmNop,
        0, OnProfileSlotPostArm);
    const bool chrmake_cam_ok = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(image_base + Vma::FEChrMakeMenu_StepCamera), kChrMakeCamEntry,
        image_base, OnChrMakeStepCamera);
    const bool chrmake_kg_ok = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(image_base + Vma::FormatKeyGuideHtml), kChrMakeCamEntry,
        image_base, OnFormatKeyGuideHtml);

    bool ssao_ok = false;
    if (g_remaster_enabled.load(std::memory_order_relaxed)) {
        ssao_ok = PatchPassMaskWithSsao(image_base);
        g_scaleform_uv_ready.store(sf_uv_ok, std::memory_order_release);
    }

    std::printf(
        "Portrait & ChrMake remaster: facegen_sync=%s (init=%d wait=%d pose_freeze=%d, wallclock+drain), "
        "res_ssaa=%s (off=%d ctor=%d sf_uv=%d sf_gnm=%d), "
        "studio_vs_live=%s (ssao_mask=%d post_init=%d), disk_cache=%s (v%u hook=%d), "
        "chrmake_1to1_cam=%s (kg=%d)\n",
        (g_fix_enabled.load() && init_ok && wait_ok) ? "on" : "off", init_ok ? 1 : 0,
        wait_ok ? 1 : 0, update_ok ? 1 : 0,
        (g_remaster_enabled.load() && ctor_ok && sf_uv_ok)
            ? "on (Profile 512 16xSSAA, Preview 1344 DLAA/TAA, Status 2x)"
            : "off",
        off_ok ? 1 : 0, ctor_ok ? 1 : 0, sf_uv_ok ? 1 : 0, sf_gnm_ok ? 1 : 0,
        (ssao_ok && post_init_ok) ? "on (LoadGame=Studio, ChrMake/Status=LiveSettings)" : "off",
        ssao_ok ? 1 : 0, post_init_ok ? 1 : 0,
        (PortraitCacheEnabled() && cache_hook_ok) ? "on" : "off", kPortraitCacheVersion,
        cache_hook_ok ? 1 : 0,
        chrmake_cam_ok ? "on" : "off", chrmake_kg_ok ? 1 : 0);
}

} // namespace BbPortraitRemaster

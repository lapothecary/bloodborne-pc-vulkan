// SPDX-License-Identifier: GPL-2.0-or-later
// Native offline Character Respec & Origin switcher for Bloodborne 1.09 (CUSA03173).
#include "bbport_respec.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/uio.h>
#include <unistd.h>
#endif

#include "../bbcoop_api.h"
#include "bbport_game_art.h"
#include "bbport_game_menu.h"

extern "C" {
int runtime_file_host_path(const char* guest, char* out, std::size_t size);
int runtime_memory_is_mapped(std::uintptr_t address, std::uint64_t size);
}

#define BB_GAME_ABI __attribute__((sysv_abi))

namespace BbRespec {
namespace {

using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;
using s64 = std::int64_t;

// Verified 8-byte prologues in Bloodborne v1.09 eboot.bin.
constexpr std::array<u8, 8> kPrologueRecalc   = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56};
constexpr std::array<u8, 8> kPrologueAddSouls = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x56, 0x53, 0x48};

constexpr u32 kOriginParamBaseId = 3000u;
constexpr u32 kOriginFmgBaseId   = 402401u;

// Zero thread_local variables (preserves PT_TLS <= 0x124e8).
std::atomic<u64>  g_image_base{0};
std::atomic<u64>  g_image_size{0};
std::atomic<bool> g_hooks_ready{false};
std::atomic<bool> g_has_pending{false};
std::atomic<bool> g_want_refresh{false};

struct PendingRespec {
    Mode mode = Mode::HonestEchoes;
    u8 target_origin = 0;
    std::array<s32, StatCount> target_stats = {10, 10, 10, 10, 10, 10};
};

std::mutex g_req_mutex;
std::optional<PendingRespec> g_pending;

std::mutex g_snap_mutex;
LiveSnapshot g_snapshot{};

std::mutex g_catalog_mutex;
bool g_catalog_loaded = false;
OriginCatalog g_catalog{};

bool IsOnlineBlocked() noexcept {
    return bbcoop_active() != 0 && !BbGameMenu::IsOfflineMode();
}

template <typename T>
bool SafeRead(u64 addr, T& out) noexcept {
    if (addr < 0x10000ull || (addr >> 48) != 0ull) {
        return false;
    }
    const u64 base = g_image_base.load(std::memory_order_acquire);
    const u64 size = g_image_size.load(std::memory_order_acquire);
    const bool in_image =
        (base != 0 && size != 0 && addr >= base && (addr - base) + sizeof(T) <= size);
    if (in_image || runtime_memory_is_mapped(static_cast<std::uintptr_t>(addr), sizeof(T)) != 0) {
        std::memcpy(&out, reinterpret_cast<const void*>(addr), sizeof(T));
        return true;
    }
#ifdef _WIN32
    SIZE_T done = 0;
    return ::ReadProcessMemory(::GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), &out,
                               sizeof(T), &done) &&
           done == sizeof(T);
#else
    struct iovec local_iov{&out, sizeof(T)};
    struct iovec remote_iov{reinterpret_cast<void*>(addr), sizeof(T)};
    return ::process_vm_readv(::getpid(), &local_iov, 1, &remote_iov, 1, 0) ==
           static_cast<ssize_t>(sizeof(T));
#endif
}

template <typename T>
bool SafeReadAt(u64 base, u64 offset, T& out) noexcept {
    return base >= 0x10000ull && SafeRead(base + offset, out);
}

template <typename T>
bool SafeWriteAt(u64 base, u64 offset, const T& val) noexcept {
    if (base < 0x10000ull) {
        return false;
    }
    const u64 addr = base + offset;
    if (addr < 0x10000ull || (addr >> 48) != 0ull) {
        return false;
    }
    // Check address readability first before writing on the game thread.
    T probe{};
    if (!SafeRead(addr, probe)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(addr), &val, sizeof(T));
    return true;
}

bool CheckPrologue(const u8* image, u64 size, u64 vma, const std::array<u8, 8>& expected) noexcept {
    return image && vma + expected.size() <= size &&
           std::memcmp(image + vma, expected.data(), expected.size()) == 0;
}

void SetLastMessage(std::string en, std::string ru, bool is_error) {
    std::scoped_lock lock{g_snap_mutex};
    g_snapshot.last_message_en = std::move(en);
    g_snapshot.last_message_ru = std::move(ru);
    g_snapshot.last_error = is_error;
}

// ---- Read-only BND4 / 64-bit PARAM / 64-bit FMG / DCX parsers ----

template <typename T>
bool ReadBytesAt(std::span<const u8> bytes, std::size_t at, T& out) noexcept {
    if (at > bytes.size() || bytes.size() - at < sizeof(T)) {
        return false;
    }
    std::memcpy(&out, bytes.data() + at, sizeof(T));
    return true;
}

void AppendUtf8(std::string& out, u32 cp) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

std::string ReadUtf16LeString(std::span<const u8> data, std::size_t off) {
    std::string out;
    if (off >= data.size()) {
        return out;
    }
    for (std::size_t p = off; p + 1 < data.size(); p += 2) {
        u16 w = 0;
        std::memcpy(&w, data.data() + p, 2);
        if (w == 0) {
            break;
        }
        if (w >= 0xD800u && w <= 0xDBFFu && p + 3 < data.size()) {
            u16 lo = 0;
            std::memcpy(&lo, data.data() + p + 2, 2);
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                p += 2;
                const u32 cp = 0x10000u + (((static_cast<u32>(w) - 0xD800u) << 10) |
                                           (static_cast<u32>(lo) - 0xDC00u));
                AppendUtf8(out, cp);
                continue;
            }
        }
        AppendUtf8(out, w);
    }
    return out;
}

std::string ReadBnd4Name(std::span<const u8> bnd, std::size_t off, bool is_utf16) {
    std::string out;
    if (off >= bnd.size()) {
        return out;
    }
    if (is_utf16) {
        out = ReadUtf16LeString(bnd, off);
    } else {
        for (std::size_t p = off; p < bnd.size() && bnd[p] != 0; ++p) {
            out.push_back(static_cast<char>(bnd[p]));
        }
    }
    const std::size_t slash = out.find_last_of("/\\");
    return slash == std::string::npos ? out : out.substr(slash + 1);
}

std::unordered_map<std::string, std::span<const u8>> ParseBnd4ByName(std::span<const u8> bnd) {
    std::unordered_map<std::string, std::span<const u8>> files;
    u32 count = 0;
    u64 entry_size = 0;
    if (bnd.size() < 0x40 || std::memcmp(bnd.data(), "BND4", 4) != 0 ||
        !ReadBytesAt(bnd, 0x0C, count) || !ReadBytesAt(bnd, 0x20, entry_size) ||
        entry_size < 0x24 || count > 4096) {
        return files;
    }
    const bool unicode_flag = (bnd[0x31] & 0x01u) != 0;
    for (u32 i = 0; i < count; ++i) {
        const std::size_t e = 0x40 + static_cast<std::size_t>(i) * static_cast<std::size_t>(entry_size);
        u64 size = 0;
        u32 offset = 0;
        u32 name_off = 0;
        if (!ReadBytesAt(bnd, e + 0x08, size) || !ReadBytesAt(bnd, e + 0x18, offset) ||
            !ReadBytesAt(bnd, e + 0x20, name_off) || offset > bnd.size() ||
            size > bnd.size() - offset) {
            continue;
        }
        bool is_utf16 = unicode_flag;
        if (!is_utf16 && name_off + 1 < bnd.size() && bnd[name_off] != 0 && bnd[name_off + 1] == 0) {
            is_utf16 = true;
        }
        std::string name = ReadBnd4Name(bnd, name_off, is_utf16);
        if (!name.empty()) {
            files.emplace(std::move(name), bnd.subspan(offset, static_cast<std::size_t>(size)));
        }
    }
    return files;
}

std::map<u32, std::string> ParseFmg64(std::span<const u8> fmg) {
    std::map<u32, std::string> out;
    u32 group_count = 0;
    u32 str_count = 0;
    u64 str_offs_off = 0;
    if (fmg.size() < 0x28 || !ReadBytesAt(fmg, 0x0C, group_count) ||
        !ReadBytesAt(fmg, 0x10, str_count) || !ReadBytesAt(fmg, 0x18, str_offs_off) ||
        group_count > 65536u || str_offs_off >= fmg.size()) {
        return out;
    }
    std::size_t pos = 0x28;
    for (u32 g = 0; g < group_count && pos + 16 <= fmg.size(); ++g, pos += 16) {
        u32 first_idx = 0, first_id = 0, last_id = 0;
        if (!ReadBytesAt(fmg, pos, first_idx) || !ReadBytesAt(fmg, pos + 4, first_id) ||
            !ReadBytesAt(fmg, pos + 8, last_id) || last_id < first_id) {
            continue;
        }
        const u32 span_len = last_id - first_id + 1u;
        if (span_len > 65536u) {
            continue;
        }
        for (u32 k = 0; k < span_len; ++k) {
            const u64 idx = static_cast<u64>(first_idx) + k;
            if (idx >= str_count) {
                break;
            }
            u64 soff = 0;
            if (!ReadBytesAt(fmg, static_cast<std::size_t>(str_offs_off + idx * 8u), soff) ||
                soff == 0 || soff >= fmg.size()) {
                continue;
            }
            out[first_id + k] = ReadUtf16LeString(fmg, static_cast<std::size_t>(soff));
        }
    }
    return out;
}

struct ParsedParam {
    std::span<const u8> blob;
    std::size_t row_size = 0;
    std::unordered_map<s64, std::size_t> row_offsets;
};

ParsedParam ParseParam64(std::span<const u8> blob) {
    ParsedParam out{};
    out.blob = blob;
    u16 nrows = 0;
    if (blob.size() < 0x40 || !ReadBytesAt(blob, 0x0A, nrows) || nrows == 0) {
        return out;
    }
    const std::size_t table_end = 0x40 + static_cast<std::size_t>(nrows) * 24u;
    if (table_end > blob.size()) {
        return out;
    }
    std::size_t first_off = 0, second_off = 0;
    for (u16 i = 0; i < nrows; ++i) {
        s64 rid = 0, doff = 0;
        const std::size_t rec = 0x40 + static_cast<std::size_t>(i) * 24u;
        if (!ReadBytesAt(blob, rec, rid) || !ReadBytesAt(blob, rec + 8, doff) || doff < 0 ||
            static_cast<std::size_t>(doff) >= blob.size()) {
            continue;
        }
        const auto uoff = static_cast<std::size_t>(doff);
        if (i == 0) {
            first_off = uoff;
        } else if (i == 1) {
            second_off = uoff;
        }
        out.row_offsets[rid] = uoff;
    }
    if (second_off > first_off) {
        out.row_size = second_off - first_off;
    }
    return out;
}

std::vector<u8> LoadGameDcxFile(const char* guest_path) {
    char host_path[1024] = {};
    if (runtime_file_host_path(guest_path, host_path, sizeof(host_path)) != 0 || !host_path[0]) {
        return {};
    }
    std::ifstream f(std::filesystem::u8path(host_path), std::ios::binary | std::ios::ate);
    if (!f) {
        return {};
    }
    const std::streamsize sz = f.tellg();
    if (sz <= 0 || sz > 64 * 1024 * 1024) {
        return {};
    }
    std::vector<u8> raw(static_cast<std::size_t>(sz));
    f.seekg(0, std::ios::beg);
    if (!f.read(reinterpret_cast<char*>(raw.data()), sz)) {
        return {};
    }
    auto inflated = BbGameArt::InflateDcx(raw);
    return inflated ? std::move(*inflated) : std::vector<u8>{};
}

std::string CleanSingleLine(std::string s) {
    for (char& ch : s) {
        if (ch == '\r' || ch == '\n') {
            ch = ' ';
        }
    }
    return s;
}

// ---- Live world pointers ----

struct LivePointers {
    u64 player_game_data = 0;
    u64 local_player = 0;
    u64 chr_data = 0;
    bool in_world = false;
};

LivePointers ReadLivePointers() noexcept {
    LivePointers lp{};
    const u64 base = g_image_base.load(std::memory_order_acquire);
    if (base == 0 || !g_hooks_ready.load(std::memory_order_acquire)) {
        return lp;
    }

    u64 global_state = 0;
    u8 loading_flag = 1;
    if (!SafeRead(base + Vma::GlobalStatePtr, global_state) ||
        !SafeReadAt(global_state, Vma::LoadingFlagOff, loading_flag) || loading_flag != 0) {
        return lp;
    }

    u64 game_data_man = 0;
    if (!SafeRead(base + Vma::GameDataManPtr, game_data_man) ||
        !SafeReadAt(game_data_man, Vma::PlayerGameDataOff, lp.player_game_data) ||
        lp.player_game_data < 0x10000ull) {
        return lp;
    }

    u64 world_chr_man = 0;
    if (!SafeRead(base + Vma::WorldChrManPtr, world_chr_man) ||
        !SafeReadAt(world_chr_man, Vma::LocalPlayerOff, lp.local_player) ||
        lp.local_player < 0x10000ull) {
        return lp;
    }

    u64 modules = 0;
    if (SafeReadAt(lp.local_player, Vma::ChrModulesOff, modules) && modules >= 0x10000ull) {
        (void)SafeReadAt(modules, Vma::ChrDataModuleOff, lp.chr_data);
    }

    lp.in_world = true;
    return lp;
}

void RefreshSnapshotNow(const LivePointers& lp, bool bump_generation) noexcept {
    LiveSnapshot next{};
    {
        std::scoped_lock lock{g_snap_mutex};
        next.last_message_en = g_snapshot.last_message_en;
        next.last_message_ru = g_snapshot.last_message_ru;
        next.last_error = g_snapshot.last_error;
        next.generation = g_snapshot.generation;
    }

    next.hooks_ready = g_hooks_ready.load(std::memory_order_acquire);
    next.online_blocked = IsOnlineBlocked();
    next.in_world = lp.in_world;

    if (lp.in_world) {
        (void)SafeReadAt(lp.player_game_data, Vma::PgdOriginOff, next.origin);
        if (next.origin >= kOriginCount) {
            next.origin = 0;
        }
        (void)SafeReadAt(lp.player_game_data, Vma::PgdSoulLvOff, next.level);
        (void)SafeReadAt(lp.player_game_data, Vma::PgdEchoesOff, next.echoes);
        (void)SafeReadAt(lp.player_game_data, Vma::PgdInsightOff, next.insight);
        (void)SafeReadAt(lp.player_game_data, Vma::PgdVitOff, next.stats[StatVit]);
        (void)SafeReadAt(lp.player_game_data, Vma::PgdEndOff, next.stats[StatEnd]);
        (void)SafeReadAt(lp.player_game_data, Vma::PgdStrOff, next.stats[StatStr]);
        (void)SafeReadAt(lp.player_game_data, Vma::PgdSklOff, next.stats[StatSkl]);
        (void)SafeReadAt(lp.player_game_data, Vma::PgdBltOff, next.stats[StatBlt]);
        (void)SafeReadAt(lp.player_game_data, Vma::PgdArcOff, next.stats[StatArc]);
        (void)SafeReadAt(lp.player_game_data, Vma::PgdBaseMaxHpOff, next.base_max_hp);
        (void)SafeReadAt(lp.player_game_data, Vma::PgdBaseMaxStamOff, next.base_max_stamina);
        if (lp.chr_data >= 0x10000ull) {
            (void)SafeReadAt(lp.chr_data, Vma::ChrHpOff, next.hp);
            (void)SafeReadAt(lp.chr_data, Vma::ChrMaxHpOff, next.max_hp);
            (void)SafeReadAt(lp.chr_data, Vma::ChrStaminaOff, next.stamina);
            (void)SafeReadAt(lp.chr_data, Vma::ChrMaxStaminaOff, next.max_stamina);
        }
    }

    if (bump_generation) {
        next.generation += 1;
    }

    std::scoped_lock lock{g_snap_mutex};
    g_snapshot = std::move(next);
}

void ApplyEchoesDelta(u64 base, u64 local_player, s64 total_delta) noexcept {
    using AddSoulsFn = void(BB_GAME_ABI*)(u64 player, s32 amount, s32 unused, bool apply_mult);
    auto add_souls = reinterpret_cast<AddSoulsFn>(base + Vma::AddSouls);

    // Execute in safe s32 chunks with apply_mult = false so Moon runes do not skew refunds.
    s64 rem = total_delta;
    while (rem != 0) {
        const s64 step = std::clamp<s64>(rem, -500'000'000ll, 500'000'000ll);
        add_souls(local_player, static_cast<s32>(step), 0, false);
        rem -= step;
    }
}

void ExecuteRespec(u64 base, const LivePointers& lp, const PendingRespec& req) noexcept {
    if (IsOnlineBlocked()) {
        SetLastMessage("Respec is disabled while Online Co-op is active.",
                       "Респек отключён во время сетевого коопа.", true);
        return;
    }
    if (!lp.in_world) {
        SetLastMessage("Load into a character first before applying Respec.",
                       "Сначала загрузите персонажа в игровой мир.", true);
        return;
    }

    const OriginCatalog& catalog = GetCatalog();
    if (!catalog.loaded || catalog.origins.size() < kOriginCount) {
        SetLastMessage("Origin data could not be loaded from gameparam.",
                       "Не удалось загрузить данные происхождений из gameparam.", true);
        return;
    }

    // Re-read live values at the exact commit moment to prevent any stale-echoes desync.
    s32 live_level = 0;
    s32 live_echoes = 0;
    s32 old_base_max_hp = 0;
    s32 live_hp = 0;
    if (!SafeReadAt(lp.player_game_data, Vma::PgdSoulLvOff, live_level) ||
        !SafeReadAt(lp.player_game_data, Vma::PgdEchoesOff, live_echoes)) {
        SetLastMessage("Could not read live character stats.",
                       "Не удалось прочитать характеристики персонажа.", true);
        return;
    }
    (void)SafeReadAt(lp.player_game_data, Vma::PgdBaseMaxHpOff, old_base_max_hp);
    if (lp.chr_data >= 0x10000ull) {
        (void)SafeReadAt(lp.chr_data, Vma::ChrHpOff, live_hp);
    }

    const RespecPlan plan = EvaluatePlan(catalog, req.mode, live_level, live_echoes,
                                         req.target_origin, req.target_stats);
    if (!plan.valid) {
        SetLastMessage(plan.error_en, plan.error_ru, true);
        return;
    }

    // Preserve full HP when raising Vitality; otherwise preserve current HP (clamped by engine).
    const s32 target_saved_hp =
        (live_hp >= old_base_max_hp && old_base_max_hp > 0) ? plan.preview_base_hp : live_hp;

    const bool wrote_all =
        SafeWriteAt(lp.player_game_data, Vma::PgdOriginOff, req.target_origin) &&
        SafeWriteAt(lp.player_game_data, Vma::PgdVitOff, req.target_stats[StatVit]) &&
        SafeWriteAt(lp.player_game_data, Vma::PgdEndOff, req.target_stats[StatEnd]) &&
        SafeWriteAt(lp.player_game_data, Vma::PgdStrOff, req.target_stats[StatStr]) &&
        SafeWriteAt(lp.player_game_data, Vma::PgdSklOff, req.target_stats[StatSkl]) &&
        SafeWriteAt(lp.player_game_data, Vma::PgdBltOff, req.target_stats[StatBlt]) &&
        SafeWriteAt(lp.player_game_data, Vma::PgdArcOff, req.target_stats[StatArc]) &&
        SafeWriteAt(lp.player_game_data, Vma::PgdSoulLvOff, plan.new_level);

    if (!wrote_all) {
        SetLastMessage("Failed to write PlayerGameData fields.",
                       "Не удалось записать данные персонажа.", true);
        return;
    }

    if (target_saved_hp > 0) {
        (void)SafeWriteAt(lp.player_game_data, Vma::PgdSavedHpOff, target_saved_hp);
    }

    // Trigger Bloodborne's native derived-stat recalculation & ChrDataModule sync (0x014F54C0).
    using RecalcFn = void(BB_GAME_ABI*)(u64 player_game_data);
    reinterpret_cast<RecalcFn>(base + Vma::RecalcStats)(lp.player_game_data);

    // Apply exact Blood Echoes refund or level-up deduction via native AddSouls (without Moon mult).
    if (plan.echo_delta != 0) {
        const s64 clamped_delta =
            std::clamp<s64>(plan.echo_delta, -static_cast<s64>(live_echoes),
                            static_cast<s64>(kMaxEchoes) - static_cast<s64>(live_echoes));
        if (clamped_delta != 0) {
            ApplyEchoesDelta(base, lp.local_player, clamped_delta);
        }
    }

    const OriginInfo& org = catalog.origins[req.target_origin];
    char buf_en[256];
    char buf_ru[256];
    if (plan.echo_delta > 0) {
        std::snprintf(buf_en, sizeof(buf_en),
                      "Respec applied: %s (BL %d), refunded +%lld Blood Echoes.",
                      org.name_en.c_str(), plan.new_level,
                      static_cast<long long>(plan.echo_delta));
        std::snprintf(buf_ru, sizeof(buf_ru),
                      "Респек применён: %s (Ур. %d), возвращено +%lld отголосков.",
                      org.name_ru.c_str(), plan.new_level,
                      static_cast<long long>(plan.echo_delta));
    } else if (plan.echo_delta < 0) {
        std::snprintf(buf_en, sizeof(buf_en),
                      "Respec applied: %s (BL %d), spent %lld Blood Echoes.",
                      org.name_en.c_str(), plan.new_level,
                      static_cast<long long>(-plan.echo_delta));
        std::snprintf(buf_ru, sizeof(buf_ru),
                      "Респек применён: %s (Ур. %d), потрачено %lld отголосков.",
                      org.name_ru.c_str(), plan.new_level,
                      static_cast<long long>(-plan.echo_delta));
    } else {
        std::snprintf(buf_en, sizeof(buf_en), "Respec applied: %s (BL %d).",
                      org.name_en.c_str(), plan.new_level);
        std::snprintf(buf_ru, sizeof(buf_ru), "Респек применён: %s (Ур. %d).",
                      org.name_ru.c_str(), plan.new_level);
    }
    SetLastMessage(buf_en, buf_ru, false);
}

} // namespace

// ---- Pure math & parsing implementations ----

s64 CostToLevelUp(s32 bl, const LevelCostParams& params) noexcept {
    if (bl < 1 || bl >= kMaxBloodLevel) {
        return 0;
    }
    // Verbatim Bloodborne v1.09 machine formula (eboot.bin 0x169C8F9 + CalcCorrectGraph[200]):
    //   x = float(bl + 81)
    //   t = max(0.0f, x - knee_x)
    //   y = x * x * (coeff_a + t * coeff_c) + coeff_b
    //   return int(y + 0.5f)
    const float x = static_cast<float>(bl + 81);
    const float t = std::max(0.0f, x - params.knee_x);
    const float y = x * x * (params.coeff_a + t * params.coeff_c) + params.coeff_b;
    return static_cast<s64>(y + 0.5f);
}

s64 EchoDeltaBetweenLevels(s32 old_bl, s32 new_bl, const LevelCostParams& params) noexcept {
    if (old_bl == new_bl) {
        return 0;
    }
    s64 total = 0;
    if (new_bl < old_bl) {
        for (s32 lv = new_bl; lv < old_bl; ++lv) {
            total += CostToLevelUp(lv, params);
        }
        return total; // Positive = refund
    }
    for (s32 lv = old_bl; lv < new_bl; ++lv) {
        total += CostToLevelUp(lv, params);
    }
    return -total; // Negative = cost
}

s32 ComputeBaseMaxHp(s32 vit, const HpGraphParams& g) noexcept {
    const float v = std::clamp(static_cast<float>(vit), g.stage_max_val[0], g.stage_max_val[4]);
    std::size_t seg = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        if (v <= g.stage_max_val[i + 1]) {
            seg = i;
            break;
        }
        seg = i;
    }
    const float x0 = g.stage_max_val[seg];
    const float x1 = g.stage_max_val[seg + 1];
    const float y0 = g.stage_max_grow[seg];
    const float y1 = g.stage_max_grow[seg + 1];
    const float adj = g.adj_pt_grow[seg];

    const float denom = std::max(1.0e-6f, x1 - x0);
    const float ratio = std::clamp((v - x0) / denom, 0.0f, 1.0f);
    float growth = ratio;
    if (adj > 0.0f) {
        growth = std::pow(ratio, adj);
    } else if (adj < 0.0f) {
        growth = 1.0f - std::pow(1.0f - ratio, -adj);
    }
    return static_cast<s32>(y0 + (y1 - y0) * growth);
}

s32 ComputeBaseMaxStamina(s32 end) noexcept {
    // Verbatim Bloodborne v1.09 stamina formula from eboot.bin 0x14E916C..0x14E922F:
    //   <= 40: clamp(int(80 + 80 * pow(end / 40, 1.4) + 0.5), 80, 160)
    //   >= 41: + int((end - 40) / 59.0 * 10.0)
    s32 stam = 80;
    if (end > 0) {
        const float ratio = static_cast<float>(end) / 40.0f;
        const float raw = 80.0f + 80.0f * std::pow(ratio, 1.4f) + 0.5f;
        const s32 val = static_cast<s32>(raw);
        if (val >= stam) {
            stam = std::min(val, 160);
        }
        if (end >= 41) {
            const s32 extra = static_cast<s32>((static_cast<float>(end - 40) / 59.0f) * 10.0f);
            stam += extra;
        }
    }
    return stam;
}

RespecPlan EvaluatePlan(const OriginCatalog& catalog, Mode mode, s32 current_level,
                        s32 current_echoes, u8 target_origin,
                        const std::array<s32, StatCount>& target_stats) {
    RespecPlan plan{};
    if (!catalog.loaded || target_origin >= catalog.origins.size()) {
        plan.error_en = "Origin catalog is unavailable.";
        plan.error_ru = "Каталог происхождений недоступен.";
        return plan;
    }

    const OriginInfo& org = catalog.origins[target_origin];
    s32 stat_sum = 0;
    for (std::size_t i = 0; i < StatCount; ++i) {
        if (target_stats[i] < org.base_stats[i] || target_stats[i] > kMaxStatValue) {
            plan.error_en = "All attributes must stay between the selected Origin minimum and 99.";
            plan.error_ru = "Все характеристики должны быть в пределах от базы происхождения до 99.";
            return plan;
        }
        stat_sum += target_stats[i];
    }

    const s32 new_level = stat_sum - 50;
    if (new_level < org.base_level || new_level > kMaxBloodLevel) {
        plan.error_en = "Resulting Blood Level is out of valid bounds.";
        plan.error_ru = "Итоговый уровень крови выходит за допустимые границы.";
        return plan;
    }

    plan.new_level = new_level;
    plan.points_remaining = current_level - new_level;
    plan.preview_base_hp = ComputeBaseMaxHp(target_stats[StatVit], catalog.hp_graph);
    plan.preview_base_stamina = ComputeBaseMaxStamina(target_stats[StatEnd]);

    if (mode == Mode::FreeEdit) {
        // Free sandbox respec: any Origin and any stats in [OriginBase..99] with 0 Echoes touched.
        plan.echo_delta = 0;
        plan.valid = true;
        return plan;
    }

    // Mode::HonestEchoes: 0 Echoes at same BL, exact refund on drop, exact level-up cost on raise.
    plan.echo_delta = EchoDeltaBetweenLevels(current_level, new_level, catalog.level_cost);
    if (plan.echo_delta < 0 && -plan.echo_delta > static_cast<s64>(current_echoes)) {
        char e[160], r[160];
        std::snprintf(e, sizeof(e), "Need %lld Blood Echoes (you have %d).",
                      static_cast<long long>(-plan.echo_delta), current_echoes);
        std::snprintf(r, sizeof(r), "Нужно %lld отголосков крови (у вас %d).",
                      static_cast<long long>(-plan.echo_delta), current_echoes);
        plan.error_en = e;
        plan.error_ru = r;
        return plan;
    }

    plan.valid = true;
    return plan;
}

OriginCatalog BuildCatalogFromBuffers(std::span<const u8> gameparam_bnd,
                                      std::span<const u8> en_menu_bnd,
                                      std::span<const u8> ru_menu_bnd) {
    OriginCatalog cat{};
    const auto gp = ParseBnd4ByName(gameparam_bnd);
    const auto ci_it = gp.find("CharaInitParam.param");
    if (ci_it == gp.end()) {
        return cat;
    }
    const ParsedParam ci = ParseParam64(ci_it->second);
    if (ci.row_size < 0xD0) {
        return cat;
    }

    // Parse CalcCorrectGraph rows 100 (VIT -> HP) and 200 (Level-up Blood Echoes cost).
    if (const auto cc_it = gp.find("CalcCorrectGraph.param"); cc_it != gp.end()) {
        const ParsedParam cc = ParseParam64(cc_it->second);
        if (cc.row_size >= 0x4C) {
            if (const auto it200 = cc.row_offsets.find(200); it200 != cc.row_offsets.end()) {
                const std::size_t off = it200->second;
                (void)ReadBytesAt(cc.blob, off + 0x3C, cat.level_cost.coeff_a);
                (void)ReadBytesAt(cc.blob, off + 0x40, cat.level_cost.coeff_b);
                (void)ReadBytesAt(cc.blob, off + 0x44, cat.level_cost.coeff_c);
                (void)ReadBytesAt(cc.blob, off + 0x48, cat.level_cost.knee_x);
            }
            if (const auto it100 = cc.row_offsets.find(100); it100 != cc.row_offsets.end()) {
                const std::size_t off = it100->second;
                for (std::size_t i = 0; i < 5; ++i) {
                    (void)ReadBytesAt(cc.blob, off + i * 4u, cat.hp_graph.stage_max_val[i]);
                    (void)ReadBytesAt(cc.blob, off + 20u + i * 4u, cat.hp_graph.stage_max_grow[i]);
                    (void)ReadBytesAt(cc.blob, off + 40u + i * 4u, cat.hp_graph.adj_pt_grow[i]);
                }
            }
        }
    }

    // Parse localized Origin names & descriptions (SP_メニューテキスト.fmg / SP_一行ヘルプ.fmg).
    auto load_menu_fmgs = [](std::span<const u8> menu_bnd, std::map<u32, std::string>& names,
                             std::map<u32, std::string>& descs) {
        if (menu_bnd.empty()) {
            return;
        }
        const auto files = ParseBnd4ByName(menu_bnd);
        for (const auto& [fname, blob] : files) {
            if (fname.size() < 4 || fname.substr(fname.size() - 4) != ".fmg") {
                continue;
            }
            auto parsed = ParseFmg64(blob);
            if (parsed.find(kOriginFmgBaseId) != parsed.end()) {
                // Distinguish short title FMG (SP_メニューテキスト) from multi-word help FMG.
                const std::string& sample = parsed[kOriginFmgBaseId];
                if (sample.find('\n') != std::string::npos || sample.size() > 36) {
                    if (descs.empty()) {
                        descs = std::move(parsed);
                    }
                } else if (names.empty()) {
                    names = std::move(parsed);
                }
            }
        }
    };

    std::map<u32, std::string> en_names, en_descs, ru_names, ru_descs;
    load_menu_fmgs(en_menu_bnd, en_names, en_descs);
    load_menu_fmgs(ru_menu_bnd, ru_names, ru_descs);

    cat.origins.reserve(kOriginCount);
    for (u8 idx = 0; idx < kOriginCount; ++idx) {
        const auto rit = ci.row_offsets.find(static_cast<s64>(kOriginParamBaseId + idx));
        if (rit == ci.row_offsets.end()) {
            return OriginCatalog{};
        }
        const std::size_t off = rit->second;
        u16 soul_lv = 10;
        u8 vit = 10, end = 10, str = 10, skl = 10, blt = 10, arc = 10;
        if (!ReadBytesAt(ci.blob, off + 0xC0, soul_lv) ||
            !ReadBytesAt(ci.blob, off + 0xC2, vit) ||
            !ReadBytesAt(ci.blob, off + 0xC3, end) ||
            !ReadBytesAt(ci.blob, off + 0xC5, str) ||
            !ReadBytesAt(ci.blob, off + 0xC6, skl) ||
            !ReadBytesAt(ci.blob, off + 0xC7, blt) ||
            !ReadBytesAt(ci.blob, off + 0xC8, arc)) {
            return OriginCatalog{};
        }

        OriginInfo info{};
        info.index = idx;
        info.base_level = static_cast<s32>(soul_lv);
        info.base_stats = {vit, end, str, skl, blt, arc};

        const u32 fmg_id = kOriginFmgBaseId + idx;
        if (const auto it = en_names.find(fmg_id); it != en_names.end() && !it->second.empty()) {
            info.name_en = it->second;
        } else {
            info.name_en = "Origin #" + std::to_string(idx + 1);
        }
        if (const auto it = ru_names.find(fmg_id); it != ru_names.end() && !it->second.empty()) {
            info.name_ru = it->second;
        } else {
            info.name_ru = info.name_en;
        }
        if (const auto it = en_descs.find(fmg_id); it != en_descs.end()) {
            info.desc_en = CleanSingleLine(it->second);
        }
        if (const auto it = ru_descs.find(fmg_id); it != ru_descs.end()) {
            info.desc_ru = CleanSingleLine(it->second);
        }
        cat.origins.push_back(std::move(info));
    }

    cat.loaded = (cat.origins.size() == kOriginCount);
    return cat;
}

// ---- Public runtime API ----

void PatchImage(unsigned char* image, u64 size) {
    g_image_base.store(reinterpret_cast<u64>(image), std::memory_order_release);
    g_image_size.store(size, std::memory_order_release);
    const bool ok = CheckPrologue(image, size, Vma::RecalcStats, kPrologueRecalc) &&
                    CheckPrologue(image, size, Vma::AddSouls, kPrologueAddSouls);
    g_hooks_ready.store(ok, std::memory_order_release);
    std::fprintf(stderr, "[bb-respec] 1.09 hooks %s (base=0x%llx)\n",
                 ok ? "verified" : "MISMATCH — disabled",
                 static_cast<unsigned long long>(reinterpret_cast<u64>(image)));
}

bool NeedsTick() noexcept {
    return g_has_pending.load(std::memory_order_relaxed) ||
           g_want_refresh.load(std::memory_order_relaxed);
}

void RequestSnapshotRefresh() noexcept {
    g_want_refresh.store(true, std::memory_order_release);
}

void TickOnGameThread() noexcept {
    const u64 base = g_image_base.load(std::memory_order_acquire);
    if (base == 0 || !g_hooks_ready.load(std::memory_order_acquire)) {
        g_has_pending.store(false, std::memory_order_relaxed);
        g_want_refresh.store(false, std::memory_order_relaxed);
        return;
    }

    const LivePointers lp = ReadLivePointers();
    bool applied = false;

    if (g_has_pending.exchange(false, std::memory_order_acq_rel)) {
        std::optional<PendingRespec> req;
        {
            std::scoped_lock lock{g_req_mutex};
            req = g_pending;
            g_pending.reset();
        }
        if (req.has_value()) {
            ExecuteRespec(base, lp, *req);
            applied = true;
        }
    }

    if (applied || g_want_refresh.exchange(false, std::memory_order_acq_rel)) {
        RefreshSnapshotNow(lp, applied);
    }
}

const OriginCatalog& GetCatalog() {
    std::scoped_lock lock{g_catalog_mutex};
    if (g_catalog_loaded) {
        return g_catalog;
    }
    g_catalog_loaded = true;
    const auto gp = LoadGameDcxFile("/app0/dvdroot_ps4/param/gameparam/gameparam.parambnd.dcx");
    const auto en_menu = LoadGameDcxFile("/app0/dvdroot_ps4/msg/engus/menu.msgbnd.dcx");
    const auto ru_menu = LoadGameDcxFile("/app0/dvdroot_ps4/msg/rusru/menu.msgbnd.dcx");
    if (!gp.empty()) {
        g_catalog = BuildCatalogFromBuffers(gp, en_menu, ru_menu);
        std::fprintf(stderr, "[bb-respec] loaded %zu Origins from local gameparam\n",
                     g_catalog.origins.size());
    }
    return g_catalog;
}

bool QueueApplyRespec(Mode mode, u8 target_origin, const std::array<s32, StatCount>& target_stats) {
    if (IsOnlineBlocked()) {
        SetLastMessage("Respec is disabled while Online Co-op is active.",
                       "Респек отключён во время сетевого коопа.", true);
        return false;
    }
    if (!g_hooks_ready.load(std::memory_order_acquire)) {
        SetLastMessage("Respec is unavailable for this game binary.",
                       "Респек недоступен для данной версии игры.", true);
        return false;
    }
    {
        std::scoped_lock lock{g_req_mutex};
        g_pending = PendingRespec{mode, target_origin, target_stats};
    }
    g_has_pending.store(true, std::memory_order_release);
    return true;
}

LiveSnapshot GetSnapshot() {
    std::scoped_lock lock{g_snap_mutex};
    LiveSnapshot s = g_snapshot;
    s.hooks_ready = g_hooks_ready.load(std::memory_order_acquire);
    s.online_blocked = IsOnlineBlocked();
    return s;
}

} // namespace BbRespec

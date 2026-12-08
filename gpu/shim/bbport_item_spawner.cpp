// SPDX-License-Identifier: GPL-2.0-or-later
// Native offline Item Spawner (Level 1) for Bloodborne 1.09.
#include "bbport_item_spawner.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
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
#include "bbport_item_names.h"

extern "C" {
int runtime_file_host_path(const char* guest, char* out, std::size_t size);
int runtime_memory_is_mapped(std::uintptr_t address, std::uint64_t size);
}

#define BB_GAME_ABI __attribute__((sysv_abi))

namespace BbItemSpawner {
namespace {

using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;
using s64 = std::int64_t;

constexpr u32 kWeaponCategory = 0x00000000u;
constexpr u32 kArmorCategory  = 0x10000000u;
constexpr u32 kGoodsCategory  = 0x40000000u;
constexpr u32 kGoodsHandle    = 0xB0000000u;
constexpr u32 kGaitemBit      = 0x00800000u;
constexpr s32 kMaxEchoes      = 999'999'999;

// Verified 8-byte prologues in Bloodborne v1.09 eboot.bin.
constexpr std::array<u8, 8> kPrologueR15R14 = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56};
constexpr std::array<u8, 8> kPrologueR14Rbx = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x56, 0x53, 0x48};

// Zero thread_local variables (strictly preserves PT_TLS <= 0x124e8 ceiling).
std::atomic<u64>  g_image_base{0};
std::atomic<u64>  g_image_size{0};
std::atomic<bool> g_hooks_ready{false};
std::atomic<bool> g_has_pending{false};

struct SpawnRequest {
    enum class Kind : u8 { Item = 0, Echoes, CustomGem };
    Kind kind = Kind::Item;
    Category category = Category::Consumables;
    u32 raw_id = 0;
    u32 count = 1;
    u8 upgrade_level = 0;
    s32 echoes_amount = 0;
    u32 gem_shape_mask = 0;
    std::array<s32, 6> gem_effects = {-1, -1, -1, -1, -1, -1};
    std::string label_en;
    std::string label_ru;
};

std::mutex g_queue_mutex;
std::deque<SpawnRequest> g_queue;

std::mutex g_status_mutex;
std::string g_last_msg_en;
std::string g_last_msg_ru;
bool g_last_error = false;

std::mutex g_catalog_mutex;
bool g_catalog_initialized = false;
std::vector<CatalogEntry> g_catalog;

void SetLastMessage(std::string en, std::string ru, bool is_error) {
    std::scoped_lock lock{g_status_mutex};
    g_last_msg_en = std::move(en);
    g_last_msg_ru = std::move(ru);
    g_last_error = is_error;
}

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
    // Fast path: inside loaded eboot.bin image (globals/vtables) or guest direct/flexible pool.
    const bool in_image =
        (base != 0 && size != 0 && addr >= base && (addr - base) + sizeof(T) <= size);
    if (in_image || runtime_memory_is_mapped(static_cast<std::uintptr_t>(addr), sizeof(T)) != 0) {
        std::memcpy(&out, reinterpret_cast<const void*>(addr), sizeof(T));
        return true;
    }
    // Safe fallback for objects allocated outside the PS4 direct/flexible pool (host heap/mmap).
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
    if (base < 0x10000ull) {
        return false;
    }
    return SafeRead(base + offset, out);
}

bool CheckPrologue(const u8* image, u64 size, u64 vma, const std::array<u8, 8>& expected) noexcept {
    if (!image || vma + expected.size() > size) {
        return false;
    }
    return std::memcmp(image + vma, expected.data(), expected.size()) == 0;
}

struct LivePointers {
    u64 player_game_data = 0;
    u64 map_item_man = 0;
    u64 sprj_gaitem = 0;
    u64 local_player = 0;
    s32 echoes = 0;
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

    u64 map_item_vtable = 0;
    if (!SafeRead(base + Vma::MapItemManPtr, lp.map_item_man) ||
        !SafeRead(lp.map_item_man, map_item_vtable) ||
        map_item_vtable != base + Vma::MapItemManVtable) {
        return lp;
    }

    if (!SafeRead(base + Vma::SprjGaitemPtr, lp.sprj_gaitem) || lp.sprj_gaitem < 0x10000ull) {
        return lp;
    }

    (void)SafeReadAt(lp.player_game_data, Vma::PlayerEchoesOff, lp.echoes);
    lp.in_world = true;
    return lp;
}

bool IsGaitemHandle(u32 handle) noexcept {
    return handle != 0 && (handle & 0xFFFFFFu) != 0xFFFFFFu && (handle & kGaitemBit) != 0;
}

u64 ResolveGaitemObject(u64 base, u64 sprj_gaitem, u32 handle) noexcept {
    if (!IsGaitemHandle(handle) || (handle & 0xFFFFu) == 0xFFFFu) {
        return 0;
    }
    u64 obj = 0;
    if (!SafeReadAt(sprj_gaitem, 8ull + 8ull * (handle & 0xFFFFu), obj) || obj < 0x10000ull) {
        return 0;
    }
    u64 vtable = 0;
    u32 stored_handle = 0;
    if (!SafeRead(obj, vtable) || !SafeReadAt(obj, 8, stored_handle) || stored_handle != handle) {
        return 0;
    }
    if (vtable != base + Vma::GaitemVtableWeapon && vtable != base + Vma::GaitemVtableArmor &&
        vtable != base + Vma::GaitemVtableGem) {
        return 0;
    }
    return obj;
}

void ReleaseGaitem(u64 base, u32 handle) noexcept {
    if (handle == 0) {
        return;
    }
    using ReleaseFn = void(BB_GAME_ABI*)(u32*);
    reinterpret_cast<ReleaseFn>(base + Vma::ReleaseGaitem)(&handle);
}

// ---- Read-only BND4 / 64-bit PARAM / DCX parsers ----

template <typename T>
bool ReadBytesAt(std::span<const u8> bytes, std::size_t at, T& out) noexcept {
    if (at > bytes.size() || bytes.size() - at < sizeof(T)) {
        return false;
    }
    std::memcpy(&out, bytes.data() + at, sizeof(T));
    return true;
}

bool IsPlaceholderName(std::string_view name) {
    if (name.empty() || name == "*" || name == " ") {
        return true;
    }
    if (name.find("NOT NEEDED") != std::string_view::npos ||
        name.find("(not needed)") != std::string_view::npos ||
        name.find("НЕ ТРЕБУЕТСЯ") != std::string_view::npos ||
        name.find("не требуется") != std::string_view::npos) {
        return true;
    }
    if (name.size() > 2 && name[0] == 'e' && name[1] == 'n' &&
        std::all_of(name.begin() + 2, name.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return true;
    }
    return false;
}

std::string ReadBnd4Name(std::span<const u8> bnd, std::size_t off, bool unicode) {
    std::string out;
    if (off >= bnd.size()) {
        return out;
    }
    if (unicode) {
        for (std::size_t p = off; p + 1 < bnd.size(); p += 2) {
            u16 ch = 0;
            std::memcpy(&ch, bnd.data() + p, 2);
            if (ch == 0) {
                break;
            }
            if (ch < 0x80) {
                out.push_back(static_cast<char>(ch));
            }
        }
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

struct ParamRow {
    s64 id = 0;
    std::size_t data_offset = 0;
};

struct ParsedParam {
    std::span<const u8> blob;
    std::size_t row_size = 0;
    std::vector<ParamRow> rows;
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
    out.rows.reserve(nrows);
    for (u16 i = 0; i < nrows; ++i) {
        s64 rid = 0, doff = 0;
        const std::size_t rec = 0x40 + static_cast<std::size_t>(i) * 24u;
        if (!ReadBytesAt(blob, rec, rid) || !ReadBytesAt(blob, rec + 8, doff) || doff < 0 ||
            static_cast<std::size_t>(doff) >= blob.size()) {
            continue;
        }
        out.rows.push_back({rid, static_cast<std::size_t>(doff)});
    }
    if (out.rows.size() >= 2 && out.rows[1].data_offset > out.rows[0].data_offset) {
        out.row_size = out.rows[1].data_offset - out.rows[0].data_offset;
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

std::string CleanName(const std::map<u32, std::string>& table, u32 id) {
    const auto it = table.find(id);
    if (it == table.end() || IsPlaceholderName(it->second)) {
        return {};
    }
    return it->second;
}

// ---- Native game-thread execution ----

bool ExecuteItemSpawn(u64 base, const LivePointers& lp, const SpawnRequest& req) noexcept {
    struct GiveEntry {
        u32 handle;
        u32 item_id;
        s32 count;
        s32 extra;
    };
    struct GiveList {
        u32 count;
        GiveEntry entries[6];
    };

    using GiveFn = void(BB_GAME_ABI*)(u64 map_item_man, GiveList* list);
    auto give_items = reinterpret_cast<GiveFn>(base + Vma::GiveItems);

    GiveList list{};
    u32 owned_handle = 0;

    struct GemDropParamRef {
        s32 id = -1;
        u32 pad = 0;
        u64 ptr = 0;
    };
    struct GemDropExtra {
        s32 words[18];
    };
    using GenItemFn = u32*(BB_GAME_ABI*)(u32* out_handle, u64 sprj_gaitem,
                                         const GemDropParamRef* mod,
                                         const GemDropParamRef* dope,
                                         const GemDropExtra* extra_buf, s32 gen_id);

    if (req.category == Category::Weapons) {
        const u32 wep_id = req.raw_id + static_cast<u32>(req.upgrade_level) * 100u;
        const u32 item_id = kWeaponCategory | wep_id;
        // Call Bloodborne's native WeaponGenParam generator (0x01A876D0) so spawned +1..+10
        // weapons have their exact authentic Blood Gem slots unlocked (Normal/Uncanny/Lost).
        // Raw MakeGaitem (0x01A86FF0) leaves all 5 SprjGaitemWepIns gem slots locked (0x80000000).
        GemDropParamRef drop_mod{};
        GemDropParamRef drop_dope{};
        GemDropExtra extra{};
        for (s32& w : extra.words) {
            w = -1;
        }
        reinterpret_cast<GenItemFn>(base + Vma::GenerateWeapon)(
            &owned_handle, lp.sprj_gaitem, &drop_mod, &drop_dope, &extra,
            static_cast<s32>(wep_id));
        if (ResolveGaitemObject(base, lp.sprj_gaitem, owned_handle) == 0) {
            ReleaseGaitem(base, owned_handle);
            owned_handle = 0;
            // Fallback for rare weapons without a WeaponGenParam row.
            using MakeFn = void(BB_GAME_ABI*)(u32* out_handle, u64 sprj_gaitem, const u32* item_id);
            reinterpret_cast<MakeFn>(base + Vma::MakeGaitem)(&owned_handle, lp.sprj_gaitem,
                                                             &item_id);
            if (ResolveGaitemObject(base, lp.sprj_gaitem, owned_handle) == 0) {
                ReleaseGaitem(base, owned_handle);
                return false;
            }
        }
        list.count = 1;
        list.entries[0] = {owned_handle, item_id, 1, -1};
    } else if (req.category == Category::Armor) {
        const u32 item_id = kArmorCategory | req.raw_id;
        using MakeFn = void(BB_GAME_ABI*)(u32* out_handle, u64 sprj_gaitem, const u32* item_id);
        reinterpret_cast<MakeFn>(base + Vma::MakeGaitem)(&owned_handle, lp.sprj_gaitem, &item_id);
        if (ResolveGaitemObject(base, lp.sprj_gaitem, owned_handle) == 0) {
            ReleaseGaitem(base, owned_handle);
            return false;
        }
        list.count = 1;
        list.entries[0] = {owned_handle, item_id, 1, -1};
    } else if (req.category == Category::Runes) {
        // Call Bloodborne's native Gem/Rune generator (0x01A88130) directly with GemGenParam ID
        // so the spawned Caryll Rune has its authentic shape, rank, icon, and effect IDs.
        GemDropParamRef drop_mod{};
        GemDropParamRef drop_dope{};
        GemDropExtra extra{};
        for (s32& w : extra.words) {
            w = -1;
        }
        reinterpret_cast<GenItemFn>(base + Vma::GenerateGem)(
            &owned_handle, lp.sprj_gaitem, &drop_mod, &drop_dope, &extra,
            static_cast<s32>(req.raw_id));
        const u64 gem_obj = ResolveGaitemObject(base, lp.sprj_gaitem, owned_handle);
        u32 gem_item_id = 0;
        if (gem_obj == 0 || !SafeReadAt(gem_obj, 0x0C, gem_item_id) || gem_item_id == 0) {
            ReleaseGaitem(base, owned_handle);
            return false;
        }
        list.count = 1;
        list.entries[0] = {owned_handle, gem_item_id, 1, -1};
    } else {
        // Goods: Consumables, Materials, Chalices, Key Items.
        const u32 clamped = std::clamp<u32>(req.count, 1u, 99u);
        list.count = 1;
        list.entries[0] = {kGoodsHandle | (req.raw_id & 0x007FFFFFu),
                           kGoodsCategory | (req.raw_id & 0x0FFFFFFFu),
                           static_cast<s32>(clamped), -1};
    }

    give_items(lp.map_item_man, &list);
    ReleaseGaitem(base, owned_handle);
    return true;
}

bool ExecuteCustomGemSpawn(u64 base, const LivePointers& lp, const SpawnRequest& req) noexcept {
    if (req.raw_id == 0 || req.gem_shape_mask == 0 || req.gem_effects[0] <= 0) {
        return false;
    }
    const u32 item_id = 0x80000000u | (req.raw_id & 0x0FFFFFFFu);
    u32 owned_handle = 0;
    using MakeFn = void(BB_GAME_ABI*)(u32* out_handle, u64 sprj_gaitem, const u32* item_id);
    reinterpret_cast<MakeFn>(base + Vma::MakeGaitem)(&owned_handle, lp.sprj_gaitem, &item_id);

    const u64 gem_obj = ResolveGaitemObject(base, lp.sprj_gaitem, owned_handle);
    u64 vtable = 0;
    if (gem_obj == 0 || !SafeRead(gem_obj, vtable) || vtable != base + Vma::GaitemVtableGem) {
        ReleaseGaitem(base, owned_handle);
        return false;
    }

    // Populate SprjGaitemGem identically to native CreateGemGaitem (0x01A87E20):
    //   +0x18: u32 flags = 1 (Blood Gem)
    //   +0x1C: u32 shape_mask (0x01/0x02/0x04/0x08/0x3F)
    //   +0x20..+0x34: s32 effects[6] (packed contiguous, unused = -1)
    auto* u32_fields = reinterpret_cast<u32*>(gem_obj + 0x18u);
    u32_fields[0] = 1u;
    u32_fields[1] = req.gem_shape_mask;
    auto* eff_fields = reinterpret_cast<s32*>(gem_obj + 0x20u);
    for (int i = 0; i < 6; ++i) {
        eff_fields[i] = req.gem_effects[i];
    }

    struct GiveEntry {
        u32 handle;
        u32 item_id;
        s32 count;
        s32 extra;
    };
    struct GiveList {
        u32 count;
        GiveEntry entries[6];
    };
    GiveList list{};
    list.count = 1;
    list.entries[0] = {owned_handle, item_id, 1, -1};

    using GiveFn = void(BB_GAME_ABI*)(u64 map_item_man, GiveList* list);
    reinterpret_cast<GiveFn>(base + Vma::GiveItems)(lp.map_item_man, &list);
    ReleaseGaitem(base, owned_handle);
    return true;
}

bool ExecuteEchoesSpawn(u64 base, const LivePointers& lp, s32 amount) noexcept {
    if (amount <= 0) {
        return false;
    }
    const s32 current = std::clamp<s32>(lp.echoes, 0, kMaxEchoes);
    const s32 clamped = std::min<s32>(amount, kMaxEchoes - current);
    if (clamped <= 0) {
        return false;
    }
    u64 player_vtable = 0;
    u64 add_souls_slot = 0;
    if (!SafeRead(lp.local_player, player_vtable) ||
        !SafeReadAt(player_vtable, Vma::PlayerAddSoulsSlot, add_souls_slot) ||
        add_souls_slot != base + Vma::AddSouls) {
        return false;
    }
    using AddSoulsFn = void(BB_GAME_ABI*)(u64 player, s32 delta, s32 unused, bool apply_rates);
    reinterpret_cast<AddSoulsFn>(add_souls_slot)(lp.local_player, clamped, 0, false);
    return true;
}

} // namespace

// ---- UTF-8 lowercase folding (ASCII + Cyrillic) for instant EN/RU search ----

std::string FoldUtf8Lower(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const u8 b0 = static_cast<u8>(text[i]);
        if (b0 < 0x80u) {
            if (b0 >= 'A' && b0 <= 'Z') {
                out.push_back(static_cast<char>(b0 + ('a' - 'A')));
            } else {
                out.push_back(static_cast<char>(b0));
            }
            ++i;
            continue;
        }
        // Cyrillic uppercase in UTF-8:
        //   U+0401 (Ё) = D0 81       -> U+0451 (ё) = D1 91
        //   U+0410..U+041F (А..П) = D0 90..9F -> U+0430..U+043F (а..п) = D0 B0..BF
        //   U+0420..U+042F (Р..Я) = D0 A0..AF -> U+0440..U+044F (р..я) = D1 80..8F
        if (b0 == 0xD0u && i + 1 < text.size()) {
            const u8 b1 = static_cast<u8>(text[i + 1]);
            if (b1 == 0x81u) {
                out.push_back(static_cast<char>(0xD1u));
                out.push_back(static_cast<char>(0x91u));
                i += 2;
                continue;
            }
            if (b1 >= 0x90u && b1 <= 0x9Fu) {
                out.push_back(static_cast<char>(0xD0u));
                out.push_back(static_cast<char>(b1 + 0x20u));
                i += 2;
                continue;
            }
            if (b1 >= 0xA0u && b1 <= 0xAFu) {
                out.push_back(static_cast<char>(0xD1u));
                out.push_back(static_cast<char>(b1 - 0x20u));
                i += 2;
                continue;
            }
        }
        out.push_back(static_cast<char>(b0));
        ++i;
    }
    return out;
}

bool MatchesQuery(const CatalogEntry& entry, std::string_view folded_query) {
    if (folded_query.empty()) {
        return true;
    }
    return entry.search_en.find(folded_query) != std::string::npos ||
           entry.search_ru.find(folded_query) != std::string::npos;
}

std::vector<CatalogEntry> BuildCatalogFromBuffers(
    std::span<const u8> gameparam_bnd,
    std::span<const u8> en_item_bnd,
    std::span<const u8> en_menu_bnd,
    std::span<const u8> ru_item_bnd,
    std::span<const u8> ru_menu_bnd) {

    std::vector<CatalogEntry> catalog;
    const auto params = ParseBnd4ByName(gameparam_bnd);
    if (params.empty()) {
        return catalog;
    }

    const auto en_goods = BbItemNames::GameText(en_item_bnd, 10);
    const auto en_weaps = BbItemNames::GameText(en_item_bnd, 11);
    const auto en_armor = BbItemNames::GameText(en_item_bnd, 12);
    const auto en_goods_desc = BbItemNames::GameText(en_item_bnd, 20);
    const auto en_weaps_desc = BbItemNames::GameText(en_item_bnd, 21);
    const auto en_armor_desc = BbItemNames::GameText(en_item_bnd, 22);
    const auto en_gems  = BbItemNames::GameText(en_menu_bnd, 31);
    const auto en_effs  = BbItemNames::GameText(en_menu_bnd, 35);

    const auto ru_goods = BbItemNames::GameText(ru_item_bnd, 10);
    const auto ru_weaps = BbItemNames::GameText(ru_item_bnd, 11);
    const auto ru_armor = BbItemNames::GameText(ru_item_bnd, 12);
    const auto ru_goods_desc = BbItemNames::GameText(ru_item_bnd, 20);
    const auto ru_weaps_desc = BbItemNames::GameText(ru_item_bnd, 21);
    const auto ru_armor_desc = BbItemNames::GameText(ru_item_bnd, 22);
    const auto ru_gems  = BbItemNames::GameText(ru_menu_bnd, 31);
    const auto ru_effs  = BbItemNames::GameText(ru_menu_bnd, 35);

    auto first_line = [](std::string s) {
        for (char& ch : s) {
            if (ch == '\r' || ch == '\n') {
                ch = ' ';
            }
        }
        return s;
    };

    auto extract_rune_badge = [](const std::string& desc) -> std::string {
        for (std::size_t i = 0; i < desc.size(); ++i) {
            if ((desc[i] == '+' || desc[i] == '-') && i + 1 < desc.size() &&
                desc[i + 1] >= '0' && desc[i + 1] <= '9') {
                std::size_t j = i + 1;
                while (j < desc.size() && ((desc[j] >= '0' && desc[j] <= '9') || desc[j] == '.')) {
                    ++j;
                }
                if (j < desc.size() && desc[j] == '%') {
                    ++j;
                }
                return desc.substr(i, j - i);
            }
        }
        return {};
    };

    auto push_entry = [&](CatalogEntry e) {
        if (e.name_en.empty()) {
            return;
        }
        if (e.name_ru.empty()) {
            e.name_ru = e.name_en;
        }
        if (e.desc_ru.empty()) {
            e.desc_ru = e.desc_en;
        }
        e.search_en = FoldUtf8Lower(e.desc_en.empty() ? e.name_en : (e.name_en + " " + e.desc_en));
        e.search_ru = FoldUtf8Lower(e.desc_ru.empty() ? e.name_ru : (e.name_ru + " " + e.desc_ru));
        catalog.push_back(std::move(e));
    };

    // 1. Weapons (EquipParamWeapon.param): base IDs (rid % 10000 == 0), excluding Bare Fists (1000000).
    if (const auto it = params.find("EquipParamWeapon.param"); it != params.end()) {
        const auto parsed = ParseParam64(it->second);
        std::unordered_set<u32> valid_ids;
        valid_ids.reserve(parsed.rows.size());
        for (const auto& r : parsed.rows) {
            if (r.id > 0 && r.id <= 0x0FFFFFFF) {
                valid_ids.insert(static_cast<u32>(r.id));
            }
        }
        for (const auto& r : parsed.rows) {
            if (r.id <= 0 || r.id > 0x0FFFFFFF) {
                continue;
            }
            const u32 rid = static_cast<u32>(r.id);
            if (rid == 1000000u || (rid % 10000u) != 0u) {
                continue;
            }
            std::string name_en = CleanName(en_weaps, rid);
            if (name_en.empty()) {
                continue;
            }
            u8 max_lvl = 0;
            for (u8 lvl = 1; lvl <= 10; ++lvl) {
                if (valid_ids.count(rid + static_cast<u32>(lvl) * 100u) != 0u) {
                    max_lvl = lvl;
                }
            }
            u16 icon_id = 0;
            (void)ReadBytesAt(parsed.blob, r.data_offset + 0xBAu, icon_id);
            CatalogEntry e{};
            e.category = Category::Weapons;
            e.raw_id = rid;
            e.icon_id = icon_id;
            e.max_stack = 1;
            e.max_upgrade = max_lvl;
            if (name_en.find("Uncanny") != std::string::npos) {
                e.badge = "U";
            } else if (name_en.find("Lost") != std::string::npos) {
                e.badge = "L";
            }
            e.name_en = std::move(name_en);
            e.name_ru = CleanName(ru_weaps, rid);
            e.desc_en = first_line(CleanName(en_weaps_desc, rid));
            e.desc_ru = first_line(CleanName(ru_weaps_desc, rid));
            push_entry(std::move(e));
        }
    }

    // 2. Armor (EquipParamProtector.param).
    if (const auto it = params.find("EquipParamProtector.param"); it != params.end()) {
        const auto parsed = ParseParam64(it->second);
        for (const auto& r : parsed.rows) {
            if (r.id <= 0 || r.id > 0x0FFFFFFF) {
                continue;
            }
            const u32 rid = static_cast<u32>(r.id);
            std::string name_en = CleanName(en_armor, rid);
            if (name_en.empty()) {
                continue;
            }
            u16 icon_id = 0;
            (void)ReadBytesAt(parsed.blob, r.data_offset + 0xA2u, icon_id);
            CatalogEntry e{};
            e.category = Category::Armor;
            e.raw_id = rid;
            e.icon_id = icon_id;
            e.max_stack = 1;
            e.name_en = std::move(name_en);
            e.name_ru = CleanName(ru_armor, rid);
            e.desc_en = first_line(CleanName(en_armor_desc, rid));
            e.desc_ru = first_line(CleanName(ru_armor_desc, rid));
            push_entry(std::move(e));
        }
    }

    // 3. Goods (EquipParamGoods.param): split by goodsType (+0x3A) with cut/dummy IDs excluded.
    if (const auto it = params.find("EquipParamGoods.param"); it != params.end()) {
        const auto parsed = ParseParam64(it->second);
        for (const auto& r : parsed.rows) {
            if (r.id <= 0 || r.id > 0x007FFFFF) {
                continue;
            }
            const u32 rid = static_cast<u32>(r.id);
            // Exclude cut/unused goods and runtime-only entries:
            //   705       : cut Queenly Blood
            //   800..899  : gesture placeholder goods
            //   901       : runtime Blood Bullets temporary slot
            //   1600..1699: cut beta Caryll Rune & Petrified Blood Gem goods
            if (rid == 705u || (rid >= 800u && rid <= 899u) || rid == 901u ||
                (rid >= 1600u && rid <= 1699u)) {
                continue;
            }
            if (r.data_offset + 0x3Cu > parsed.blob.size()) {
                continue;
            }
            std::string name_en = CleanName(en_goods, rid);
            if (name_en.empty()) {
                continue;
            }
            u16 max_num = 1;
            (void)ReadBytesAt(parsed.blob, r.data_offset + 0x36u, max_num);
            const u8 goods_type = parsed.blob[r.data_offset + 0x3Au];

            Category cat = Category::Consumables;
            if (goods_type == 1u) {
                cat = Category::KeyItems;
            } else if (goods_type == 2u) {
                cat = Category::Materials;
            } else if (goods_type == 6u) {
                cat = Category::Chalices;
            } else if (goods_type != 0u) {
                continue;
            }

            u16 icon_id = 0;
            (void)ReadBytesAt(parsed.blob, r.data_offset + 0x2Cu, icon_id);
            CatalogEntry e{};
            e.category = cat;
            e.raw_id = rid;
            e.icon_id = icon_id;
            e.max_stack = std::clamp<u16>(max_num == 0 ? 1 : max_num, 1, 99);
            e.name_en = std::move(name_en);
            e.name_ru = CleanName(ru_goods, rid);
            e.desc_en = first_line(CleanName(en_goods_desc, rid));
            e.desc_ru = first_line(CleanName(ru_goods_desc, rid));
            push_entry(std::move(e));
        }
    }

    // 4. Legitimately obtainable Caryll Runes (GemGenParam + GemeffectParam cross-checked
    //    against ItemLotParam cat=8 so the 5 cut runes like Guidance +30% / Lake +10% are excluded).
    const auto it_gem = params.find("GemGenParam.param");
    const auto it_eff = params.find("GemeffectParam.param");
    const auto it_lot = params.find("ItemLotParam.param");
    if (it_gem != params.end() && it_eff != params.end() && it_lot != params.end()) {
        std::unordered_set<u32> lot_gem_ids;
        const auto parsed_lot = ParseParam64(it_lot->second);
        for (const auto& r : parsed_lot.rows) {
            if (r.data_offset + 0x40u > parsed_lot.blob.size()) {
                continue;
            }
            for (int slot = 0; slot < 8; ++slot) {
                s32 iid = 0;
                u32 cat = 0;
                (void)ReadBytesAt(parsed_lot.blob, r.data_offset + static_cast<std::size_t>(slot) * 4u, iid);
                (void)ReadBytesAt(parsed_lot.blob, r.data_offset + 0x20u + static_cast<std::size_t>(slot) * 4u, cat);
                if (cat == 8u && iid > 0) {
                    lot_gem_ids.insert(static_cast<u32>(iid));
                }
            }
        }

        const auto parsed_eff = ParseParam64(it_eff->second);
        std::unordered_map<s32, std::size_t> eff_offsets;
        eff_offsets.reserve(parsed_eff.rows.size());
        for (const auto& r : parsed_eff.rows) {
            if (r.id >= 0 && r.data_offset + 0x24u <= parsed_eff.blob.size()) {
                eff_offsets.emplace(static_cast<s32>(r.id), r.data_offset);
            }
        }

        struct RuneCandidate {
            u32 gen_id = 0;
            u16 icon_id = 0;
            bool is_oath = false;
            std::string name_en;
            std::string name_ru;
            std::string desc_en;
            std::string desc_ru;
        };
        std::map<s32, RuneCandidate> runes_by_effect;

        const auto parsed_gem = ParseParam64(it_gem->second);
        for (const auto& r : parsed_gem.rows) {
            if (r.id <= 0 || r.data_offset + 0x38u > parsed_gem.blob.size()) {
                continue;
            }
            const u32 gen_id = static_cast<u32>(r.id);
            if (lot_gem_ids.count(gen_id) == 0u) {
                continue; // Only legitimately obtainable in-game Caryll Runes
            }
            u32 base_name_id = 0;
            s32 eff_id = -1;
            (void)ReadBytesAt(parsed_gem.blob, r.data_offset + 0x08u, base_name_id);
            (void)ReadBytesAt(parsed_gem.blob, r.data_offset + 0x30u, eff_id);
            if (base_name_id != 10000000u || eff_id <= 0) {
                continue;
            }
            const auto eit = eff_offsets.find(eff_id);
            if (eit == eff_offsets.end()) {
                continue;
            }
            u32 flags_word = 0;
            s32 name_offset = 0;
            (void)ReadBytesAt(parsed_eff.blob, eit->second + 0x18u, flags_word);
            (void)ReadBytesAt(parsed_eff.blob, eit->second + 0x1Cu, name_offset);
            if (name_offset < 0) {
                continue;
            }
            const bool is_oath = (flags_word & 0x80000000u) != 0u;
            const u16 raw_ico = static_cast<u16>(flags_word & 0xFFFFu);
            const u16 eff_ico = static_cast<u16>(raw_ico + (is_oath ? 200u : 0u));
            const u32 fmg_id = (is_oath ? 12000000u : 11000000u) + static_cast<u32>(name_offset);

            std::string name_en = CleanName(en_gems, fmg_id);
            std::string desc_en = CleanName(en_effs, static_cast<u32>(eff_id));
            if (name_en.empty() || desc_en.empty()) {
                continue;
            }
            auto cur = runes_by_effect.find(eff_id);
            if (cur == runes_by_effect.end() || gen_id > cur->second.gen_id) {
                runes_by_effect[eff_id] = RuneCandidate{
                    gen_id,
                    eff_ico,
                    is_oath,
                    std::move(name_en),
                    CleanName(ru_gems, fmg_id),
                    std::move(desc_en),
                    CleanName(ru_effs, static_cast<u32>(eff_id)),
                };
            }
        }

        for (auto& [eff_id, rc] : runes_by_effect) {
            (void)eff_id;
            CatalogEntry e{};
            e.category = Category::Runes;
            e.raw_id = rc.gen_id;
            e.icon_id = rc.icon_id;
            e.max_stack = 1;
            e.is_oath_rune = rc.is_oath;
            e.badge = rc.is_oath ? "Oath" : extract_rune_badge(rc.desc_en);
            e.name_en = std::move(rc.name_en);
            e.name_ru = std::move(rc.name_ru);
            e.desc_en = std::move(rc.desc_en);
            e.desc_ru = std::move(rc.desc_ru);
            push_entry(std::move(e));
        }
    }

    // Sort cleanly inside each category:
    //   - Weapons: normal base weapons first, then Uncanny/Lost variants (alphabetical EN).
    //   - Armor: grouped by icon_id so 4-piece Hunter sets appear side-by-side in the Matrix Grid.
    //   - Runes: 6 Oath runes first, then alphabetical EN + badge/raw_id.
    std::sort(catalog.begin(), catalog.end(), [](const CatalogEntry& a, const CatalogEntry& b) {
        if (a.category != b.category) {
            return static_cast<u8>(a.category) < static_cast<u8>(b.category);
        }
        if (a.category == Category::Weapons) {
            const int av = a.badge.empty() ? 0 : (a.badge == "U" ? 1 : 2);
            const int bv = b.badge.empty() ? 0 : (b.badge == "U" ? 1 : 2);
            if (av != bv) {
                return av < bv;
            }
        } else if (a.category == Category::Armor) {
            if (a.icon_id != b.icon_id) {
                return a.icon_id < b.icon_id;
            }
        } else if (a.is_oath_rune != b.is_oath_rune) {
            return a.is_oath_rune > b.is_oath_rune;
        }
        if (a.name_en != b.name_en) {
            return a.name_en < b.name_en;
        }
        return a.raw_id < b.raw_id;
    });

    return catalog;
}

void PatchImage(unsigned char* image, std::uint64_t size) {
    g_image_base.store(reinterpret_cast<u64>(image), std::memory_order_release);
    g_image_size.store(size, std::memory_order_release);
    const bool ok =
        CheckPrologue(image, size, Vma::GiveItems, kPrologueR15R14) &&
        CheckPrologue(image, size, Vma::MakeGaitem, kPrologueR15R14) &&
        CheckPrologue(image, size, Vma::GenerateWeapon, kPrologueR15R14) &&
        CheckPrologue(image, size, Vma::ReleaseGaitem, kPrologueR14Rbx) &&
        CheckPrologue(image, size, Vma::GenerateGem, kPrologueR15R14) &&
        CheckPrologue(image, size, Vma::AddSouls, kPrologueR14Rbx);
    g_hooks_ready.store(ok, std::memory_order_release);
    std::printf("ItemSpawner: 1.09 native hooks %s\n", ok ? "verified" : "unavailable (unexpected binary)");
}

bool HasPending() noexcept {
    return g_has_pending.load(std::memory_order_relaxed);
}

void TickOnGameThread() noexcept {
    if (!g_has_pending.load(std::memory_order_acquire)) {
        return;
    }

    std::deque<SpawnRequest> batch;
    {
        std::scoped_lock lock{g_queue_mutex};
        batch.swap(g_queue);
        g_has_pending.store(false, std::memory_order_release);
    }
    if (batch.empty()) {
        return;
    }

    if (IsOnlineBlocked()) {
        SetLastMessage("Blocked: Item Spawner is Offline-only.",
                       "Заблокировано: спавнер работает только в офлайне.", true);
        return;
    }

    const u64 base = g_image_base.load(std::memory_order_acquire);
    const LivePointers lp = ReadLivePointers();
    if (!lp.in_world || base == 0) {
        SetLastMessage("Load into a character first (unavailable on Title / Loading screen).",
                       "Сначала загрузите персонажа (недоступно в меню и на экране загрузки).", true);
        return;
    }

    for (const SpawnRequest& req : batch) {
        if (req.kind == SpawnRequest::Kind::Echoes) {
            if (ExecuteEchoesSpawn(base, lp, req.echoes_amount)) {
                char buf_en[128], buf_ru[128];
                std::snprintf(buf_en, sizeof(buf_en), "Added +%d Blood Echoes.", req.echoes_amount);
                std::snprintf(buf_ru, sizeof(buf_ru), "Начислено +%d отголосков крови.", req.echoes_amount);
                SetLastMessage(buf_en, buf_ru, false);
            } else {
                SetLastMessage("Could not add Blood Echoes (already at max or player unavailable).",
                               "Не удалось начислить отголоски крови (уже максимум или персонаж недоступен).",
                               true);
            }
            continue;
        }

        if (req.kind == SpawnRequest::Kind::CustomGem) {
            if (ExecuteCustomGemSpawn(base, lp, req)) {
                char buf_en[256], buf_ru[256];
                std::snprintf(buf_en, sizeof(buf_en), "Spawned %s.", req.label_en.c_str());
                std::snprintf(buf_ru, sizeof(buf_ru), "Выдано: %s.", req.label_ru.c_str());
                SetLastMessage(buf_en, buf_ru, false);
            } else {
                SetLastMessage("Failed to spawn Blood Gem (inventory/object error).",
                               "Не удалось выдать самоцвет (ошибка инвентаря/объекта).", true);
            }
            continue;
        }

        if (ExecuteItemSpawn(base, lp, req)) {
            char buf_en[256], buf_ru[256];
            if (req.category == Category::Weapons && req.upgrade_level > 0) {
                std::snprintf(buf_en, sizeof(buf_en), "Spawned %s +%u.", req.label_en.c_str(),
                              static_cast<unsigned>(req.upgrade_level));
                std::snprintf(buf_ru, sizeof(buf_ru), "Выдано: %s +%u.", req.label_ru.c_str(),
                              static_cast<unsigned>(req.upgrade_level));
            } else if (req.count > 1) {
                std::snprintf(buf_en, sizeof(buf_en), "Spawned %s x%u.", req.label_en.c_str(),
                              static_cast<unsigned>(req.count));
                std::snprintf(buf_ru, sizeof(buf_ru), "Выдано: %s x%u.", req.label_ru.c_str(),
                              static_cast<unsigned>(req.count));
            } else {
                std::snprintf(buf_en, sizeof(buf_en), "Spawned %s.", req.label_en.c_str());
                std::snprintf(buf_ru, sizeof(buf_ru), "Выдано: %s.", req.label_ru.c_str());
            }
            SetLastMessage(buf_en, buf_ru, false);
        } else {
            SetLastMessage("Failed to spawn item (inventory/object error).",
                           "Не удалось выдать предмет (ошибка инвентаря/объекта).", true);
        }
    }
}

const std::vector<CatalogEntry>& GetCatalog() {
    std::scoped_lock lock{g_catalog_mutex};
    if (!g_catalog_initialized) {
        g_catalog_initialized = true;
        const auto gp = LoadGameDcxFile("/app0/dvdroot_ps4/param/gameparam/gameparam.parambnd.dcx");
        auto en_item = LoadGameDcxFile("/app0/dvdroot_ps4/msg/engus/item.msgbnd.dcx");
        auto en_menu = LoadGameDcxFile("/app0/dvdroot_ps4/msg/engus/menu.msgbnd.dcx");
        if (en_item.empty()) {
            en_item = LoadGameDcxFile("/app0/dvdroot_ps4/msg/enggb/item.msgbnd.dcx");
            en_menu = LoadGameDcxFile("/app0/dvdroot_ps4/msg/enggb/menu.msgbnd.dcx");
        }
        const auto ru_item = LoadGameDcxFile("/app0/dvdroot_ps4/msg/rusru/item.msgbnd.dcx");
        const auto ru_menu = LoadGameDcxFile("/app0/dvdroot_ps4/msg/rusru/menu.msgbnd.dcx");
        g_catalog = BuildCatalogFromBuffers(gp, en_item, en_menu, ru_item, ru_menu);
        std::printf("ItemSpawner: loaded %zu verified items from dvdroot_ps4\n", g_catalog.size());
    }
    return g_catalog;
}

bool QueueSpawnItem(Category category, std::uint32_t raw_id, std::uint32_t count,
                    std::uint8_t upgrade_level, const std::string& label_en,
                    const std::string& label_ru) {
    if (!g_hooks_ready.load(std::memory_order_acquire) || IsOnlineBlocked()) {
        return false;
    }
    SpawnRequest req{};
    req.kind = SpawnRequest::Kind::Item;
    req.category = category;
    req.raw_id = raw_id;
    req.count = std::clamp<u32>(count, 1u, 99u);
    req.upgrade_level = std::min<u8>(upgrade_level, 10u);
    req.label_en = label_en;
    req.label_ru = label_ru.empty() ? label_en : label_ru;
    {
        std::scoped_lock lock{g_queue_mutex};
        if (g_queue.size() >= 32) {
            return false;
        }
        g_queue.push_back(std::move(req));
        g_has_pending.store(true, std::memory_order_release);
    }
    return true;
}

bool QueueAddEchoes(std::int32_t amount) {
    if (!g_hooks_ready.load(std::memory_order_acquire) || IsOnlineBlocked() || amount <= 0) {
        return false;
    }
    SpawnRequest req{};
    req.kind = SpawnRequest::Kind::Echoes;
    req.echoes_amount = std::clamp<s32>(amount, 1, kMaxEchoes);
    {
        std::scoped_lock lock{g_queue_mutex};
        if (g_queue.size() >= 32) {
            return false;
        }
        g_queue.push_back(std::move(req));
        g_has_pending.store(true, std::memory_order_release);
    }
    return true;
}

bool QueueSpawnCustomGem(std::uint32_t template_gen_id, std::uint32_t shape_mask,
                         const std::array<std::int32_t, 6>& effects,
                         const std::string& label_en, const std::string& label_ru) {
    if (!g_hooks_ready.load(std::memory_order_acquire) || IsOnlineBlocked() ||
        template_gen_id == 0 || shape_mask == 0 || effects[0] <= 0) {
        return false;
    }
    SpawnRequest req{};
    req.kind = SpawnRequest::Kind::CustomGem;
    req.raw_id = template_gen_id;
    req.gem_shape_mask = shape_mask;
    req.gem_effects = effects;
    req.label_en = label_en;
    req.label_ru = label_ru.empty() ? label_en : label_ru;
    {
        std::scoped_lock lock{g_queue_mutex};
        if (g_queue.size() >= 32) {
            return false;
        }
        g_queue.push_back(std::move(req));
        g_has_pending.store(true, std::memory_order_release);
    }
    return true;
}

Status GetStatus() {
    Status st{};
    st.hooks_ready = g_hooks_ready.load(std::memory_order_acquire);
    st.online_blocked = IsOnlineBlocked();
    const LivePointers lp = ReadLivePointers();
    st.in_world = lp.in_world;
    st.current_echoes = lp.echoes;
    {
        std::scoped_lock lock{g_catalog_mutex};
        st.catalog_loaded = g_catalog_initialized && !g_catalog.empty();
        st.total_items = g_catalog.size();
    }
    {
        std::scoped_lock lock{g_status_mutex};
        st.last_message_en = g_last_msg_en;
        st.last_message_ru = g_last_msg_ru;
        st.last_error = g_last_error;
    }
    return st;
}

} // namespace BbItemSpawner

// SPDX-License-Identifier: GPL-2.0-or-later
// Read-only Bloodborne BND4/FMG text extractor for co-op map area/lamp names and trade item labels.
#include "bbport_item_names.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <vector>

#include "../bbcoop_api.h"
#include "bbport_game_art.h"

namespace BbItemNames {

namespace {

template <typename T>
bool ReadAt(std::span<const std::uint8_t> bytes, std::size_t at, T& value) {
    if (at > bytes.size() || bytes.size() - at < sizeof(T)) {
        return false;
    }
    std::memcpy(&value, bytes.data() + at, sizeof(T));
    return true;
}

std::string Utf16At(std::span<const std::uint8_t> bytes, std::size_t at) {
    std::string out;
    for (std::uint16_t unit = 0; ReadAt(bytes, at, unit) && unit != 0; at += 2) {
        std::uint32_t code = unit;
        if (unit >= 0xD800 && unit < 0xDC00) {
            std::uint16_t low = 0;
            if (!ReadAt(bytes, at + 2, low) || low < 0xDC00 || low >= 0xE000) {
                break;
            }
            code = 0x10000u + ((unit - 0xD800u) << 10) + (low - 0xDC00u);
            at += 2;
        }
        if (code < 0x80) {
            out += static_cast<char>(code);
        } else if (code < 0x800) {
            out += static_cast<char>(0xC0 | (code >> 6));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else if (code < 0x10000) {
            out += static_cast<char>(0xE0 | (code >> 12));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (code >> 18));
            out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (code & 0x3F));
        }
    }
    return out;
}

std::map<std::uint32_t, std::string> ParseFmg(std::span<const std::uint8_t> fmg) {
    std::map<std::uint32_t, std::string> strings;
    std::uint32_t groups = 0;
    std::uint64_t offsets = 0;
    if (!ReadAt(fmg, 0x0C, groups) || !ReadAt(fmg, 0x18, offsets) || groups > 100000) {
        return strings;
    }
    for (std::uint32_t g = 0; g < groups; ++g) {
        std::int32_t index = 0, first = 0, last = 0;
        if (!ReadAt(fmg, 0x28 + g * 16, index) || !ReadAt(fmg, 0x28 + g * 16 + 4, first) ||
            !ReadAt(fmg, 0x28 + g * 16 + 8, last) || index < 0 || last < first ||
            last - first > 100000) {
            return strings;
        }
        for (std::int32_t id = first; id <= last; ++id) {
            std::int64_t at = 0;
            if (!ReadAt(fmg, offsets + static_cast<std::uint64_t>(index + id - first) * 8, at)) {
                return strings;
            }
            if (at > 0) {
                strings[static_cast<std::uint32_t>(id)] =
                    Utf16At(fmg, static_cast<std::size_t>(at));
            }
        }
    }
    return strings;
}

bool Placeholder(const std::string& name) {
    if (name.empty() || name == "*" || name.find("NOT NEEDED") != std::string::npos ||
        name.find("(not needed)") != std::string::npos) {
        return true;
    }
    return name.size() > 2 && name.compare(0, 2, "en") == 0 &&
           std::all_of(name.begin() + 2, name.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::map<std::int32_t, std::span<const std::uint8_t>> FmgsOf(std::span<const std::uint8_t> bnd) {
    std::map<std::int32_t, std::span<const std::uint8_t>> fmgs;
    std::uint32_t count = 0;
    std::uint64_t entry_size = 0;
    if (bnd.size() < 0x40 || std::memcmp(bnd.data(), "BND4", 4) != 0 ||
        !ReadAt(bnd, 0x0C, count) || !ReadAt(bnd, 0x20, entry_size) || entry_size < 0x24 ||
        count > 1000) {
        return fmgs;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t entry = 0x40 + i * entry_size;
        std::uint64_t size = 0;
        std::uint32_t offset = 0;
        std::int32_t id = 0;
        if (!ReadAt(bnd, entry + 0x08, size) || !ReadAt(bnd, entry + 0x18, offset) ||
            !ReadAt(bnd, entry + 0x1C, id) || offset > bnd.size() || size > bnd.size() - offset) {
            return {};
        }
        fmgs[id] = bnd.subspan(offset, static_cast<std::size_t>(size));
    }
    return fmgs;
}

std::string ReadBinaryFile(const char* path) {
    std::ifstream file(std::filesystem::u8path(path), std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

} // namespace

std::map<std::uint32_t, std::string> GameText(std::span<const std::uint8_t> bnd, std::int32_t fmg) {
    const auto fmgs = FmgsOf(bnd);
    const auto found = fmgs.find(fmg);
    return found == fmgs.end() ? std::map<std::uint32_t, std::string>{} : ParseFmg(found->second);
}

std::map<std::uint32_t, std::string> ItemNamesFromGameText(std::span<const std::uint8_t> items,
                                                           std::span<const std::uint8_t> menu) {
    std::map<std::uint32_t, std::string> names;
    const auto add = [&](std::span<const std::uint8_t> bnd, std::int32_t fmg,
                         std::uint32_t category) {
        const auto fmgs = FmgsOf(bnd);
        const auto found = fmgs.find(fmg);
        if (found == fmgs.end()) {
            return;
        }
        for (auto& [id, name] : ParseFmg(found->second)) {
            if (!Placeholder(name) && id <= 0x0FFFFFFFu) {
                names[category | id] = std::move(name);
            }
        }
    };
    add(items, 10, GoodsCategory);
    add(items, 11, WeaponCategory);
    add(items, 12, ArmorCategory);
    add(menu, 31, 0x80000000u); // Blood Gems & Caryll Runes
    return names;
}

std::string ItemName(std::uint32_t item_id) {
    static const std::map<std::uint32_t, std::string> names = [] {
        const auto read = [](const char* file) {
            char path[1024];
            if (!bbcoop_game_file(file, path, sizeof(path))) {
                return std::vector<std::uint8_t>{};
            }
            const std::string bytes = ReadBinaryFile(path);
            auto bnd = BbGameArt::InflateDcx(
                {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
            return bnd ? std::move(*bnd) : std::vector<std::uint8_t>{};
        };
        auto list = ItemNamesFromGameText(read("dvdroot_ps4/msg/engus/item.msgbnd.dcx"),
                                          read("dvdroot_ps4/msg/engus/menu.msgbnd.dcx"));
        std::printf("Co-op trade: loaded %zu item names from game text\n", list.size());
        return list;
    }();
    const auto found = names.find(item_id);
    return found == names.end() ? std::string{} : found->second;
}

} // namespace BbItemNames

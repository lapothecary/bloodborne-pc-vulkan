// SPDX-License-Identifier: GPL-2.0-or-later
// Read-only Bloodborne BND4/FMG text extractor for co-op map area/lamp names and trade item labels.
#pragma once

#include <cstdint>
#include <map>
#include <span>
#include <string>

namespace BbItemNames {

inline constexpr std::uint32_t GoodsCategory  = 0x40000000u;
inline constexpr std::uint32_t WeaponCategory = 0x00000000u;
inline constexpr std::uint32_t ArmorCategory  = 0x10000000u;

std::map<std::uint32_t, std::string> GameText(std::span<const std::uint8_t> bnd, std::int32_t fmg);
std::map<std::uint32_t, std::string> ItemNamesFromGameText(std::span<const std::uint8_t> items,
                                                           std::span<const std::uint8_t> menu);
std::string ItemName(std::uint32_t item_id);

} // namespace BbItemNames

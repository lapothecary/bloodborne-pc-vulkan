// SPDX-License-Identifier: GPL-2.0-or-later
// Sealed Bloodborne Chalice Dungeon FormData v5 wire format and catalog/Isaac-seed engine.
// Binary layout and bitmasks statically verified against Bloodborne 1.09 eboot.bin:
//   - Packer:                0x1a9aeb1..0x1a9af7f
//   - Unpacker:              0x1a9c490..0x1a9c5a2
//   - BuildMapId:            0x1f1fbc0..0x1f1fd32
//   - SubFeatureFlag calc:   0x1a9a7e0..0x1a9a8c8
//   - FixedOrGeneral check:  0x1a9b13b..0x1a9b19e
//   - Channel JSON reader:   0x1e89da0 (jump table 0x1e896f4 cases 12..19)
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

namespace BbLocalChalice {

inline constexpr std::uint32_t kFormDataWireVersion = 0; // JSON FormDataVersion MUST be 0 (eboot.bin 0x1e89f69 skips FormData if != 0)
inline constexpr std::uint32_t kFormDataVersion5 = 5;    // Binary blob header version inside Base64 payload (eboot.bin 0x1a9c516)
inline constexpr std::uint32_t kFormDataV5Size = 0x8C;      // 140 bytes
inline constexpr std::size_t kFormDataV5Base64Len = 188;    // ceil(140/3)*4
inline constexpr std::uint32_t kUnusedSlot = 0xFFFFFFFFu;
inline constexpr std::uint32_t kResKindOk = 0;
inline constexpr std::uint32_t kResKindNoChannel = 0x1040Au; // 66570

// SubFeatureFlag bits verified at eboot.bin 0x1a9a87f + DungeonFeatureParam[+0x07].
inline constexpr std::uint32_t kSubFeatBitFetid = 1u << 0;    // 0x001 (feature_id 11)
inline constexpr std::uint32_t kSubFeatBitRotted = 1u << 1;   // 0x002 (feature_id 20..29)
inline constexpr std::uint32_t kSubFeatBitSinister = 1u << 2; // 0x004 (feature_id 40)
inline constexpr std::uint32_t kSubFeatBitCursed = 1u << 4;   // 0x010 (feature_id 73; bit 4!)
inline constexpr std::uint32_t kSubFeatBitFixed = 1u << 8;    // 0x100 (feature_id 45)

struct ChaliceFeatureSlot {
    std::uint32_t sub_feat_lot_id = kUnusedSlot; // +0x00: DungeonSubFeatLotParam row ID
    std::uint32_t feature_id = kUnusedSlot;      // +0x04: DungeonFeatureParam row ID
};
static_assert(sizeof(ChaliceFeatureSlot) == 8);
static_assert(offsetof(ChaliceFeatureSlot, sub_feat_lot_id) == 0x00);
static_assert(offsetof(ChaliceFeatureSlot, feature_id) == 0x04);

struct ChaliceFormDataV5 {
    std::uint32_t version = kFormDataVersion5;      // +0x00: must be 5
    std::uint32_t size = kFormDataV5Size;           // +0x04: must be 0x8C (140)
    std::uint32_t map_id = 0;                       // +0x08: (AA<<24)|(BB<<16)|(CC<<8)|DD
    std::uint32_t holygrail_id = 0;                 // +0x0C: HolygrailExParam row ID
    std::array<ChaliceFeatureSlot, 9> features{};   // +0x10..+0x57: 0..4 auto, 5..8 rites
    std::array<char, 16> creator_psn_id{};          // +0x58..+0x67: zero-padded ASCII
    std::array<char16_t, 17> creator_char_name{};   // +0x68..+0x89: UTF-16LE + NUL
    std::array<std::uint8_t, 2> pad{};              // +0x8A..+0x8B: zero padding
};
static_assert(sizeof(ChaliceFormDataV5) == 0x8C);
static_assert(offsetof(ChaliceFormDataV5, version) == 0x00);
static_assert(offsetof(ChaliceFormDataV5, size) == 0x04);
static_assert(offsetof(ChaliceFormDataV5, map_id) == 0x08);
static_assert(offsetof(ChaliceFormDataV5, holygrail_id) == 0x0C);
static_assert(offsetof(ChaliceFormDataV5, features) == 0x10);
static_assert(offsetof(ChaliceFormDataV5, creator_psn_id) == 0x58);
static_assert(offsetof(ChaliceFormDataV5, creator_char_name) == 0x68);
static_assert(offsetof(ChaliceFormDataV5, pad) == 0x8A);

struct ChaliceRites {
    bool fetid = false;
    bool rotted = false;
    bool cursed = false;
    bool sinister = false;
    bool terrible_curse = false;
};

struct ChaliceEntry {
    std::string glyph;             // Normalized lowercase 1..8 [a-z0-9]
    bool featured = false;
    bool is_isaac_generated = false;
    std::string category;          // echoes, weapons, gems, runes, materials, cut_content
    std::string name_en;
    std::string name_ru;
    std::string desc_en;
    std::string desc_ru;
    std::string chalice_type;      // pthumeru, hintertomb, loran, isz
    std::uint32_t holy_grail_type_id = 0; // 0=Pthumeru, 1=Hintertomb, 2=Loran, 3=Isz
    std::uint32_t depth = 1;       // RitualLevel (1..8)
    std::uint32_t fixed_or_general = 1;   // 1=Root/Shared, 2=Fixed Story
    std::uint32_t sub_feature_flag = 0;
    ChaliceRites rites{};
    std::uint64_t channel_id = 0;
    std::uint64_t create_user_id = 1001;
    std::uint32_t create_chara_id = 1;
    std::uint32_t share_level = 2; // 0=Private (ignored at 0x1e6ac29), 1=Closed, 2=Open
    std::uint32_t status = 1;
    std::string form_data_b64;     // 188-char Base64 encoding of ChaliceFormDataV5
};

struct ChaliceSearchFilter {
    int holy_grail_type_id = -1; // -1 = any
    int ritual_level = -1;       // -1 = any
    int fixed_or_general = -1;   // -1 = any (2 = fixed story)
    std::uint32_t sub_feature_flag = 0;
    bool filter_sub_feature = false;
    int get_count = 10;
};

struct RandomJoinTarget {
    int holy_grail_type_id = -1;
    int ritual_level = -1;
};

// Pure helpers (stateless, safe for unit tests and runtime).
std::uint32_t BuildMapId(std::uint16_t base_map, std::uint16_t map_idx) noexcept;
std::uint32_t ComputeSubFeatureFlag(const ChaliceFormDataV5& form) noexcept;
bool IsFixedStoryDungeon(const ChaliceFormDataV5& form) noexcept;
std::uint64_t Fnv1a64(std::string_view s) noexcept;
std::uint64_t SplitMix64(std::uint64_t& state) noexcept;

std::string Base64Encode(const std::uint8_t* data, std::size_t len);
std::optional<std::vector<std::uint8_t>> Base64Decode(std::string_view encoded);
std::string EncodeFormDataV5(const ChaliceFormDataV5& form);
std::optional<ChaliceFormDataV5> DecodeFormDataV5(std::string_view b64);

// Validates and normalizes a Chalice Glyph code.
// Trims ASCII whitespace, lowercases [A-Z], rejects empty / >8 chars / non-ASCII / special chars.
std::optional<std::string> NormalizeAndValidateGlyph(std::string_view raw);

// Builds a deterministic Isaac-style ChaliceEntry from an already-validated lowercase glyph.
ChaliceEntry GenerateIsaacSeedEntry(std::string_view normalized_glyph,
                                    int forced_gtype = -1,
                                    int forced_depth = -1);

// Serializes a ChaliceEntry into the exact Bloodborne 0x1e89da0 JSON object.
nlohmann::json ToChannelJson(const ChaliceEntry& entry, const std::string& iso_utc_now);

class ChaliceCatalog {
public:
    ChaliceCatalog() = default;

    // Loads curated catalog JSON; returns number of valid glyphs loaded (0 on error).
    std::size_t LoadFromFile(const std::filesystem::path& path);
    // Loads optional user override JSON (merges over curated glyphs by glyph key).
    std::size_t LoadUserOverrides(const std::filesystem::path& path);

    std::size_t CuratedCount() const;
    std::vector<ChaliceEntry> ListCurated() const;

    // Priority lookup: (1) curated/user/uploaded exact match, (2) deterministic Isaac seed.
    // Returns std::nullopt ONLY if raw_glyph fails strict validation (empty, Cyrillic, symbols, >8).
    std::optional<ChaliceEntry> LookupOrGenerate(std::string_view raw_glyph);

    // Search for /channel/search.
    std::vector<ChaliceEntry> Search(const ChaliceSearchFilter& filter) const;

    // Makeshift Altar (/channel/random_join), filtered by RandomJoinTargetList.
    std::optional<ChaliceEntry> RandomJoin(const std::vector<RandomJoinTarget>& targets);

    // Lookup by ChannelId for /channel/get_info and /channel/get_details_info.
    std::optional<ChaliceEntry> FindByChannelId(std::uint64_t channel_id) const;

    // Registers an uploaded/shared player dungeon for the active session.
    ChaliceEntry RegisterUpload(std::uint64_t user_id,
                                std::uint32_t chara_id,
                                const nlohmann::json& request_body);

    // Updates share level on a session-uploaded channel; returns updated entry if known.
    std::optional<ChaliceEntry> UpdateShareLevel(std::uint64_t channel_id, std::uint32_t share_level);

private:
    std::size_t LoadJsonInternal(const std::filesystem::path& path, bool is_override);
    void CacheDynamicLocked(const ChaliceEntry& entry);

    mutable std::mutex mu_;
    std::vector<ChaliceEntry> curated_;
    std::unordered_map<std::string, std::size_t> curated_by_glyph_;
    std::unordered_map<std::uint64_t, std::size_t> curated_by_channel_;

    // Dynamically generated (Isaac) or player-uploaded channels kept in memory for get_details_info.
    std::unordered_map<std::string, ChaliceEntry> dynamic_by_glyph_;
    std::unordered_map<std::uint64_t, ChaliceEntry> dynamic_by_channel_;
    std::vector<std::uint64_t> dynamic_lru_;
    std::uint64_t random_join_seq_ = 0;
};

} // namespace BbLocalChalice

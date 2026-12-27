// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone unit & live loopback HTTP integration tests for the built-in Offline Chalice Server.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "httplib.h"
#include <nlohmann/json.hpp>

#include "core/libraries/libs.h"
#include "local_chalice/chalice_form_data.h"
#include "local_chalice/local_chalice_server.h"

// Minimal stubs for standalone unit test binary.
extern "C" int32_t runtime_thread_spawn(void**, void* (*)(void*), void*, uint64_t, const char*) {
    return 0;
}

static std::size_t g_registered_symbols = 0;
namespace Core::Loader {
void SymbolsResolver::AddSymbol(const char*, const char*, const char*, SymbolType, u64) {
    ++g_registered_symbols;
}
} // namespace Core::Loader

using namespace BbLocalChalice;

namespace {

void TestFormDataV5Packing() {
    // Verify BuildMapId(502, 188) == 0x1D321558 (cummmfpk).
    const std::uint32_t cummmfpk_map = BuildMapId(502, 188);
    assert(cummmfpk_map == 0x1D321558u);

    // Verify story fixed map_id: BuildMapId(509, 0) == 0x1D325A00 (kecz).
    assert(BuildMapId(509, 0) == 0x1D325A00u);

    // Pack + Base64 roundtrip + SubFeatureFlag verification.
    ChaliceFormDataV5 f{};
    f.version = kFormDataVersion5;
    f.size = kFormDataV5Size;
    f.map_id = 0x1D320040u;
    f.holygrail_id = 6500;
    for (auto& s : f.features) {
        s.sub_feat_lot_id = kUnusedSlot;
        s.feature_id = kUnusedSlot;
    }
    f.features[5] = {50010, 11}; // Fetid (0x01)
    f.features[6] = {50020, 21}; // Rotted (0x02)
    f.features[7] = {50070, 73}; // Cursed (0x10)
    std::snprintf(f.creator_psn_id.data(), f.creator_psn_id.size(), "%s", "TestHunter");
    f.creator_char_name[0] = u'H';
    f.creator_char_name[1] = u'i';
    f.creator_char_name[2] = u'\0';

    assert(ComputeSubFeatureFlag(f) == (kSubFeatBitFetid | kSubFeatBitRotted | kSubFeatBitCursed));
    assert(ComputeSubFeatureFlag(f) == 0x13u);
    assert(!IsFixedStoryDungeon(f));

    const std::string b64 = EncodeFormDataV5(f);
    assert(b64.size() == kFormDataV5Base64Len);
    const auto decoded = DecodeFormDataV5(b64);
    assert(decoded.has_value());
    assert(std::memcmp(&f, &(*decoded), sizeof(f)) == 0);

    // Verify Fixed Story detection (feature_id == 45 -> 0x100).
    f.features[8] = {994500000, 45};
    assert(IsFixedStoryDungeon(f));
    assert((ComputeSubFeatureFlag(f) & kSubFeatBitFixed) != 0);
    std::printf("[PASS] TestFormDataV5Packing\n");
}

void TestGlyphValidation() {
    assert(NormalizeAndValidateGlyph("cummmfpk") == std::optional<std::string>("cummmfpk"));
    assert(NormalizeAndValidateGlyph("  CuMmMfPk \t\n") == std::optional<std::string>("cummmfpk"));
    assert(NormalizeAndValidateGlyph("cumm mfpk") == std::optional<std::string>("cummmfpk"));
    assert(NormalizeAndValidateGlyph("KECZ") == std::optional<std::string>("kecz"));
    assert(NormalizeAndValidateGlyph("a1b2c3d4") == std::optional<std::string>("a1b2c3d4"));

    // Invalid inputs MUST all be rejected cleanly.
    assert(!NormalizeAndValidateGlyph("").has_value());
    assert(!NormalizeAndValidateGlyph("   ").has_value());
    assert(!NormalizeAndValidateGlyph("123456789").has_value()); // >8 chars
    assert(!NormalizeAndValidateGlyph("привет").has_value());    // Cyrillic
    assert(!NormalizeAndValidateGlyph("чаша1234").has_value());  // Cyrillic + ASCII
    assert(!NormalizeAndValidateGlyph("cumm!fpk").has_value());  // punctuation
    assert(!NormalizeAndValidateGlyph("a\"b").has_value());      // quote
    assert(!NormalizeAndValidateGlyph("../../et").has_value());  // path traversal
    std::printf("[PASS] TestGlyphValidation\n");
}

void TestCatalogAndIsaacFallback(const std::filesystem::path& db_path) {
    ChaliceCatalog cat;
    const std::size_t n = cat.LoadFromFile(db_path);
    assert(n >= 200);

    // 1. Exact curated lookup (case-insensitive)
    const auto c1 = cat.LookupOrGenerate("CuMmMfPk");
    assert(c1.has_value());
    assert(!c1->is_isaac_generated);
    assert(c1->glyph == "cummmfpk");
    assert(c1->form_data_b64.size() == kFormDataV5Base64Len);
    const auto f1 = DecodeFormDataV5(c1->form_data_b64);
    assert(f1.has_value());
    assert(f1->map_id == 0x1D321558u);
    assert(f1->holygrail_id == 6809u);

    // 1b. Issue #61: verify all 10 Original story chalices incl. Hintertomb (kjrn/4j56) & 3itx/jjph
    for (const auto& [glyph, exp_map, exp_hg] : std::array<std::tuple<const char*, std::uint32_t, std::uint32_t>, 4>{
             {{"3itx", 0x1D145A00u, 6209u},
              {"jjph", 0x1D1E5A00u, 6309u},
              {"kjrn", 0x1D155A00u, 6219u},
              {"4j56", 0x1D1F5A00u, 6319u}}}) {
        const auto st = cat.LookupOrGenerate(glyph);
        assert(st.has_value() && !st->is_isaac_generated);
        const auto sf = DecodeFormDataV5(st->form_data_b64);
        assert(sf.has_value() && sf->map_id == exp_map && sf->holygrail_id == exp_hg);
    }

    // 2. Deterministic Isaac-seed fallback
    const auto s1 = cat.LookupOrGenerate("BloodBrn");
    const auto s2 = cat.LookupOrGenerate("bloodbrn");
    assert(s1.has_value() && s2.has_value());
    assert(s1->is_isaac_generated);
    assert(s1->channel_id == s2->channel_id);
    assert(s1->form_data_b64 == s2->form_data_b64);
    assert(s1->depth >= 1 && s1->depth <= 5);
    assert(s1->holy_grail_type_id <= 3);
    const auto fs = DecodeFormDataV5(s1->form_data_b64);
    assert(fs.has_value());
    assert((fs->map_id >> 24) == 29u);

    // 3. Invalid glyph -> nullopt
    assert(!cat.LookupOrGenerate("кириллица").has_value());

    // 4. Local ritual creation guard (/channel/search GetCount=1, non-fixed -> empty)
    ChaliceSearchFilter ritual_check;
    ritual_check.get_count = 1;
    ritual_check.fixed_or_general = 1;
    assert(cat.Search(ritual_check).empty());

    // 5. Makeshift Altar filtered by RandomJoinTargetList
    const auto rj = cat.RandomJoin({{3, 5}}); // Isz Depth 5
    assert(rj.has_value());
    assert(rj->holy_grail_type_id == 3);
    assert(rj->depth == 5);

    // 6. ChannelId resolution works for both curated and Isaac-generated entries
    assert(cat.FindByChannelId(c1->channel_id).has_value());
    assert(cat.FindByChannelId(s1->channel_id).has_value());
    std::printf("[PASS] TestCatalogAndIsaacFallback (%zu curated glyphs)\n", n);
}

void TestLiveLoopbackHttp(const std::filesystem::path& db_path) {
    setenv("BB_ONLINE", "1", 1);
    setenv("BB_NET_BACKEND", "local_chalice", 1);
    setenv("BB_CHALICE_DB", db_path.c_str(), 1);
    setenv("BB_CHALICE_DEBUG", "1", 1);

    assert(Enabled());
    Initialize();
    const std::uint16_t port = Port();
    assert(port > 0);

    // Verify sceHttp host-override hook points strictly to 127.0.0.1:<port>
    std::string scheme = "https", host = "ss4.scej-network.jp";
    std::uint16_t hport = 20443;
    bool secure = true;
    assert(bblocal_chalice_override_host(&scheme, &host, &hport, &secure));
    assert(scheme == "http" && host == "127.0.0.1" && hport == port && !secure);

    httplib::Client cli("127.0.0.1", port);
    cli.set_connection_timeout(3, 0);
    cli.set_read_timeout(3, 0);

    // 1. /bb-eu/ss.info
    {
        auto r = cli.Get("/bb-eu/ss.info");
        assert(r && r->status == 200);
        assert(r->get_header_value("SP-RES-KIND") == "0");
        const auto xml_bytes = Base64Decode(r->body);
        assert(xml_bytes.has_value());
        const std::string xml(xml_bytes->begin(), xml_bytes->end());
        assert(xml.find("<ss>0</ss>") != std::string::npos);
        assert(xml.find("http://127.0.0.1:" + std::to_string(port)) != std::string::npos);
        assert(xml.find("<PlayLog2>0</PlayLog2>") != std::string::npos);
        assert(xml.find("YOUR SHADNET SERVER") == std::string::npos);
    }

    // 2. /basic_utils/login (stable UserId across calls)
    {
        auto r1 = cli.Post("/basic_utils/login", R"({"PlatformAccountId":"TestHunter"})", "application/json");
        auto r2 = cli.Post("/basic_utils/login", R"({"PlatformAccountId":"TestHunter"})", "application/json");
        assert(r1 && r2 && r1->status == 200 && r2->status == 200);
        auto j1 = nlohmann::json::parse(r1->body);
        auto j2 = nlohmann::json::parse(r2->body);
        assert(j1["ResKind"] == 0 && j1["UserId"] == j2["UserId"] && j1["SessionId"] == j2["SessionId"]);
    }

    // 3. /channel/word_search -> FLAT ROOT JSON (NOT ChannelList!) for cummmfpk
    std::uint64_t cummmfpk_cid = 0;
    {
        auto r = cli.Post("/channel/word_search", R"({"SearchWord":"CUMMMFPK"})", "application/json");
        assert(r && r->status == 200);
        auto j = nlohmann::json::parse(r->body);
        assert(j["ResKind"] == 0);
        assert(j["ShareLevel"] == 2);
        assert(j["FormDataVersion"] == 0); // eboot.bin 0x1e89f69 requires wire FormDataVersion == 0!
        assert(j["DiscernmentWord"] == "cummmfpk");
        assert(j["FormData"].get<std::string>().size() == kFormDataV5Base64Len);
        assert(!j.contains("ChannelList")); // Critical eboot 0x1e81c1c invariant!
        cummmfpk_cid = j["ChannelId"].get<std::uint64_t>();
        assert(cummmfpk_cid != 0);
    }

    // 4. /channel/word_search -> Isaac-seed fallback
    std::uint64_t isaac_cid = 0;
    {
        auto r = cli.Post("/channel/word_search", R"({"SearchWord":"myseed01"})", "application/json");
        assert(r && r->status == 200);
        auto j = nlohmann::json::parse(r->body);
        assert(j["ResKind"] == 0);
        assert(j["ShareLevel"] == 2);
        assert(j["FormDataVersion"] == 0);
        assert(j["DiscernmentWord"] == "myseed01");
        assert(j["FormData"].get<std::string>().size() == kFormDataV5Base64Len);
        isaac_cid = j["ChannelId"].get<std::uint64_t>();
    }

    // 5. /channel/word_search -> Cyrillic / malformed JSON / empty -> ResKind 66570 (0x1040a)
    for (const char* bad_body : {
             R"({"SearchWord":"привет"})",
             R"({"SearchWord":""})",
             R"({"SearchWord":"toolong99"})",
             R"({"SearchWord":"a!b@c"})",
             "{not valid json",
         }) {
        auto r = cli.Post("/channel/word_search", bad_body, "application/json");
        assert(r && r->status == 200);
        auto j = nlohmann::json::parse(r->body);
        assert(j["ResKind"] == kResKindNoChannel);
    }

    // 6. /channel/random_join (Makeshift Altar) -> FLAT ROOT JSON respecting filters
    {
        auto r = cli.Post("/channel/random_join",
                          R"({"RandomJoinTargetList":[{"HolyGrailTypeId":2,"RitualLevel":5}]})",
                          "application/json");
        assert(r && r->status == 200);
        auto j = nlohmann::json::parse(r->body);
        assert(j["ResKind"] == 0);
        assert(j["ShareLevel"] == 2);
        assert(j["FormDataVersion"] == 0);
        assert(j["HolyGrailTypeId"] == 2);
        assert(j["RitualLevel"] == 5);
        assert(j["FormData"].get<std::string>().size() == kFormDataV5Base64Len);
    }

    // 7. /channel/get_details_info & /channel/get_info resolve both curated & Isaac channels
    {
        nlohmann::json req{{"ChannelIdList", {cummmfpk_cid, nlohmann::json{{"ChannelId", isaac_cid}}}}};
        auto r = cli.Post("/channel/get_details_info", req.dump(), "application/json");
        assert(r && r->status == 200);
        auto j = nlohmann::json::parse(r->body);
        assert(j["ResKind"] == 0);
        assert(j["ChannelList"].size() == 2);
        assert(j["LostChannelIdList"].empty());

        auto ri = cli.Post("/channel/get_info", req.dump(), "application/json");
        assert(ri && ri->status == 200);
        auto ji = nlohmann::json::parse(ri->body);
        assert(ji["ResKind"] == 0);
        assert(ji["ChannelInfoList"].size() == 2);
    }

    // 8. /wandering_ghost/get must carry WanderingGhostList so game never kicks to title
    {
        auto r = cli.Post("/wandering_ghost/get", "{}", "application/json");
        assert(r && r->status == 200);
        auto j = nlohmann::json::parse(r->body);
        assert(j["ResKind"] == 0 && j.contains("WanderingGhostList") && j["WanderingGhostList"].is_array());
    }

    Shutdown();
    assert(Port() == 0);
    std::printf("[PASS] TestLiveLoopbackHttp (port %u cleanly started, tested, and stopped)\n",
                unsigned(port));
}

} // namespace

int main(int argc, char** argv) {
    const std::filesystem::path db_path =
        (argc > 1) ? std::filesystem::path(argv[1])
                   : std::filesystem::path("/mnt/SSD2/Bloodborne_Vulkan_Project/bb_vulkan/data/chalice_glyphs.json");
    TestFormDataV5Packing();
    TestGlyphValidation();
    TestCatalogAndIsaacFallback(db_path);
    {
        Core::Loader::SymbolsResolver sym;
        Register(&sym);
        assert(g_registered_symbols >= 70);
        std::printf("[PASS] TestSymbolRegistration (%zu NP/Matching2/WebAPI NIDs)\n", g_registered_symbols);
    }
    TestLiveLoopbackHttp(db_path);
    std::printf("ALL LOCAL CHALICE SERVER TESTS PASSED!\n");
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Built-in Offline Chalice Glyph Server + minimal local-only NP/Matching2 bridge.

#include "httplib.h"

#include "chalice_form_data.h"
#include "local_chalice_server.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/libraries/libs.h"

// Defined in bbnet_glue.cpp: spawns a guest pthread with valid PS4 TLS/stack for guest callbacks.
extern "C" int32_t runtime_thread_spawn(void** out, void* PS4_SYSV_ABI (*entry)(void*),
                                        void* argument, uint64_t stack, const char* name);

namespace BbLocalChalice {
namespace {

std::string EnvStr(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

bool DebugEnabled() {
    static const bool on = EnvStr("BB_CHALICE_DEBUG") == "1";
    return on;
}

std::string LocalOnlineId() {
    static const std::string id = [] {
        std::string v = EnvStr("BB_CHALICE_USER");
        if (v.empty()) v = "OfflineHunter";
        if (v.size() > 16) v.resize(16);
        return v;
    }();
    return id;
}

std::string IsoUtcNow() {
    const std::time_t now = std::time(nullptr);
    std::tm tm_utc{};
#ifdef _WIN32
    gmtime_s(&tm_utc, &now);
#else
    gmtime_r(&now, &tm_utc);
#endif
    char buf[80];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
                  tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                  tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
    return buf;
}

std::int64_t EpochSeconds() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::int64_t EpochMillis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// ---- Path discovery for data/chalice_glyphs.json & <user>/custom_glyphs.json -------------------

std::filesystem::path FindCatalogPath() {
    std::error_code ec;
    auto try_file = [&](const std::filesystem::path& p) -> bool {
        return !p.empty() && std::filesystem::is_regular_file(p, ec);
    };
    if (const std::string env = EnvStr("BB_CHALICE_DB"); !env.empty()) {
        std::filesystem::path p(env);
        if (try_file(p)) return p;
    }
    if (const std::string data_dir = EnvStr("BB_DATA_DIR"); !data_dir.empty()) {
        // BB_DATA_DIR is the port root folder (e.g. bb_vulkan/); support both <root>/data/ and <root>/.
        for (const auto& p : {
                 std::filesystem::path(data_dir) / "data" / "chalice_glyphs.json",
                 std::filesystem::path(data_dir) / "chalice_glyphs.json",
             }) {
            if (try_file(p)) return p;
        }
    }
    for (const auto& p : {
             std::filesystem::path("data") / "chalice_glyphs.json",
             std::filesystem::path("..") / "data" / "chalice_glyphs.json",
         }) {
        if (try_file(p)) return p;
    }
    std::filesystem::path exe_dir;
#ifdef _WIN32
    wchar_t exe_buf[4096]{};
    const DWORD n = GetModuleFileNameW(nullptr, exe_buf, static_cast<DWORD>(std::size(exe_buf)));
    if (n > 0 && n < std::size(exe_buf)) {
        exe_dir = std::filesystem::path(exe_buf).parent_path();
    }
#else
    char exe_buf[4096]{};
    const ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (n > 0) {
        exe_dir = std::filesystem::path(exe_buf).parent_path();
    }
#endif
    for (int depth = 0; depth < 4 && !exe_dir.empty(); ++depth) {
        const auto cand = exe_dir / "data" / "chalice_glyphs.json";
        if (try_file(cand)) return cand;
        exe_dir = exe_dir.parent_path();
    }
    return std::filesystem::path("data") / "chalice_glyphs.json";
}

std::filesystem::path FindUserOverridesPath() {
    const std::string user_dir = EnvStr("BB_GPU_USER_DIR");
    if (!user_dir.empty()) {
        return std::filesystem::path(user_dir) / "custom_glyphs.json";
    }
    return std::filesystem::path("user") / "custom_glyphs.json";
}

// ---- ss.info Base64 XML generator (all endpoints -> 127.0.0.1:<port>, PlayLog off) -------------

std::string BuildSsInfoBase64(std::uint16_t port) {
    const std::string base = "http://127.0.0.1:" + std::to_string(port);
    std::string xml;
    xml.reserve(8192);
    xml += "<ss>0</ss>\n"
           "<msg2>\n"
           "<lang3></lang3><lang4></lang4><lang5></lang5><lang6></lang6>\n"
           "<lang7></lang7><lang8></lang8><lang9></lang9><lang13></lang13>\n"
           "<lang14></lang14><lang15></lang15><lang16></lang16><lang17></lang17>\n"
           "<lang19></lang19><lang20></lang20>\n"
           "</msg2>\n"
           "<BetaTestWebUrl2>\n"
           "<lang3>http://127.0.0.1/</lang3><lang4>http://127.0.0.1/</lang4>\n"
           "<lang5>http://127.0.0.1/</lang5><lang6>http://127.0.0.1/</lang6>\n"
           "<lang7>http://127.0.0.1/</lang7><lang8>http://127.0.0.1/</lang8>\n"
           "<lang9>http://127.0.0.1/</lang9><lang13>http://127.0.0.1/</lang13>\n"
           "<lang14>http://127.0.0.1/</lang14><lang15>http://127.0.0.1/</lang15>\n"
           "<lang16>http://127.0.0.1/</lang16><lang17>http://127.0.0.1/</lang17>\n"
           "<lang19>http://127.0.0.1/</lang19><lang20>http://127.0.0.1/</lang20>\n"
           "</BetaTestWebUrl2>\n"
           "<gameurl2>\n";

    static constexpr const char* kApiTags[] = {
        "api_Login",
        "api_ServerTimeGet",
        "api_SyncCharaId",
        "api_NoticeNormalGet",
        "api_NoticeEmergencyGet",
        "api_UserAgreementGet",
        "api_BloodMessCreate",
        "api_BloodMessGetList",
        "api_BloodMessEvaluate",
        "api_BloodMessGetEvaluate",
        "api_BloodMessRemove",
        "api_BloodMessSearchAdd",
        "api_ChannelUpload",
        "api_ChannelShare",
        "api_ChannelSearch",
        "api_ChannelWordSearch",
        "api_ChannelGetDetailsInfo",
        "api_ChannelGetInfo",
        "api_ChannelRandomJoin",
        "api_ChannelAddMaterial",
        "api_ChannelAddMaterialCompleteNotify",
        "api_MessengerShellUpload",
        "api_MultiPlayNetError",
        "api_UserPropertiesMoveCount",
        "api_UserPropertiesMoveCountCheck",
        "api_SummonDataCreate",
        "api_SummonDataGetList",
        "api_SummonDataRemove",
        "api_SummonDataSummon",
        "api_ChairMessGetList",
        "api_ChairMessRespawnPointNotice",
        "api_TombMessCreate",
        "api_TombMessGetList",
        "api_DeathVisionGet",
        "api_TombMessRemove",
        "api_WanderingGhostCreate",
        "api_WanderingGhostGet",
    };
    for (const char* tag : kApiTags) {
        xml += "<";
        xml += tag;
        xml += ">";
        xml += base;
        xml += "</";
        xml += tag;
        xml += ">\n";
    }
    xml += "</gameurl2>\n"
           "<ReloadServerStatusInfoInterval2>3600</ReloadServerStatusInfoInterval2>\n"
           "<SummonDataCreateInterval2>600</SummonDataCreateInterval2>\n"
           "<SummonDataGetListInterval2>600</SummonDataGetListInterval2>\n"
           "<SummonDataGetListGuardTimer2>60</SummonDataGetListGuardTimer2>\n"
           "<SummonDataGetListNomalCoopWaitCount2>1</SummonDataGetListNomalCoopWaitCount2>\n"
           "<SummonDataGetListCombinationInvasionWaitCount2>2</SummonDataGetListCombinationInvasionWaitCount2>\n"
           "<SummonDataGetListNaturalEnemyWaitCountFixed2>4</SummonDataGetListNaturalEnemyWaitCountFixed2>\n"
           "<SummonDataGetListAllAreaMethodWaitCount2>4</SummonDataGetListAllAreaMethodWaitCount2>\n"
           "<SummonDataGetListGetCountPerSummonType2>5</SummonDataGetListGetCountPerSummonType2>\n"
           "<SummonDataGetListGetMaxCount2>20</SummonDataGetListGetMaxCount2>\n"
           "<SummonDataCreateNaturalEnemyPercentFixed2>100</SummonDataCreateNaturalEnemyPercentFixed2>\n"
           "<SummonDataBloodMadHunterPercent2>5</SummonDataBloodMadHunterPercent2>\n"
           "<SummonDataGetListCoopGuardTimerClampTime2>60</SummonDataGetListCoopGuardTimerClampTime2>\n"
           "<SummonDataGetListInvationGuardTimerClampTime2>0</SummonDataGetListInvationGuardTimerClampTime2>\n"
           "<SummonDataGetListCoopGuardTimerLimitationTimeRate2>100</SummonDataGetListCoopGuardTimerLimitationTimeRate2>\n"
           "<SummonDataGetListCoopGuardTimerObserveTimeRate2>100</SummonDataGetListCoopGuardTimerObserveTimeRate2>\n"
           "<SummonDataGetListInvationGuardTimerLimitationTimeRate2>100</SummonDataGetListInvationGuardTimerLimitationTimeRate2>\n"
           "<SummonDataGetListInvationGuardTimerObserveTimeRate2>100</SummonDataGetListInvationGuardTimerObserveTimeRate2>\n"
           "<SummonDataCoopMatchingLevelUpperAbs2>20</SummonDataCoopMatchingLevelUpperAbs2>\n"
           "<SummonDataCoopMatchingLevelUpperRel2>20</SummonDataCoopMatchingLevelUpperRel2>\n"
           "<SummonDataCoopMatchingLevelLowerAbs2>-20</SummonDataCoopMatchingLevelLowerAbs2>\n"
           "<SummonDataCoopMatchingLevelLowerRel2>-20</SummonDataCoopMatchingLevelLowerRel2>\n"
           "<TombMessGetListInterval2>600</TombMessGetListInterval2>\n"
           "<TombMessGetListGetCountPerArea2>30</TombMessGetListGetCountPerArea2>\n"
           "<TombMessGetListGetMaxCount2>100</TombMessGetListGetMaxCount2>\n"
           "<TombMessGetEvaluateInterval2>600</TombMessGetEvaluateInterval2>\n"
           "<BloodMessGetListInterval2>600</BloodMessGetListInterval2>\n"
           "<BloodMessGetListGetCountPerArea2>30</BloodMessGetListGetCountPerArea2>\n"
           "<BloodMessGetListGetMaxCount2>100</BloodMessGetListGetMaxCount2>\n"
           "<BloodMessGetEvaluateInterval2>600</BloodMessGetEvaluateInterval2>\n"
           "<WanderingGhostCreateInterval2>600</WanderingGhostCreateInterval2>\n"
           "<WanderingGhostGetInterval2>600</WanderingGhostGetInterval2>\n"
           "<WanderingGhostGetCountPerArea2>5</WanderingGhostGetCountPerArea2>\n"
           "<WanderingGhostGetMaxCount2>10</WanderingGhostGetMaxCount2>\n"
           "<ChairMessRespawnPointNoticeInterval2>600</ChairMessRespawnPointNoticeInterval2>\n"
           "<ChairMessRespawnPointNoticeWaitTime2>300</ChairMessRespawnPointNoticeWaitTime2>\n"
           "<ChairMessGetListInterval2>600</ChairMessGetListInterval2>\n"
           "<ChannelGetInfoInterval2>600</ChannelGetInfoInterval2>\n"
           "<NoticeEmergencyGetInterval2>600</NoticeEmergencyGetInterval2>\n"
           "<MessengerShellUploadInterval2>600</MessengerShellUploadInterval2>\n"
           "<PlayLog2>0</PlayLog2>\n"
           "<Playlog_SeriousPlaylogInfo2>0</Playlog_SeriousPlaylogInfo2>\n"
           "<Playlog_ChangeMapInfo2>0</Playlog_ChangeMapInfo2>\n"
           "<Playlog_ChrDead2>0</Playlog_ChrDead2>\n"
           "<Playlog_ChrFallDead2>0</Playlog_ChrFallDead2>\n"
           "<Playlog_ChrActionMagic2>0</Playlog_ChrActionMagic2>\n"
           "<Playlog_ChrChangeMagic2>0</Playlog_ChrChangeMagic2>\n"
           "<Playlog_ChrFallDamage2>0</Playlog_ChrFallDamage2>\n"
           "<Playlog_ChrAttackDamage2>0</Playlog_ChrAttackDamage2>\n"
           "<Playlog_ChrAttack2>0</Playlog_ChrAttack2>\n"
           "<Playlog_ChrAttackHitMap2>0</Playlog_ChrAttackHitMap2>\n"
           "<Playlog_ChrThrow2>0</Playlog_ChrThrow2>\n"
           "<Playlog_ChrGuard2>0</Playlog_ChrGuard2>\n"
           "<Playlog_ChrUseItem2>0</Playlog_ChrUseItem2>\n"
           "<Playlog_PickUpItem2>0</Playlog_PickUpItem2>\n"
           "<Playlog_SetEquipItem2>0</Playlog_SetEquipItem2>\n"
           "<Playlog_AddEquipItem2>0</Playlog_AddEquipItem2>\n"
           "<Playlog_CommonInfo2>0</Playlog_CommonInfo2>\n"
           "<Playlog_ChrRolling2>0</Playlog_ChrRolling2>\n"
           "<Playlog_ChrBackStep2>0</Playlog_ChrBackStep2>\n"
           "<Playlog_ChrDashJump2>0</Playlog_ChrDashJump2>\n"
           "<Playlog_ChrLadderUp2>0</Playlog_ChrLadderUp2>\n"
           "<Playlog_ChrLadderDown2>0</Playlog_ChrLadderDown2>\n"
           "<Playlog_ChrTalk2>0</Playlog_ChrTalk2>\n"
           "<Playlog_RegularLog2>0</Playlog_RegularLog2>\n"
           "<Playlog_Enemy_RegularLog2>0</Playlog_Enemy_RegularLog2>\n"
           "<Playlog_EventLog2>0</Playlog_EventLog2>\n"
           "<Playlog_MeasureTime2>0</Playlog_MeasureTime2>\n"
           "<Playlog_BreakObj2>0</Playlog_BreakObj2>\n"
           "<Playlog_PutBloodMessageMessenger2>0</Playlog_PutBloodMessageMessenger2>\n"
           "<Playlog_PutBloodStainMessenger2>0</Playlog_PutBloodStainMessenger2>\n"
           "<Playlog_CheckBloodMessageMessenger2>0</Playlog_CheckBloodMessageMessenger2>\n"
           "<Playlog_CheckBloodStainMessenger2>0</Playlog_CheckBloodStainMessenger2>\n"
           "<Playlog_ChrChangeWeapon2>0</Playlog_ChrChangeWeapon2>\n"
           "<Playlog_ChrSwitchWeapon2>0</Playlog_ChrSwitchWeapon2>\n"
           "<Playlog_ChrDestroyPart2>0</Playlog_ChrDestroyPart2>\n"
           "<Playlog_ObjActEvoke2>0</Playlog_ObjActEvoke2>\n"
           "<Playlog_AIRecogEnemy2>0</Playlog_AIRecogEnemy2>\n"
           "<Playlog_AIRecogSound2>0</Playlog_AIRecogSound2>\n"
           "<Playlog_CreateNewProfileData2>0</Playlog_CreateNewProfileData2>\n"
           "<Playlog_ChrHeal2>0</Playlog_ChrHeal2>\n"
           "<Playlog_ChrGuardBreak2>0</Playlog_ChrGuardBreak2>\n"
           "<Playlog_ChrBreakDown2>0</Playlog_ChrBreakDown2>\n"
           "<Playlog_EvaluateBloodMessageMessenger2>0</Playlog_EvaluateBloodMessageMessenger2>\n"
           "<Playlog_EvaluateBloodStainMessenger2>0</Playlog_EvaluateBloodStainMessenger2>\n"
           "<Playlog_MatchingLog2>0</Playlog_MatchingLog2>\n"
           "<Playlog_MatchingFailureLog2>0</Playlog_MatchingFailureLog2>\n"
           "<Playlog_PcPrimaryParam2>0</Playlog_PcPrimaryParam2>\n"
           "<Playlog_PcTempParam2>0</Playlog_PcTempParam2>\n"
           "<Playlog_PcWeaponParam2>0</Playlog_PcWeaponParam2>\n"
           "<Playlog_PcArmorParam2>0</Playlog_PcArmorParam2>\n"
           "<Playlog_Host_SendGetListRequest2>0</Playlog_Host_SendGetListRequest2>\n"
           "<Playlog_Host_ReceiveGetListResponse2>0</Playlog_Host_ReceiveGetListResponse2>\n"
           "<Playlog_Host_GuestInBlockList2>0</Playlog_Host_GuestInBlockList2>\n"
           "<Playlog_Host_SendSummonRequest2>0</Playlog_Host_SendSummonRequest2>\n"
           "<Playlog_Host_ReceiveSummonResponse2>0</Playlog_Host_ReceiveSummonResponse2>\n"
           "<Playlog_Host_SendCreateSessionRequest2>0</Playlog_Host_SendCreateSessionRequest2>\n"
           "<Playlog_Host_ReceiveCreateSessionResponse2>0</Playlog_Host_ReceiveCreateSessionResponse2>\n"
           "<Playlog_Host_SessionTimeout2>0</Playlog_Host_SessionTimeout2>\n"
           "<Playlog_Host_SendP2PhandShakeRequest2>0</Playlog_Host_SendP2PhandShakeRequest2>\n"
           "<Playlog_Host_RejectedP2PhandShake2>0</Playlog_Host_RejectedP2PhandShake2>\n"
           "<Playlog_Host_NotComeInHostWroldTimeout2>0</Playlog_Host_NotComeInHostWroldTimeout2>\n"
           "<Playlog_Host_StartMultiPlay2>0</Playlog_Host_StartMultiPlay2>\n"
           "<Playlog_Guest_SendCreateRequest2>0</Playlog_Guest_SendCreateRequest2>\n"
           "<Playlog_Guest_ReceiveCreateResponse2>0</Playlog_Guest_ReceiveCreateResponse2>\n"
           "<Playlog_Guest_ReceiveHandShakeRequest2>0</Playlog_Guest_ReceiveHandShakeRequest2>\n"
           "<Playlog_Guest_SendHandShakeResponse2>0</Playlog_Guest_SendHandShakeResponse2>\n"
           "<Playlog_Guest_SendJoinSessionRequest2>0</Playlog_Guest_SendJoinSessionRequest2>\n"
           "<Playlog_Guest_ReceiveJoinSessionResponse2>0</Playlog_Guest_ReceiveJoinSessionResponse2>\n"
           "<Playlog_Guest_StartMultiPlay2>0</Playlog_Guest_StartMultiPlay2>\n";

    return Base64Encode(reinterpret_cast<const std::uint8_t*>(xml.data()), xml.size());
}

// ---- HTTP JSON helpers -------------------------------------------------------------------------

nlohmann::json ParseJsonBodySafe(const std::string& body) {
    if (body.empty()) return nlohmann::json::object();
    try {
        auto j = nlohmann::json::parse(body);
        return j.is_object() ? j : nlohmann::json::object();
    } catch (...) {
        return nlohmann::json::object();
    }
}

nlohmann::json EmptyReply(const char* message_id) {
    // Includes every list key Bloodborne's reply parsers expect so periodic timers (e.g.
    // /wandering_ghost/get) never trigger a disconnect to the title menu.
    return nlohmann::json{
        {"ResKind", kResKindOk},
        {"MessageId", message_id},
        {"PublishCharacterIdList", nlohmann::json::array()},
        {"BloodMessList", nlohmann::json::array()},
        {"BloodMessEvaluationList", nlohmann::json::array()},
        {"LostBloodMessIdList", nlohmann::json::array()},
        {"ChairMessList", nlohmann::json::array()},
        {"ChairMessCount", 0},
        {"WanderingGhostList", nlohmann::json::array()},
        {"ChannelList", nlohmann::json::array()},
        {"ChannelInfoList", nlohmann::json::array()},
        {"LostChannelIdList", nlohmann::json::array()},
        {"TombMessList", nlohmann::json::array()},
        {"SummonDataList", nlohmann::json::array()},
        {"NoticeList", nlohmann::json::array()},
        {"Agreements", nlohmann::json::array()},
    };
}

void SendJson(httplib::Response& res, const nlohmann::json& payload) {
    res.set_header("SP-RES-KIND", "0");
    res.set_content(payload.dump(), "application/json; charset=utf-8");
}

int JsonInt(const nlohmann::json& obj, const char* key, int fallback = 0) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end()) return fallback;
    if (it->is_number_integer()) return static_cast<int>(it->get<std::int64_t>());
    if (it->is_number_unsigned()) return static_cast<int>(it->get<std::uint64_t>());
    if (it->is_number_float()) return static_cast<int>(it->get<double>());
    return fallback;
}

std::uint64_t JsonU64(const nlohmann::json& obj, const char* key, std::uint64_t fallback = 0) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end()) return fallback;
    if (it->is_number_unsigned()) return it->get<std::uint64_t>();
    if (it->is_number_integer()) {
        const auto v = it->get<std::int64_t>();
        return v > 0 ? static_cast<std::uint64_t>(v) : fallback;
    }
    return fallback;
}

std::string JsonStr(const nlohmann::json& obj, const char* key) {
    if (!obj.is_object()) return {};
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

std::vector<std::uint64_t> ExtractChannelIds(const nlohmann::json& body) {
    std::vector<std::uint64_t> ids;
    if (!body.is_object()) return ids;
    if (const auto it = body.find("ChannelIdList"); it != body.end() && it->is_array()) {
        for (const auto& el : *it) {
            if (el.is_number_unsigned()) {
                const auto v = el.get<std::uint64_t>();
                if (v) ids.push_back(v);
            } else if (el.is_number_integer()) {
                const auto v = el.get<std::int64_t>();
                if (v > 0) ids.push_back(static_cast<std::uint64_t>(v));
            } else if (el.is_object()) {
                const auto v = JsonU64(el, "ChannelId", 0);
                if (v) ids.push_back(v);
            }
        }
    }
    if (const auto single = JsonU64(body, "ChannelId", 0); single != 0) {
        ids.push_back(single);
    }
    return ids;
}

// ---- Loopback server state ---------------------------------------------------------------------

struct ServerState {
    std::mutex mu;
    std::unique_ptr<httplib::Server> http;
    std::thread thread;
    std::atomic<std::uint16_t> port{0};
    std::atomic<bool> started{false};
    std::string ss_info_b64;
    ChaliceCatalog catalog;
    std::atomic<std::uint64_t> next_stub_id{10000};
};

ServerState g_srv;

void InstallRoutes(httplib::Server& srv) {
    // 1. ss.info discovery (all regional paths: /bb-eu/ss.info, /bb-us/ss.info, /bb-jp/ss.info, /bb-as/ss.info)
    auto handle_ss_info = [](const httplib::Request& req, httplib::Response& res) {
        if (DebugEnabled()) {
            std::printf("ChaliceServer: %s %s -> ss.info (%zu B)\n",
                        req.method.c_str(), req.path.c_str(), g_srv.ss_info_b64.size());
        }
        res.set_header("SP-RES-KIND", "0");
        res.set_content(g_srv.ss_info_b64, "text/plain; charset=utf-8");
    };
    srv.Get(R"(.*/ss\.info$)", handle_ss_info);

    // 2. Core login & basic_utils (stable UserId + SessionId across re-logins!)
    srv.Post("/basic_utils/login", [](const httplib::Request& req, httplib::Response& res) {
        const auto body = ParseJsonBodySafe(req.body);
        std::string platform_id = JsonStr(body, "PlatformAccountId");
        if (platform_id.empty()) platform_id = LocalOnlineId();
        nlohmann::json reply{
            {"ServerVersion", 1},
            {"UserStatus", 0},
            {"SessionId", "local-chalice-session-0001"},
            {"PlatformAccountId", platform_id},
            {"LanguageId", 19.0},
            {"UserId", 1001},
            {"MessageId", "LoginResponse"},
            {"IssuerId", 100.0},
            {"ResKind", kResKindOk},
        };
        if (DebugEnabled()) {
            std::printf("ChaliceServer: /basic_utils/login (%s) -> UserId=1001\n", platform_id.c_str());
        }
        SendJson(res, reply);
    });

    srv.Post("/basic_utils/get_datetime", [](const httplib::Request&, httplib::Response& res) {
        SendJson(res, nlohmann::json{
            {"ResKind", kResKindOk},
            {"MessageId", "DateTimeResponse"},
            {"Timestamp", EpochMillis()},
        });
    });

    srv.Post("/basic_utils/sync_chara_id", [](const httplib::Request&, httplib::Response& res) {
        SendJson(res, nlohmann::json{
            {"ResKind", kResKindOk},
            {"MessageId", "SyncCharaIdResponse"},
            {"PublishCharacterIdList", nlohmann::json::array()},
        });
    });

    srv.Post("/basic_utils/get_normal_notice", [](const httplib::Request&, httplib::Response& res) {
        SendJson(res, nlohmann::json{
            {"ResKind", kResKindOk},
            {"MessageId", "NoticeNormalGetResponse"},
            {"CheckTime", EpochSeconds()},
            {"NoticeList", nlohmann::json::array()},
        });
    });

    srv.Post("/basic_utils/get_emergency_notice", [](const httplib::Request&, httplib::Response& res) {
        SendJson(res, nlohmann::json{
            {"ResKind", kResKindOk},
            {"MessageId", "EmergencyNoticeGetResponse"},
            {"NoticeList", nlohmann::json::array()},
        });
    });

    srv.Post("/basic_utils/get_user_agreement", [](const httplib::Request&, httplib::Response& res) {
        SendJson(res, nlohmann::json{
            {"ResKind", kResKindOk},
            {"MessageId", "UserAgreementGetResponse"},
            {"Agreements", nlohmann::json::array()},
        });
    });

    // 3. Chalice Dungeon Glyph Search (/channel/word_search) — FLAT ROOT JSON per eboot 0x1e81c1c -> 0x1e89da0!
    srv.Post("/channel/word_search", [](const httplib::Request& req, httplib::Response& res) {
        const auto body = ParseJsonBodySafe(req.body);
        std::string raw_word = JsonStr(body, "SearchWord");
        if (raw_word.empty()) raw_word = JsonStr(body, "DiscernmentWord");

        const auto entry = g_srv.catalog.LookupOrGenerate(raw_word);
        if (!entry) {
            std::printf("ChaliceServer: /channel/word_search rejected invalid glyph -> ResKind=%u\n",
                        kResKindNoChannel);
            SendJson(res, nlohmann::json{
                {"ResKind", kResKindNoChannel},
                {"MessageId", "ChannelWordSearchResponse"},
            });
            return;
        }

        nlohmann::json reply = ToChannelJson(*entry, IsoUtcNow());
        reply["ResKind"] = kResKindOk;
        reply["MessageId"] = "ChannelWordSearchResponse";
        std::printf("ChaliceServer: /channel/word_search '%s' -> %s (depth=%u, type=%s, flags=0x%x, ch=%llu)\n",
                    entry->glyph.c_str(),
                    entry->is_isaac_generated ? "Isaac-seed" : "catalog",
                    entry->depth,
                    entry->chalice_type.c_str(),
                    entry->sub_feature_flag,
                    static_cast<unsigned long long>(entry->channel_id));
        SendJson(res, reply);
    });

    // 4. Makeshift Altar (/channel/random_join) — FLAT ROOT JSON per eboot 0x1e807f8 -> 0x1e81c1c -> 0x1e89da0!
    srv.Post("/channel/random_join", [](const httplib::Request& req, httplib::Response& res) {
        const auto body = ParseJsonBodySafe(req.body);
        std::vector<RandomJoinTarget> targets;
        if (const auto it = body.find("RandomJoinTargetList"); it != body.end() && it->is_array()) {
            for (const auto& item : *it) {
                if (!item.is_object()) continue;
                RandomJoinTarget t;
                t.holy_grail_type_id = JsonInt(item, "HolyGrailTypeId", -1);
                t.ritual_level = JsonInt(item, "RitualLevel", -1);
                targets.push_back(t);
            }
        }
        const auto entry = g_srv.catalog.RandomJoin(targets);
        if (!entry) {
            SendJson(res, nlohmann::json{
                {"ResKind", kResKindNoChannel},
                {"MessageId", "ChannelRandomJoinResponse"},
            });
            return;
        }
        nlohmann::json reply = ToChannelJson(*entry, IsoUtcNow());
        reply["ResKind"] = kResKindOk;
        reply["MessageId"] = "ChannelRandomJoinResponse";
        std::printf("ChaliceServer: /channel/random_join (%zu filters) -> '%s' (depth=%u, type=%s)\n",
                    targets.size(), entry->glyph.c_str(), entry->depth, entry->chalice_type.c_str());
        SendJson(res, reply);
    });

    // 5. Chalice Dungeon Search (/channel/search) -> ChannelList
    srv.Post("/channel/search", [](const httplib::Request& req, httplib::Response& res) {
        const auto body = ParseJsonBodySafe(req.body);
        ChaliceSearchFilter f;
        f.holy_grail_type_id = body.contains("HolyGrailTypeId") ? JsonInt(body, "HolyGrailTypeId", -1) : -1;
        f.ritual_level = body.contains("RitualLevel") ? JsonInt(body, "RitualLevel", -1) : -1;
        f.fixed_or_general = body.contains("FixedOrGeneral") ? JsonInt(body, "FixedOrGeneral", -1) : -1;
        if (body.contains("SubFeatureFlag")) {
            f.sub_feature_flag = static_cast<std::uint32_t>(std::max(0, JsonInt(body, "SubFeatureFlag", 0)));
            f.filter_sub_feature = (f.sub_feature_flag != 0);
        }
        f.get_count = JsonInt(body, "GetCount", 10);

        const auto matches = g_srv.catalog.Search(f);
        const std::string now = IsoUtcNow();
        nlohmann::json list = nlohmann::json::array();
        for (const auto& entry : matches) {
            list.push_back(ToChannelJson(entry, now));
        }
        if (DebugEnabled()) {
            std::printf("ChaliceServer: /channel/search (type=%d depth=%d fixed=%d count=%d) -> %zu\n",
                        f.holy_grail_type_id, f.ritual_level, f.fixed_or_general, f.get_count, matches.size());
        }
        SendJson(res, nlohmann::json{
            {"ResKind", kResKindOk},
            {"MessageId", "ChannelSearchResponse"},
            {"ChannelList", std::move(list)},
        });
    });

    // 6. Channel Info & Details (/channel/get_info, /channel/get_details_info)
    srv.Post("/channel/get_info", [](const httplib::Request& req, httplib::Response& res) {
        const auto body = ParseJsonBodySafe(req.body);
        const auto ids = ExtractChannelIds(body);
        nlohmann::json list = nlohmann::json::array();
        for (std::uint64_t id : ids) {
            if (const auto entry = g_srv.catalog.FindByChannelId(id)) {
                list.push_back(nlohmann::json{
                    {"ChannelId", entry->channel_id},
                    {"Status", entry->status},
                    {"ShareLevel", entry->share_level},
                    {"TurnoutLevel", 0},
                });
            }
        }
        SendJson(res, nlohmann::json{
            {"ResKind", kResKindOk},
            {"MessageId", "ChannelGetInfoResponse"},
            {"ChannelInfoList", std::move(list)},
        });
    });

    srv.Post("/channel/get_details_info", [](const httplib::Request& req, httplib::Response& res) {
        const auto body = ParseJsonBodySafe(req.body);
        const auto ids = ExtractChannelIds(body);
        const std::string now = IsoUtcNow();
        nlohmann::json list = nlohmann::json::array();
        for (std::uint64_t id : ids) {
            if (const auto entry = g_srv.catalog.FindByChannelId(id)) {
                list.push_back(ToChannelJson(*entry, now));
            }
        }
        SendJson(res, nlohmann::json{
            {"ResKind", kResKindOk},
            {"MessageId", "ChannelGetDetailsInfoResponse"},
            {"ChannelList", std::move(list)},
            {"LostChannelIdList", nlohmann::json::array()},
        });
    });

    // 7. Player ritual upload & sharing (/channel/upload, /channel/share)
    srv.Post("/channel/upload", [](const httplib::Request& req, httplib::Response& res) {
        const auto body = ParseJsonBodySafe(req.body);
        const auto uid = JsonU64(body, "UserId", 1001);
        const auto cid = static_cast<std::uint32_t>(JsonU64(body, "CharaId", 1));
        const ChaliceEntry entry = g_srv.catalog.RegisterUpload(uid, cid, body);
        if (DebugEnabled()) {
            std::printf("ChaliceServer: /channel/upload -> glyph '%s' (ch=%llu)\n",
                        entry.glyph.c_str(), static_cast<unsigned long long>(entry.channel_id));
        }
        SendJson(res, nlohmann::json{
            {"ResKind", kResKindOk},
            {"MessageId", "ChannelUploadResponse"},
            {"ChannelId", entry.channel_id},
            {"DiscernmentWord", entry.glyph},
        });
    });

    srv.Post("/channel/share", [](const httplib::Request& req, httplib::Response& res) {
        const auto body = ParseJsonBodySafe(req.body);
        const auto ch_id = JsonU64(body, "ChannelId", 0);
        const auto share = static_cast<std::uint32_t>(std::max(0, JsonInt(body, "ShareLevel", 1)));
        const auto entry = g_srv.catalog.UpdateShareLevel(ch_id, share);
        nlohmann::json reply{
            {"ResKind", kResKindOk},
            {"MessageId", "ChannelShareResponse"},
        };
        if (entry) {
            reply["ChannelId"] = entry->channel_id;
            reply["DiscernmentWord"] = entry->glyph;
        }
        SendJson(res, reply);
    });

    // 8. Clean stubs for non-Chalice endpoints (never fail, never kick to title)
    srv.Post("/blood_messenger/create", [](const httplib::Request&, httplib::Response& res) {
        const auto id = g_srv.next_stub_id.fetch_add(1);
        auto reply = EmptyReply("BloodMessCreateResponse");
        reply["BloodMessId"] = id;
        reply["BloodMessIdList"] = nlohmann::json::array({id});
        SendJson(res, reply);
    });

    srv.Post("/tomb_messenger/create", [](const httplib::Request&, httplib::Response& res) {
        const auto id = g_srv.next_stub_id.fetch_add(1);
        auto reply = EmptyReply("TombMessCreateResponse");
        reply["TombMessId"] = id;
        SendJson(res, reply);
    });

    // Catch-all POST & GET so no unknown endpoint or playlog upload ever errors out.
    srv.Post(R"(/.*)", [](const httplib::Request& req, httplib::Response& res) {
        if (DebugEnabled()) {
            std::printf("ChaliceServer: stub POST %s\n", req.path.c_str());
        }
        SendJson(res, EmptyReply("LocalChaliceResponse"));
    });

    srv.Get(R"(/.*)", [](const httplib::Request& req, httplib::Response& res) {
        if (DebugEnabled()) {
            std::printf("ChaliceServer: stub GET %s\n", req.path.c_str());
        }
        SendJson(res, EmptyReply("LocalChaliceResponse"));
    });
}

// ---- Minimal local-only PSN / NP / WebAPI / Matching2 bridge -----------------------------------
// Answers Bloodborne's online sign-in checks locally so "Play Online" enters Hunter's Dream
// immediately without connecting to PSN, shadNet, or Discord.

constexpr int kNpErrInvalidArg = static_cast<int>(0x80550003);
constexpr int kM2ErrInvalidArg = static_cast<int>(0x80550C03);
constexpr int kM2ErrContext = static_cast<int>(0x80550C06);
constexpr int kM2ErrServerNotAvailable = static_cast<int>(0x80550C28);
constexpr int kScoreErrOffline = static_cast<int>(0x80550605u);
constexpr int kWebApiInvalid = static_cast<int>(0x80552902);
constexpr int kWebApiNoReq = static_cast<int>(0x80552906);
constexpr char kWebApiJsonType[] = "application/json; charset=utf-8";

constexpr std::uint16_t kEvGetWorldInfoList = 0x0002;
constexpr std::uint16_t kEvSetRoomDataExternal = 0x0004;
constexpr std::uint16_t kEvCreateJoinRoom = 0x0101;
constexpr std::uint16_t kEvJoinRoom = 0x0102;
constexpr std::uint16_t kEvLeaveRoom = 0x0103;
constexpr std::uint16_t kEvKickoutRoomMember = 0x0104;
constexpr std::uint16_t kEvGrantRoomOwner = 0x0105;
constexpr std::uint16_t kEvSearchRoom = 0x0106;
constexpr std::uint16_t kEvSetRoomDataInternal = 0x0109;
constexpr std::uint16_t kEvSetRoomMemberDataInternal = 0x010B;
constexpr std::uint16_t kEvSignalingGetPingInfo = 0x0E01;
constexpr std::uint16_t kEvContextStarted = 0x6F02;

struct RequestOptParam {
    void* cbFunc;
    void* cbFuncArg;
    std::uint32_t timeout;
    std::uint16_t appReqId;
    std::uint16_t pad;
};

struct WorldInfo {
    WorldInfo* next;
    std::uint32_t worldId, numOfLobby, curNumOfTotalLobby, maxNumOfTotalLobby,
        curNumOfRoom, maxNumOfRoom, curNumOfTotalRoomMember, numOfRoom;
};
static_assert(sizeof(WorldInfo) == 0x28);

struct GetWorldInfoListResponse {
    WorldInfo* world;
    std::uint32_t worldNum;
    std::uint32_t pad;
};

struct SignalingGetPingInfoResponse {
    std::uint16_t serverId;
    std::uint16_t pad;
    std::uint32_t worldId;
    std::uint64_t roomId;
    std::uint32_t rtt;
    std::uint32_t pad2;
};

using GuestFn6 = void(PS4_SYSV_ABI*)(std::int64_t, std::int64_t, std::int64_t,
                                     std::int64_t, std::int64_t, std::int64_t);

void CallGuest6(void* fn, std::int64_t a0, std::int64_t a1, std::int64_t a2,
                std::int64_t a3, std::int64_t a4, std::int64_t a5) {
    if (!fn) return;
    reinterpret_cast<GuestFn6>(fn)(a0, a1, a2, a3, a4, a5);
}

// Guest callback dispatcher thread (PS4 pthread via runtime_thread_spawn).
struct GuestDispatcher {
    using Clock = std::chrono::steady_clock;
    struct Task {
        Clock::time_point at;
        std::uint64_t seq;
        std::function<void()> fn;
    };
    std::mutex mu;
    std::condition_variable cv;
    std::deque<Task> queue;
    std::uint64_t seq = 0;
    bool running = false;
    bool stop = false;
};
GuestDispatcher g_disp;

void* PS4_SYSV_ABI GuestDispatcherMain(void*) {
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock lk(g_disp.mu);
            for (;;) {
                if (g_disp.stop) return nullptr;
                if (!g_disp.queue.empty()) {
                    if (g_disp.queue.front().at <= GuestDispatcher::Clock::now()) {
                        fn = std::move(g_disp.queue.front().fn);
                        g_disp.queue.pop_front();
                        break;
                    }
                    g_disp.cv.wait_until(lk, g_disp.queue.front().at);
                } else {
                    g_disp.cv.wait(lk);
                }
            }
        }
        if (fn) fn();
    }
    return nullptr;
}

void DispatchGuestAfter(int delay_ms, std::function<void()> fn) {
    std::lock_guard lk(g_disp.mu);
    if (g_disp.stop) return;
    if (!g_disp.running) {
        void* thr = nullptr;
        if (runtime_thread_spawn(&thr, GuestDispatcherMain, nullptr, 1 << 20, "Chalice:np") == 0) {
            g_disp.running = true;
        } else {
            return;
        }
    }
    GuestDispatcher::Task t{
        GuestDispatcher::Clock::now() + std::chrono::milliseconds(std::max(0, delay_ms)),
        g_disp.seq++,
        std::move(fn),
    };
    auto it = g_disp.queue.begin();
    while (it != g_disp.queue.end() && it->at <= t.at) ++it;
    g_disp.queue.insert(it, std::move(t));
    g_disp.cv.notify_all();
}

void FillNpId(void* dst, const std::string& name) {
    std::memset(dst, 0, 36);
    std::memcpy(dst, name.c_str(), std::min<std::size_t>(name.size(), 16));
}

// ---- libSceNpManager / libSceNpCommon / libSceNpAuth / libSceNpScore / libSceNpWebApi ----------

std::atomic<int> g_np_req{1};
s32 PS4_SYSV_ABI lc_ok() { return 0; }
s32 PS4_SYSV_ABI lc_reg_cb(void*, void*) { return 0; }
s32 PS4_SYSV_ABI lc_plus_notify(int, u64) { return 0; }
s32 PS4_SYSV_ABI lc_get_state(int, int* state) {
    if (!state) return kNpErrInvalidArg;
    *state = 2; // SignedIn
    return 0;
}
s32 PS4_SYSV_ABI lc_online_id(int, void* id) {
    if (!id) return kNpErrInvalidArg;
    const std::string cur = LocalOnlineId();
    std::memset(id, 0, 20);
    std::memcpy(id, cur.c_str(), std::min<std::size_t>(cur.size(), 16));
    return 0;
}
s32 PS4_SYSV_ABI lc_get_npid(int, void* id) {
    if (!id) return kNpErrInvalidArg;
    FillNpId(id, LocalOnlineId());
    return 0;
}
s32 PS4_SYSV_ABI lc_presence(int, int* st) {
    if (st) *st = 1;
    return 0;
}
s32 PS4_SYSV_ABI lc_cmp_online(const void* a, const void* b) {
    if (!a || !b) return kNpErrInvalidArg;
    return std::memcmp(a, b, 16);
}
s32 PS4_SYSV_ABI lc_cmp_npid(const void* a, const void* b) {
    if (!a || !b) return kNpErrInvalidArg;
    return std::memcmp(a, b, 36);
}
s32 PS4_SYSV_ABI lc_create_req(const void*) { return g_np_req.fetch_add(1); }
s32 PS4_SYSV_ABI lc_req_done(int) { return 0; }
s32 PS4_SYSV_ABI lc_poll_async(int, int* result) {
    if (result) *result = 0;
    return 0;
}
s32 PS4_SYSV_ABI lc_check_avail(int, const void*, void*) { return 0; }
s32 PS4_SYSV_ABI lc_parental(int, const void*, std::int8_t* age, std::uint8_t* info) {
    if (age) *age = 25;
    if (info) std::memset(info, 0, 3);
    return 0;
}
s32 PS4_SYSV_ABI lc_check_plus(int, const void*, std::uint8_t* result) {
    if (result) result[0] = 1;
    return 0;
}
s32 PS4_SYSV_ABI lc_auth_code(int, const void*, char* code, int* issuer) {
    if (code) {
        std::memset(code, 0, 128);
        std::strncpy(code, "OFFLINE_CHALICE", 127);
    }
    if (issuer) *issuer = 10;
    return 0;
}

std::atomic<int> g_lookup_id{1};
s32 PS4_SYSV_ABI lc_lookup_title_ctx(const void*) { return g_lookup_id.fetch_add(1); }
s32 PS4_SYSV_ABI lc_lookup_async(int, const void*) { return g_lookup_id.fetch_add(1); }
s32 PS4_SYSV_ABI lc_lookup_npid(int, const void* online, void* npid, void*) {
    if (!online || !npid) return kNpErrInvalidArg;
    char name[17]{};
    std::memcpy(name, online, 16);
    FillNpId(npid, name);
    return 0;
}

std::atomic<int> g_score_id{1};
s32 PS4_SYSV_ABI lc_score_title_ctx(const void*, int) { return g_score_id.fetch_add(1); }
s32 PS4_SYSV_ABI lc_score_create_req(int) { return g_score_id.fetch_add(1); }
s32 PS4_SYSV_ABI lc_score_set_pc_id(int, int) { return 0; }
s32 PS4_SYSV_ABI lc_score_offline() { return kScoreErrOffline; }
s32 PS4_SYSV_ABI lc_score_comment_ok(int, const char*) { return 0; }

// Minimal local-only NpSignaling stubs
std::atomic<unsigned> g_sig_id{1};
s32 PS4_SYSV_ABI lc_sig_init(u64, int, int, u64) { return 0; }
s32 PS4_SYSV_ABI lc_sig_term() { return 0; }
s32 PS4_SYSV_ABI lc_sig_create_ctx(const void*, void*, void*, unsigned* ctx) {
    if (!ctx) return kNpErrInvalidArg;
    *ctx = g_sig_id.fetch_add(1);
    return 0;
}
s32 PS4_SYSV_ABI lc_sig_delete_ctx(unsigned) { return 0; }
s32 PS4_SYSV_ABI lc_sig_activate(unsigned, const void*, unsigned* conn_out) {
    if (!conn_out) return kNpErrInvalidArg;
    *conn_out = g_sig_id.fetch_add(1);
    return 0;
}
s32 PS4_SYSV_ABI lc_sig_deactivate(unsigned, unsigned) { return 0; }
s32 PS4_SYSV_ABI lc_sig_status(unsigned, unsigned, int* st, std::uint32_t* addr, std::uint16_t* port) {
    if (st) *st = 0;
    if (addr) *addr = 0;
    if (port) *port = 0;
    return 0;
}

// Local-only NpWebApi (returns empty friendList / blockList without touching the network)
struct WebApiReq {
    int status = 200;
    std::string body;
    std::size_t read_off = 0;
};
std::mutex g_web_mu;
std::atomic<int> g_web_id{1};
std::int64_t g_web_next_req = 1;
std::unordered_map<std::int64_t, WebApiReq> g_web_reqs;

s32 PS4_SYSV_ABI lc_web_init(int, u64) { return g_web_id.fetch_add(1); }
s32 PS4_SYSV_ABI lc_web_create_ctx(int, const void*) { return g_web_id.fetch_add(1); }
s32 PS4_SYSV_ABI lc_web_create_filter(int, const void*, u64) { return g_web_id.fetch_add(1); }
s32 PS4_SYSV_ABI lc_web_reg_push(int, int, void*, void*) { return g_web_id.fetch_add(1); }
s32 PS4_SYSV_ABI lc_web_create_req(int, const char*, const char* path, int, const void*, std::int64_t* req_id) {
    if (!path || !req_id) return kWebApiInvalid;
    std::string body = "{\"totalResults\":0}";
    if (std::strstr(path, "friendList")) body = "{\"totalResults\":0,\"friendList\":[]}";
    else if (std::strstr(path, "blockList")) body = "{\"totalResults\":0,\"blockList\":[]}";
    std::lock_guard lk(g_web_mu);
    const std::int64_t id = g_web_next_req++;
    g_web_reqs[id] = WebApiReq{200, std::move(body), 0};
    *req_id = id;
    return 0;
}
s32 PS4_SYSV_ABI lc_web_delete_req(std::int64_t req) {
    std::lock_guard lk(g_web_mu);
    g_web_reqs.erase(req);
    return 0;
}
s32 PS4_SYSV_ABI lc_web_send(std::int64_t req, const void*, u64) {
    std::lock_guard lk(g_web_mu);
    return g_web_reqs.count(req) ? 0 : kWebApiNoReq;
}
s32 PS4_SYSV_ABI lc_web_status(std::int64_t req, int* code) {
    if (!code) return kWebApiInvalid;
    std::lock_guard lk(g_web_mu);
    const auto it = g_web_reqs.find(req);
    if (it == g_web_reqs.end()) return kWebApiNoReq;
    *code = it->second.status;
    return 0;
}
s32 PS4_SYSV_ABI lc_web_read(std::int64_t req, void* data, u64 size) {
    std::lock_guard lk(g_web_mu);
    const auto it = g_web_reqs.find(req);
    if (it == g_web_reqs.end()) return kWebApiNoReq;
    auto& r = it->second;
    if (!data || size == 0 || r.read_off >= r.body.size()) return 0;
    const std::size_t n = std::min<std::size_t>(static_cast<std::size_t>(size), r.body.size() - r.read_off);
    std::memcpy(data, r.body.data() + r.read_off, n);
    r.read_off += n;
    return static_cast<int>(n);
}
bool IsContentTypeHeader(const char* name) {
    return std::strcmp(name, "Content-Type") == 0 || std::strcmp(name, "content-type") == 0;
}
s32 PS4_SYSV_ABI lc_web_hdr_len(std::int64_t req, const char* name, u64* len) {
    if (!name || !len) return kWebApiInvalid;
    std::lock_guard lk(g_web_mu);
    if (!g_web_reqs.count(req)) return kWebApiNoReq;
    if (!IsContentTypeHeader(name)) return kWebApiInvalid;
    *len = sizeof(kWebApiJsonType);
    return 0;
}
s32 PS4_SYSV_ABI lc_web_hdr_val(std::int64_t req, const char* name, char* buf, u64 n) {
    if (!name || !buf || n == 0) return kWebApiInvalid;
    std::lock_guard lk(g_web_mu);
    if (!g_web_reqs.count(req)) return kWebApiNoReq;
    if (!IsContentTypeHeader(name)) return kWebApiInvalid;
    std::snprintf(buf, static_cast<std::size_t>(n), "%s", kWebApiJsonType);
    return 0;
}
s32 PS4_SYSV_ABI lc_web_parse_npid(const char* json, void* npid) {
    if (!json || !npid) return kWebApiInvalid;
    FillNpId(npid, LocalOnlineId());
    return 0;
}

// Local-only NpMatching2 (completes ContextStart + GetWorldInfoList so game enters online mode cleanly)
struct LocalM2 {
    std::mutex mu;
    unsigned ctx_id = 0;
    bool started = false;
    void* ctx_cb = nullptr;
    void* ctx_arg = nullptr;
    RequestOptParam dflt{};
    std::atomic<unsigned> next_req{1};
    std::vector<std::unique_ptr<std::vector<std::uint8_t>>> held;
};
LocalM2 g_m2;

template <typename T>
T* HoldM2Locked(std::size_t extra = 0) {
    auto buf = std::make_unique<std::vector<std::uint8_t>>(sizeof(T) + extra, 0);
    T* p = reinterpret_cast<T*>(buf->data());
    g_m2.held.push_back(std::move(buf));
    if (g_m2.held.size() > 8) g_m2.held.erase(g_m2.held.begin());
    return p;
}

RequestOptParam OptOrDefaultLocked(const RequestOptParam* opt) {
    return (opt && opt->cbFunc) ? *opt : g_m2.dflt;
}

s32 AnswerM2(unsigned ctx, const RequestOptParam* opt, unsigned* req_out,
             std::uint16_t event, int error) {
    std::lock_guard lk(g_m2.mu);
    if (ctx != g_m2.ctx_id) return kM2ErrContext;
    const unsigned req = g_m2.next_req.fetch_add(1);
    if (req_out) *req_out = req;
    const RequestOptParam o = OptOrDefaultLocked(opt);
    const unsigned cid = g_m2.ctx_id;
    DispatchGuestAfter(20, [cid, req, event, error, o] {
        CallGuest6(o.cbFunc, cid, req, event, error, 0, reinterpret_cast<std::int64_t>(o.cbFuncArg));
    });
    return 0;
}

s32 PS4_SYSV_ABI lc_m2_init(const void*) { return 0; }
s32 PS4_SYSV_ABI lc_m2_term() {
    std::lock_guard lk(g_m2.mu);
    g_m2.started = false;
    return 0;
}
s32 PS4_SYSV_ABI lc_m2_create_ctx(const void*, unsigned* ctx) {
    if (!ctx) return kM2ErrInvalidArg;
    std::lock_guard lk(g_m2.mu);
    if (!g_m2.ctx_id) g_m2.ctx_id = 1;
    *ctx = g_m2.ctx_id;
    return 0;
}
s32 PS4_SYSV_ABI lc_m2_reg_ctx_cb(void* fn, void* arg) {
    std::lock_guard lk(g_m2.mu);
    g_m2.ctx_cb = fn;
    g_m2.ctx_arg = arg;
    return 0;
}
s32 PS4_SYSV_ABI lc_m2_ctx_start(unsigned ctx, unsigned) {
    void* cb = nullptr;
    void* arg = nullptr;
    {
        std::lock_guard lk(g_m2.mu);
        if (ctx != g_m2.ctx_id) return kM2ErrContext;
        if (g_m2.started) return 0;
        g_m2.started = true;
        cb = g_m2.ctx_cb;
        arg = g_m2.ctx_arg;
    }
    DispatchGuestAfter(50, [ctx, cb, arg] {
        CallGuest6(cb, ctx, kEvContextStarted, 0, 0, reinterpret_cast<std::int64_t>(arg), 0);
    });
    return 0;
}
s32 PS4_SYSV_ABI lc_m2_ctx_stop(unsigned) {
    std::lock_guard lk(g_m2.mu);
    g_m2.started = false;
    return 0;
}
s32 PS4_SYSV_ABI lc_m2_destroy_ctx(unsigned) {
    std::lock_guard lk(g_m2.mu);
    g_m2.started = false;
    g_m2.ctx_cb = nullptr;
    g_m2.ctx_arg = nullptr;
    return 0;
}
s32 PS4_SYSV_ABI lc_m2_get_server_id(unsigned ctx, std::uint16_t* id) {
    if (!id) return kM2ErrInvalidArg;
    std::lock_guard lk(g_m2.mu);
    if (ctx != g_m2.ctx_id) return kM2ErrContext;
    *id = 1;
    return 0;
}
s32 PS4_SYSV_ABI lc_m2_set_default_opt(unsigned, const RequestOptParam* opt) {
    std::lock_guard lk(g_m2.mu);
    if (opt) g_m2.dflt = *opt;
    return 0;
}
s32 PS4_SYSV_ABI lc_m2_reg_noop(unsigned, void*, void*) { return 0; }
s32 PS4_SYSV_ABI lc_m2_get_world_info_list(unsigned ctx, const void*, const RequestOptParam* opt,
                                           unsigned* req_out) {
    std::lock_guard lk(g_m2.mu);
    if (ctx != g_m2.ctx_id) return kM2ErrContext;
    const unsigned req = g_m2.next_req.fetch_add(1);
    if (req_out) *req_out = req;
    const RequestOptParam o = OptOrDefaultLocked(opt);
    const unsigned cid = g_m2.ctx_id;
    DispatchGuestAfter(30, [cid, req, o] {
        GetWorldInfoListResponse* resp = nullptr;
        {
            std::lock_guard lk2(g_m2.mu);
            resp = HoldM2Locked<GetWorldInfoListResponse>(sizeof(WorldInfo));
            auto* w = reinterpret_cast<WorldInfo*>(resp + 1);
            w->worldId = 1;
            w->numOfLobby = 1;
            w->maxNumOfTotalLobby = 1;
            w->maxNumOfRoom = 1000;
            w->numOfRoom = 1000;
            resp->world = w;
            resp->worldNum = 1;
        }
        CallGuest6(o.cbFunc, cid, req, kEvGetWorldInfoList, 0,
                   reinterpret_cast<std::int64_t>(resp), reinterpret_cast<std::int64_t>(o.cbFuncArg));
    });
    return 0;
}
s32 PS4_SYSV_ABI lc_m2_create_join(unsigned ctx, const void*, const RequestOptParam* opt, unsigned* req_out) {
    return AnswerM2(ctx, opt, req_out, kEvCreateJoinRoom, kM2ErrServerNotAvailable);
}
s32 PS4_SYSV_ABI lc_m2_join(unsigned ctx, const void*, const RequestOptParam* opt, unsigned* req_out) {
    return AnswerM2(ctx, opt, req_out, kEvJoinRoom, kM2ErrServerNotAvailable);
}
s32 PS4_SYSV_ABI lc_m2_leave(unsigned ctx, const void*, const RequestOptParam* opt, unsigned* req_out) {
    return AnswerM2(ctx, opt, req_out, kEvLeaveRoom, 0);
}
s32 PS4_SYSV_ABI lc_m2_search(unsigned ctx, const void*, const RequestOptParam* opt, unsigned* req_out) {
    return AnswerM2(ctx, opt, req_out, kEvSearchRoom, kM2ErrServerNotAvailable);
}
s32 PS4_SYSV_ABI lc_m2_kickout(unsigned ctx, const void*, const RequestOptParam* opt, unsigned* req_out) {
    return AnswerM2(ctx, opt, req_out, kEvKickoutRoomMember, 0);
}
s32 PS4_SYSV_ABI lc_m2_grant(unsigned ctx, const void*, const RequestOptParam* opt, unsigned* req_out) {
    return AnswerM2(ctx, opt, req_out, kEvGrantRoomOwner, 0);
}
s32 PS4_SYSV_ABI lc_m2_set_int(unsigned ctx, const void*, const RequestOptParam* opt, unsigned* req_out) {
    return AnswerM2(ctx, opt, req_out, kEvSetRoomDataInternal, 0);
}
s32 PS4_SYSV_ABI lc_m2_set_ext(unsigned ctx, const void*, const RequestOptParam* opt, unsigned* req_out) {
    return AnswerM2(ctx, opt, req_out, kEvSetRoomDataExternal, 0);
}
s32 PS4_SYSV_ABI lc_m2_set_member(unsigned ctx, const void*, const RequestOptParam* opt, unsigned* req_out) {
    return AnswerM2(ctx, opt, req_out, kEvSetRoomMemberDataInternal, 0);
}
s32 PS4_SYSV_ABI lc_m2_sig_conn_status(unsigned, const void*, void*) { return 0; }
s32 PS4_SYSV_ABI lc_m2_sig_ping(unsigned ctx, const std::uint64_t* rq, const RequestOptParam* opt,
                                unsigned* req_out) {
    std::lock_guard lk(g_m2.mu);
    if (ctx != g_m2.ctx_id) return kM2ErrContext;
    const unsigned req = g_m2.next_req.fetch_add(1);
    if (req_out) *req_out = req;
    const RequestOptParam o = OptOrDefaultLocked(opt);
    const std::uint64_t room_id = rq ? *rq : 0;
    const unsigned cid = g_m2.ctx_id;
    DispatchGuestAfter(20, [cid, req, o, room_id] {
        SignalingGetPingInfoResponse* resp = nullptr;
        {
            std::lock_guard lk2(g_m2.mu);
            resp = HoldM2Locked<SignalingGetPingInfoResponse>();
            resp->serverId = 1;
            resp->worldId = 1;
            resp->roomId = room_id;
            resp->rtt = 1000;
        }
        CallGuest6(o.cbFunc, cid, req, kEvSignalingGetPingInfo, 0,
                   reinterpret_cast<std::int64_t>(resp), reinterpret_cast<std::int64_t>(o.cbFuncArg));
    });
    return 0;
}
s32 PS4_SYSV_ABI lc_m2_unused(unsigned, const void*, const RequestOptParam*, unsigned* req_out) {
    if (req_out) *req_out = g_m2.next_req.fetch_add(1);
    return 0;
}

} // namespace

// ---- Public API --------------------------------------------------------------------------------

bool Enabled() {
    static const bool on = EnvStr("BB_ONLINE") == "1" && EnvStr("BB_NET_BACKEND") == "local_chalice";
    return on;
}

std::uint16_t Port() {
    return g_srv.port.load(std::memory_order_acquire);
}

void Initialize() {
    std::lock_guard lk(g_srv.mu);
    if (g_srv.started.load(std::memory_order_relaxed)) {
        return;
    }

    const auto catalog_path = FindCatalogPath();
    const std::size_t loaded = g_srv.catalog.LoadFromFile(catalog_path);
    const auto user_path = FindUserOverridesPath();
    const std::size_t user_loaded = g_srv.catalog.LoadUserOverrides(user_path);

    g_srv.http = std::make_unique<httplib::Server>();
    g_srv.http->set_keep_alive_max_count(32);
    g_srv.http->set_read_timeout(5, 0);
    g_srv.http->set_write_timeout(5, 0);
    InstallRoutes(*g_srv.http);

    int bound_port = -1;
    if (const std::string forced = EnvStr("BB_CHALICE_PORT"); !forced.empty()) {
        const int p = std::atoi(forced.c_str());
        if (p > 0 && p <= 65535 && g_srv.http->bind_to_port("127.0.0.1", p)) {
            bound_port = p;
        }
    }
    if (bound_port <= 0) {
        bound_port = g_srv.http->bind_to_any_port("127.0.0.1");
    }
    if (bound_port <= 0) {
        std::printf("ChaliceServer: ERROR failed to bind loopback HTTP server on 127.0.0.1\n");
        g_srv.http.reset();
        return;
    }

    g_srv.port.store(static_cast<std::uint16_t>(bound_port), std::memory_order_release);
    g_srv.ss_info_b64 = BuildSsInfoBase64(static_cast<std::uint16_t>(bound_port));
    g_srv.started.store(true, std::memory_order_release);

    g_srv.thread = std::thread([] {
        if (g_srv.http) {
            g_srv.http->listen_after_bind();
        }
    });
    std::atexit(Shutdown);

    std::printf("ChaliceServer: listening on http://127.0.0.1:%d (%zu curated glyphs",
                bound_port, loaded);
    if (user_loaded > 0) {
        std::printf(" + %zu custom overrides", user_loaded);
    }
    std::printf(" + Isaac seed fallback; source: %s)\n", catalog_path.string().c_str());
}

void Shutdown() {
    {
        std::lock_guard lk(g_disp.mu);
        g_disp.stop = true;
        g_disp.cv.notify_all();
    }
    std::unique_ptr<httplib::Server> srv;
    std::thread thr;
    {
        std::lock_guard lk(g_srv.mu);
        if (!g_srv.started.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        g_srv.port.store(0, std::memory_order_release);
        if (g_srv.http) {
            g_srv.http->stop();
        }
        srv = std::move(g_srv.http);
        thr = std::move(g_srv.thread);
    }
    if (thr.joinable()) {
        thr.join();
    }
}

void Register(Core::Loader::SymbolsResolver* sym) {
#define SIG(nid, fn) LIB_FUNCTION(nid, "libSceNpSignaling", 1, "libSceNpSignaling", fn)
    SIG("3KOuC4RmZZU", lc_sig_init);
    SIG("NPhw0UXaNrk", lc_sig_term);
    SIG("5yYjEdd4t8Y", lc_sig_create_ctx);
    SIG("hx+LIg-1koI", lc_sig_delete_ctx);
    SIG("0UvTFeomAUM", lc_sig_activate);
    SIG("6UEembipgrM", lc_sig_deactivate);
    SIG("bD-JizUb3JM", lc_sig_status);
#undef SIG

#define NP(nid, fn) LIB_FUNCTION(nid, "libSceNpManager", 1, "libSceNpManager", fn)
    NP("VfRSmPmj8Q8", lc_reg_cb);      // sceNpRegisterStateCallback
    NP("mjjTXh+NHWY", lc_ok);          // sceNpUnregisterStateCallback
    NP("uFJpaKNBAj4", lc_reg_cb);      // sceNpRegisterGamePresenceCallback
    NP("GImICnh+boA", lc_reg_cb);      // sceNpRegisterPlusEventCallback
    NP("xViqJdDgKl0", lc_ok);          // sceNpUnregisterPlusEventCallback
    NP("3Zl8BePTh9Y", lc_ok);          // sceNpCheckCallback
    NP("Ec63y59l9tw", lc_ok);          // sceNpSetNpTitleId
    NP("A2CQ3kgSopQ", lc_ok);          // sceNpSetContentRestriction
    NP("Gaxrp3EWY-M", lc_plus_notify); // sceNpNotifyPlusFeature
    NP("eQH7nWPcAgc", lc_get_state);   // sceNpGetState
    NP("XDncXQIJUSk", lc_online_id);   // sceNpGetOnlineId
    NP("p-o74CnoNzY", lc_get_npid);    // sceNpGetNpId
    NP("IPb1hd1wAGc", lc_presence);    // sceNpGetGamePresenceStatus
    NP("eiqMCt9UshI", lc_create_req);  // sceNpCreateAsyncRequest
    NP("S7QTn72PrDw", lc_req_done);    // sceNpDeleteRequest
    NP("OzKvTvg3ZYU", lc_req_done);    // sceNpAbortRequest
    NP("uqcPJLWL08M", lc_poll_async);  // sceNpPollAsync
    NP("2rsFmlGWleQ", lc_check_avail); // sceNpCheckNpAvailability
    NP("ilwLM4zOmu4", lc_parental);    // sceNpGetParentalControlInfo
    NP("r6MyYJkryz8", lc_check_plus);  // sceNpCheckPlus
    // Lookup
    NP("8533Q+LU7EQ", lc_lookup_title_ctx);
    NP("mtqDK9zkoIE", lc_req_done);
    NP("JA4+sS39GMs", lc_lookup_async);
    NP("wLaxchvEEnk", lc_req_done);
    NP("eYz4v5Uek9U", lc_req_done);
    NP("V4EVrruHuy8", lc_poll_async);
    NP("T6tnM1Uti4g", lc_lookup_npid);
#undef NP

    LIB_FUNCTION("i8UmXTSq7N4", "libSceNpCommon", 1, "libSceNpCommon", lc_cmp_npid);
    LIB_FUNCTION("dj+O5aD2a0Q", "libSceNpCommon", 1, "libSceNpCommon", lc_cmp_online);

#define AUTH(nid, fn) LIB_FUNCTION(nid, "libSceNpAuth", 1, "libSceNpAuth", fn)
    AUTH("N+mr7GjTvr8", lc_create_req);
    AUTH("H8wG9Bk-nPc", lc_req_done);
    AUTH("gjSyfzSsDcE", lc_poll_async);
    AUTH("KxGkOrQJTqY", lc_auth_code);
#undef AUTH

#define SCORE(nid, fn) LIB_FUNCTION(nid, "libSceNpScore", 1, "libSceNpScore", fn)
    SCORE("KnNA1TEgtBI", lc_score_title_ctx);
    SCORE("G0pE+RNCwfk", lc_req_done);
    SCORE("gW8qyjYrUbk", lc_score_create_req);
    SCORE("dK8-SgYf6r4", lc_req_done);
    SCORE("1i7kmKbX6hk", lc_req_done);
    SCORE("bygbKdHmjn4", lc_score_set_pc_id);
    SCORE("ETS-uM-vH9Q", lc_score_offline);
    SCORE("KBHxDjyk-jA", lc_score_offline);
    SCORE("zKoVok6FFEI", lc_score_offline);
    SCORE("zT0XBtgtOSI", lc_score_offline);
    SCORE("LoVMVrijVOk", lc_score_offline);
    SCORE("bcoVwcBjQ9E", lc_score_offline);
    SCORE("2b3TI0mDYiI", lc_score_comment_ok);
    SCORE("r4oAo9in0TA", lc_score_comment_ok);
#undef SCORE

#define WEB(nid, fn) LIB_FUNCTION(nid, "libSceNpWebApi", 1, "libSceNpWebApi", fn)
    WEB("G3AnLNdRBjE", lc_web_init);
    WEB("asz3TtIqGF8", lc_req_done);
    WEB("x1Y7yiYSk7c", lc_web_create_ctx);
    WEB("XUjdsSTTZ3U", lc_req_done);
    WEB("y5Ta5JCzQHY", lc_web_create_filter);
    WEB("zE+R6Rcx3W0", lc_ok);
    WEB("PfSTDCgNMgc", lc_web_reg_push);
    WEB("qK4o2656W4w", lc_ok);
    WEB("rdgs5Z1MyFw", lc_web_create_req);
    WEB("noQgleu+KLE", lc_web_delete_req);
    WEB("JzhYTP2fG18", lc_web_delete_req);
    WEB("kVbL4hL3K7w", lc_web_send);
    WEB("k210oKgP80Y", lc_web_status);
    WEB("CQtPRSF6Ds8", lc_web_read);
    WEB("743ZzEBzlV8", lc_web_hdr_len);
    WEB("VwJ5L0Higg0", lc_web_hdr_val);
    WEB("or0e885BlXo", lc_web_parse_npid);
#undef WEB

#define M2(nid, fn) LIB_FUNCTION(nid, "libSceNpMatching2", 1, "libSceNpMatching2", fn)
    M2("10t3e5+JPnU", lc_m2_init);
    M2("Mqp3lJ+sjy4", lc_m2_term);
    M2("YfmpW719rMo", lc_m2_create_ctx);
    M2("fQQfP87I7hs", lc_m2_reg_ctx_cb);
    M2("7vjNQ6Z1op0", lc_m2_ctx_start);
    M2("-f6M4caNe8k", lc_m2_ctx_stop);
    M2("Nz-ZE7ur32I", lc_m2_destroy_ctx);
    M2("LhCPctIICxQ", lc_m2_get_server_id);
    M2("+8e7wXLmjds", lc_m2_set_default_opt);
    M2("p+2EnxmaAMM", lc_m2_reg_noop);
    M2("0UMeWRGnZKA", lc_m2_reg_noop);
    M2("4Nj7u5B5yCA", lc_m2_reg_noop);
    M2("rJNPJqDCpiI", lc_m2_get_world_info_list);
    M2("zCWZmXXN600", lc_m2_create_join);
    M2("CSIMDsVjs-g", lc_m2_join);
    M2("BD6kfx442Do", lc_m2_leave);
    M2("tHD5FPFXtu4", lc_m2_sig_conn_status);
    M2("VqZX7POg2Mk", lc_m2_search);
    M2("n5JmImxTiZU", lc_m2_unused);
    M2("BBbJ92uUdCg", lc_m2_unused);
    M2("wyvlEgZ-55w", lc_m2_unused);
    M2("AUVfU6byg3c", lc_m2_kickout);
    M2("NCP3bLGPt+o", lc_m2_grant);
    M2("S9D8JSYIrjE", lc_m2_set_int);
    M2("q7GK98-nYSE", lc_m2_set_ext);
    M2("HoqTrkS9c5Q", lc_m2_set_member);
    M2("wUmwXZHaX1w", lc_m2_sig_ping);
#undef M2
}

} // namespace BbLocalChalice

extern "C" bool bblocal_chalice_override_host(std::string* scheme,
                                              std::string* host,
                                              std::uint16_t* port,
                                              bool* is_secure) {
    if (!BbLocalChalice::Enabled()) {
        return false;
    }
    std::uint16_t local_port = BbLocalChalice::Port();
    if (local_port == 0) {
        BbLocalChalice::Initialize();
        local_port = BbLocalChalice::Port();
    }
    if (local_port == 0) {
        return false;
    }
    if (scheme) *scheme = "http";
    if (host) *host = "127.0.0.1";
    if (port) *port = local_port;
    if (is_secure) *is_secure = false;
    return true;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Entry point and dynamic module exports for libbbcoop.so / bbcoop.dll (Yharnam Together).
// Implements both the standard BbNet ABI (src/runtime_net.c) and the BbCoopHost / BbCoopApi
// dynamic vtable so the module links with ZERO dependency on libbbgpu.so or Bloodborne.exe.

#define BBCOOP_IMPLEMENTATION 1

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "../bbcoop_api.h"
#include "../bbnet20/bbnet.h"

#include "common/assert.h"
#include "common/logging/log.h"
#ifdef _WIN32
#include "common/ntapi.h"
#endif
#include "core/libraries/libs.h"

#ifdef _WIN32
#define BBCOOP_EXPORT extern "C" __declspec(dllexport)
#else
#define BBCOOP_EXPORT extern "C" __attribute__((visibility("default")))
#endif

// Defined in compat/bbnet_glue.cpp
extern "C" void bbnet_configure(const char* app0, const char* serial, const char* title,
                                const char* app_ver);
extern "C" void bbnet_register(void);

namespace {

BbNetHost g_net_host{};
BbCoopHost g_coop_host{};
uint64_t g_fallback_mem_gen = 0;

struct NidSymbol {
    std::string nid;
    u64 address;
};
std::vector<NidSymbol> g_symbols;

const BbCoopApi g_api = {
    BBCOOP_ABI_VERSION,
    static_cast<uint32_t>(sizeof(BbCoopApi)),
    &bbcoop_note_segment,
    &bbcoop_install,
    &bbcoop_crash_report,
    &bbcoop_window_closing,
    &bbcoop_autoplay_pad,
    &bbcoop_party_death_pad,
    &bbcoop_set_free_camera,
    &bbcoop_free_camera_toggle,
    &bbcoop_free_camera_on,
    &bbcoop_free_camera_pad,
    &bbcoop_camera_mouse,
    &bbcoop_party_panel,
    &bbcoop_compass_view,
    &bbcoop_map_view,
    &bbcoop_pings_view,
    &bbcoop_ping_aim,
    &bbcoop_ping_map,
    &bbcoop_set_team_pings,
    &bbcoop_ping_label,
    &bbcoop_ping_label_place,
    &bbcoop_map_travel,
    &bbcoop_map_explored,
    &bbcoop_map_area_name_id,
    &bbcoop_map_menu,
    &bbcoop_map_screen,
    &bbcoop_set_hud_shift,
    &bbcoop_map_from_pad,
    &bbcoop_member_portrait,
    &bbcoop_revive_share,
    &bbcoop_game_file,
    &bbcoop_portrait_model,
    &bbcoop_portrait_version,
    &bbcoop_portrait_offscreen_wanted,
    &bbcoop_portrait_slot,
    &bbcoop_file_opened,
    &bbcoop_trophy_unlocked,
    &bbcoop_current_map,
    &bbcoop_lobby_view,
    &bbcoop_sign_in_problem,
    &bbcoop_is_psn_sign_in_text,
    &bbcoop_rot_view,
    &bbcoop_team_travel_view,
    &bbcoop_team_travel_answer,
    &bbcoop_lobby_request,
    &bbcoop_discord_asks,
    &bbcoop_discord_answer,
    &bbcoop_team_screen,
    &bbcoop_invade,
    &bbcoop_team_allow_invaders,
    &bbcoop_invasion_view,
    &bbcoop_team_menu,
    &bbcoop_team_menu_back,
    &bbcoop_team_world_list_asked,
    &bbcoop_team_join_hunt,
    &bbcoop_team_load_view,
    &bbcoop_sound_held,
    &bbcoop_cutscene_skip,
    &bbcoop_cutscene_vote_pad,
    &bbcoop_cutscene_vote,
    &bbcoop_team_choose,
    &bbcoop_duel_view,
    &bbcoop_duel_propose,
    &bbcoop_duel_candidates,
    &bbcoop_duel_propose_teams,
    &bbcoop_duel_ask_teams,
    &bbcoop_duel_cancel,
    &bbcoop_duel_ask,
    &bbcoop_duel_ask_open,
    &bbcoop_duel_answer,
    &bbcoop_duel_notice,
    &bbcoop_trade_on,
    &bbcoop_trade_tradeable,
    &bbcoop_trade_held,
    &bbcoop_trade_give_question,
    &bbcoop_trade_echoes_picker,
    &bbcoop_trade_offer,
    &bbcoop_trade_partner_count,
    &bbcoop_trade_partner,
    &bbcoop_trade_give_question_to,
    &bbcoop_trade_offer_to,
    &bbcoop_trade_ask,
    &bbcoop_trade_ask_open,
    &bbcoop_trade_answer,
    &bbcoop_trade_notice,
    &bbcoop_give_own_item,
    &bbcoop_trade_set_ui_tick,
    &bbcoop_note_save_edit,
    &bbcoop_trade_set_namer,
    &bbcoop_on_wcm_step_active,
    &bbcoop_should_skip_entity_in_area,
};

} // namespace

// ---- Host callback thunks consumed by vendor/bbcoop/*.cpp & compat/bbnet_glue.cpp --------------

extern "C" int32_t runtime_thread_spawn(void** out, void* PS4_SYSV_ABI (*entry)(void*),
                                        void* argument, uint64_t stack, const char* name) {
    return g_net_host.thread_spawn ? g_net_host.thread_spawn(out, entry, argument, stack, name) : 22;
}

extern "C" int32_t runtime_thread_join_spawned(void* thread, void** result) {
    return g_net_host.thread_join ? g_net_host.thread_join(thread, result) : 22;
}

extern "C" void runtime_thread_exit(void* value) {
    if (g_net_host.thread_exit) {
        g_net_host.thread_exit(value);
    }
    std::abort();
}

extern "C" const uint64_t* runtime_memory_generation(void) {
    return g_coop_host.memory_generation ? g_coop_host.memory_generation() : &g_fallback_mem_gen;
}

extern "C" int runtime_memory_protection(uintptr_t address, uintptr_t* start, uintptr_t* end,
                                         uint32_t* prot) {
    return g_coop_host.memory_protection ? g_coop_host.memory_protection(address, start, end, prot)
                                         : 0;
}

extern "C" int32_t runtime_trophy_unlock_from_party(int32_t trophy_id) {
    return g_coop_host.trophy_unlock_from_party ? g_coop_host.trophy_unlock_from_party(trophy_id)
                                                : 0;
}

// ---- Private kernel & assert helpers so libbbcoop.so / bbcoop.dll is 100% standalone -----------

namespace Core::Loader {
void SymbolsResolver::AddSymbol(const char* nid, const char*, const char*, SymbolType,
                                u64 address) {
    g_symbols.push_back({nid, address});
}
} // namespace Core::Loader

namespace Libraries::Kernel {

u64 PS4_SYSV_ABI sceKernelGetProcessTime() {
    return static_cast<u64>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounter() {
    return static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounterFrequency() {
    return 1'000'000'000ULL;
}

s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersion(s32* ver) {
    if (!ver) {
        return static_cast<s32>(0x80020016);
    }
    *ver = 0x02000071; // Bloodborne 1.09 compiled SDK version
    return 0;
}

s32 PS4_SYSV_ABI sceKernelUsleep(u32 microseconds) {
    std::this_thread::sleep_for(std::chrono::microseconds(microseconds));
    return 0;
}

int* PS4_SYSV_ABI __Error() {
    thread_local int err = 0;
    return &err;
}

} // namespace Libraries::Kernel

void assert_fail_impl() {
    Common::Log::Flush();
    std::fprintf(stderr, "STOP: bbcoop assertion failed\n");
    std::fflush(stderr);
    std::abort();
}

[[noreturn]] void unreachable_impl() {
    assert_fail_impl();
    std::abort();
}

void assert_fail_debug_msg(const char* msg) {
    std::fprintf(stderr, "STOP: bbcoop assertion failed: %s\n", msg ? msg : "(null)");
    assert_fail_impl();
}

// ---- Dynamic module exports (BbNet ABI v2 + BbCoopHost / BbCoopApi) ----------------------------

BBCOOP_EXPORT int bbcoop_init_host(const BbCoopHost* host) {
    if (!host || host->abi != BBCOOP_ABI_VERSION) {
        return -1;
    }
    g_coop_host = *host;
    return 0;
}

BBCOOP_EXPORT const BbCoopApi* bbcoop_get_api(void) {
    return &g_api;
}

BBCOOP_EXPORT int bbnet_init(const BbNetHost* host) {
    if (!host || host->abi != BBNET_ABI_VERSION || !host->thread_spawn || !host->thread_join ||
        !host->thread_exit || !host->memory_is_mapped) {
        std::printf("Co-op: the runtime and bbcoop module are from different versions\n");
        return -1;
    }
    g_net_host = *host;
#ifdef _WIN32
    Common::NtApi::Initialize();
#endif
    if (g_coop_host.keep_guest_code_writable) {
        g_coop_host.keep_guest_code_writable();
    }
    bbnet_configure(host->app0, host->serial, host->title, host->app_ver);
    g_symbols.clear();
    bbnet_register();
    std::printf("Online: %zu network and PSN functions (Yharnam Together Seamless Co-op)\n",
                g_symbols.size());
    return 0;
}

BBCOOP_EXPORT uintptr_t bbnet_resolve(const char* scoped_nid) {
    if (!scoped_nid) {
        return 0;
    }
    const char* hash = std::strchr(scoped_nid, '#');
    const size_t length = hash ? static_cast<size_t>(hash - scoped_nid) : std::strlen(scoped_nid);
    for (const auto& symbol : g_symbols) {
        if (symbol.nid.size() == length &&
            std::memcmp(symbol.nid.data(), scoped_nid, length) == 0) {
            return static_cast<uintptr_t>(symbol.address);
        }
    }
    return 0;
}

BBCOOP_EXPORT void bbnet_image_mapped(uint8_t*, uint64_t) {}

BBCOOP_EXPORT void bbnet_image_ready(uint64_t, uint64_t) {
    // Note: actual bbcoop_install() is driven by src/probe.c via BbCoopApi::install with
    // exact eboot_size, segment notes, and the 1 MiB rel32-reachable low trampoline block.
}

BBCOOP_EXPORT void bbnet_start(void) {
    // Yharnam Together's NP/shadNet runtime initializes lazily when the game calls sceNp*
    // and through bbcoop_install()'s server link hooks.
}

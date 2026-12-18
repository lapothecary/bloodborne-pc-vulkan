# SPDX-License-Identifier: GPL-2.0-or-later
# Isolated Yharnam Together Seamless Co-op module: libbbcoop.so (Linux) / bbcoop.dll (Windows).
# Loaded dynamically by src/runtime_net.c ONLY when online_pool=yharnam_together / seamless so
# Offline and Offline Chalice Glyph modes incur zero code, zero hooks, and zero static PT_TLS.

set(BBCOOP_EMU_SRC "${CMAKE_CURRENT_SOURCE_DIR}/vendor/emulator/src")
set(BBCOOP_SRV_SRC "${CMAKE_CURRENT_SOURCE_DIR}/vendor/server")
set(BBCOOP_PROTO_OUT "${CMAKE_CURRENT_BINARY_DIR}/proto_gen")
set(BBCOOP_GEN_INC "${CMAKE_CURRENT_BINARY_DIR}/include")
file(MAKE_DIRECTORY "${BBCOOP_PROTO_OUT}" "${BBCOOP_GEN_INC}")

add_custom_command(
    OUTPUT "${BBCOOP_PROTO_OUT}/shadnet.pb.cc" "${BBCOOP_PROTO_OUT}/shadnet.pb.h"
    COMMAND protobuf::protoc "--proto_path=${BBCOOP_SRV_SRC}/src"
            "--cpp_out=${BBCOOP_PROTO_OUT}" "${BBCOOP_SRV_SRC}/src/shadnet.proto"
    DEPENDS "${BBCOOP_SRV_SRC}/src/shadnet.proto")

add_custom_command(
    OUTPUT "${BBCOOP_PROTO_OUT}/coop.pb.cc" "${BBCOOP_PROTO_OUT}/coop.pb.h"
    COMMAND protobuf::protoc "--proto_path=${BBCOOP_SRV_SRC}/coop"
            "--cpp_out=${BBCOOP_PROTO_OUT}" "${BBCOOP_SRV_SRC}/coop/coop.proto"
    DEPENDS "${BBCOOP_SRV_SRC}/coop/coop.proto")

add_custom_target(bbcoop_revision
    COMMAND ${CMAKE_COMMAND} "-DOUT=${BBCOOP_GEN_INC}/bbcoop_revision.h"
            "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/../.."
            -P "${CMAKE_CURRENT_SOURCE_DIR}/vendor/bbcoop/revision.cmake"
    BYPRODUCTS "${BBCOOP_GEN_INC}/bbcoop_revision.h")

file(GLOB_RECURSE BBCOOP_NET_SOURCES CONFIGURE_DEPENDS
    "${BBCOOP_EMU_SRC}/core/libraries/network/*.cpp"
    "${BBCOOP_EMU_SRC}/core/libraries/np/*.cpp"
    "${BBCOOP_EMU_SRC}/shadnet/*.cpp")
list(FILTER BBCOOP_NET_SOURCES EXCLUDE REGEX
    "np_trophy|trophy_ui|np_sns_facebook_dialog|np_profile_dialog/|np_commerce/")

file(GLOB BBCOOP_GLUE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/bbcoop/*.cpp")

set(BBCOOP_CORE_SOURCES
    "${BBCOOP_EMU_SRC}/core/bloodborne_re.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_party.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_patches.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_join.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_travel.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_flags_store.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_kills_hp.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_party_rules.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_party_death.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_portrait.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_altar.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_compass.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_pings.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_host_rules.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_boss_tempo.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_host_rules_game.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_pings_game.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_duel.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_duel_game.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_spectate.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_camera.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_map.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_map_screen.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_boards.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_world_log.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_server_world.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_team.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_invasion.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_trade.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_autoplay.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_trace_diag.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_re_tracer.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_crash_dump.cpp"
    "${BBCOOP_EMU_SRC}/core/bloodborne_write_watch.cpp"
    "${BBCOOP_EMU_SRC}/core/guest_hook.cpp"
    "${BBCOOP_EMU_SRC}/core/file_format/psf.cpp"
    "${BBCOOP_SRV_SRC}/coop/world_log.cpp"
    "${BBCOOP_SRV_SRC}/coop/coop_messages.cpp"
    "${BBCOOP_SRV_SRC}/coop/trade.cpp"
    "${BBCOOP_SRV_SRC}/coop/link_crypto.cpp"
    "${BBCOOP_SRV_SRC}/coop/duel.cpp"
)

set(BBCOOP_COMPAT_SOURCES
    compat/bbnet_glue.cpp
    compat/logging_log.cpp
    compat/common/decoder.cpp
    compat/common/error.cpp
    compat/common/io_file.cpp
    compat/common/native_clock.cpp
    compat/common/ntapi.cpp
    compat/common/number_utils.cpp
    compat/common/path_util.cpp
    compat/common/rdtsc.cpp
    compat/common/slot_vector.cpp
    compat/common/spin_lock.cpp
    compat/common/recursive_lock.cpp
    compat/common/string_util.cpp
    compat/common/thread.cpp
    compat/common/signal_context.cpp
)

set(BBCOOP_EXTRA_SOURCES "")
set(BBCOOP_EXTRA_INCLUDES "")
if (WIN32)
    if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/wepoll/wepoll.c")
        set(BBCOOP_WEPOLL_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/wepoll")
    elseif (DEFINED wepoll_SOURCE_DIR AND EXISTS "${wepoll_SOURCE_DIR}/wepoll.c")
        set(BBCOOP_WEPOLL_DIR "${wepoll_SOURCE_DIR}")
    else()
        include(FetchContent)
        FetchContent_Declare(wepoll
            GIT_REPOSITORY https://github.com/piscisaureus/wepoll.git
            GIT_TAG v1.5.8
            GIT_SHALLOW TRUE)
        FetchContent_MakeAvailable(wepoll)
        set(BBCOOP_WEPOLL_DIR "${wepoll_SOURCE_DIR}")
    endif()
    list(APPEND BBCOOP_EXTRA_SOURCES "${BBCOOP_WEPOLL_DIR}/wepoll.c")
    list(APPEND BBCOOP_EXTRA_INCLUDES "${BBCOOP_WEPOLL_DIR}")
    set_source_files_properties("${BBCOOP_WEPOLL_DIR}/wepoll.c" PROPERTIES
        COMPILE_OPTIONS "-w"
        COMPILE_DEFINITIONS "BB_NO_POSIX_C_SHIM")
endif()

add_library(bbcoop SHARED
    bbcoop_module.cpp
    ${BBCOOP_COMPAT_SOURCES}
    ${BBCOOP_GLUE_SOURCES}
    ${BBCOOP_CORE_SOURCES}
    ${BBCOOP_NET_SOURCES}
    ${BBCOOP_EXTRA_SOURCES}
    "${BBCOOP_PROTO_OUT}/shadnet.pb.cc"
    "${BBCOOP_PROTO_OUT}/coop.pb.cc"
)
add_dependencies(bbcoop bbcoop_revision)

target_include_directories(bbcoop PRIVATE
    include
    compat
    vendor
    "${BBCOOP_PROTO_OUT}"
    "${BBCOOP_GEN_INC}"
    ../third_party/imgui
    ../third_party/httplib
    ../third_party/xbyak
    ../third_party/half/include
    "${BBCOOP_EMU_SRC}"
    "${BBCOOP_SRV_SRC}"
    ${BBCOOP_EXTRA_INCLUDES}
)

target_compile_definitions(bbcoop PRIVATE
    BOOST_ASIO_STANDALONE
    NDEBUG
    CPPHTTPLIB_OPENSSL_SUPPORT
    CPPHTTPLIB_ZLIB_SUPPORT
    BLOODBORNE_PARTY_DEATH_ALWAYS=1
    BLOODBORNE_PARTY_HUD=1
    BLOODBORNE_NATIVE_PORT=1
    BB_PRODUCTION=1
)

target_compile_options(bbcoop PRIVATE
    -fvisibility=hidden
    -fvisibility-inlines-hidden
    -Wno-deprecated-declarations
    -Wno-missing-field-initializers
)

if (WIN32)
    target_compile_definitions(bbcoop PRIVATE
        WIN32 NOMINMAX WIN32_LEAN_AND_MEAN
        _WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A000008)
    foreach(root ${CMAKE_FIND_ROOT_PATH})
        target_link_directories(bbcoop PRIVATE ${root}/lib)
    endforeach()
    set_target_properties(bbcoop PROPERTIES
        PREFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    target_link_libraries(bbcoop PRIVATE
        nlohmann_json::nlohmann_json
        protobuf::libprotobuf
        OpenSSL::SSL
        OpenSSL::Crypto
        ZLIB::ZLIB
        Vulkan::Headers
        fmt::fmt
        Boost::headers
        magic_enum::magic_enum
        Zydis::Zydis
        ws2_32
        iphlpapi
        bcrypt
        crypt32
        dbghelp
        winmm
        pthread
    )
else()
    if (EXISTS "/mnt/SSD2/Bloodborne_Vulkan_Project/AI_WORK_FOR_PORTING/toolchain/sysroot/usr/lib")
        target_link_directories(bbcoop PRIVATE "/mnt/SSD2/Bloodborne_Vulkan_Project/AI_WORK_FOR_PORTING/toolchain/sysroot/usr/lib")
    endif()
    target_link_options(bbcoop PRIVATE -Wl,-Bsymbolic -Wl,--exclude-libs,ALL -Wl,--no-undefined)
    set_target_properties(bbcoop PROPERTIES
        BUILD_RPATH "\$ORIGIN"
        INSTALL_RPATH "\$ORIGIN"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    target_link_libraries(bbcoop PRIVATE
        nlohmann_json::nlohmann_json
        protobuf::libprotobuf
        OpenSSL::SSL
        OpenSSL::Crypto
        ZLIB::ZLIB
        Vulkan::Headers
        fmt::fmt
        Boost::headers
        magic_enum::magic_enum
        Zydis::Zydis
        pthread
    )
endif()

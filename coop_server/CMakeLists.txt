# SPDX-License-Identifier: GPL-2.0-or-later
# Yharnam Together Seamless Co-op C++20 local & LAN server (bb-coop-server).
cmake_minimum_required(VERSION 3.20)
project(bb_coop_server VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

find_package(Qt6 REQUIRED COMPONENTS Core Network Sql Concurrent)
find_package(Qt6 QUIET COMPONENTS HttpServer)
find_package(Protobuf REQUIRED)

set(USE_QT_HTTPSERVER OFF)
if(Qt6HttpServer_FOUND AND NOT (Qt6_VERSION VERSION_LESS 6.8))
    set(USE_QT_HTTPSERVER ON)
    message(STATUS "bb-coop-server: using native Qt6::HttpServer (${Qt6_VERSION})")
else()
    message(STATUS "bb-coop-server: using built-in Qt6::Network HTTP/1.1 compat layer (Qt ${Qt6_VERSION})")
endif()

set(PROTO_OUT "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${PROTO_OUT}")

if(TARGET protobuf::protoc)
    set(PROTOC_BIN $<TARGET_FILE:protobuf::protoc>)
else()
    find_program(PROTOC_BIN NAMES protoc REQUIRED)
endif()

add_custom_command(
    OUTPUT "${PROTO_OUT}/shadnet.pb.cc" "${PROTO_OUT}/shadnet.pb.h"
    COMMAND "${PROTOC_BIN}"
            "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}/src"
            "--cpp_out=${PROTO_OUT}"
            "${CMAKE_CURRENT_SOURCE_DIR}/src/shadnet.proto"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/shadnet.proto"
    COMMENT "Generating shadnet protobuf sources"
)

add_custom_command(
    OUTPUT "${PROTO_OUT}/coop.pb.cc" "${PROTO_OUT}/coop.pb.h"
    COMMAND "${PROTOC_BIN}"
            "--proto_path=${CMAKE_CURRENT_SOURCE_DIR}/coop"
            "--cpp_out=${PROTO_OUT}"
            "${CMAKE_CURRENT_SOURCE_DIR}/coop/coop.proto"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/coop/coop.proto"
    COMMENT "Generating co-op protobuf sources"
)

set(COOP_SOURCES
    coop/coop_types.h
    coop/world_log.h
    coop/world_log.cpp
    coop/game_link.h
    coop/packet_routes.h
    coop/coop_stream.h
    coop/coop_messages.h
    coop/coop_messages.cpp
    coop/team_lobby.h
    coop/team_lobby.cpp
    coop/trade.h
    coop/trade.cpp
    coop/link_auth.h
    coop/link_crypto.cpp
    coop/invasions.h
    coop/invasions.cpp
    coop/duel.h
    coop/duel.cpp
    "${PROTO_OUT}/coop.pb.cc"
)

set(SERVER_SOURCES
    src/main.cpp
    src/watchdog.cpp
    src/bloodborne_reports.cpp
    src/webapi_routes_reports.cpp
    src/signed_accounts.h
    src/password_accounts.h
    src/password_accounts.cpp
    src/webapi_routes_password.h
    src/webapi_routes_password.cpp
    src/config.cpp
    src/config.h
    src/server.cpp
    src/server.h
    src/client_session.cpp
    src/client_session.h
    src/protocol.h
    src/stream_extractor.h
    src/database.cpp
    src/database.h
    src/cmd_account.cpp
    src/cmd_friend.cpp
    src/score_types.h
    src/score_db.h
    src/score_db.cpp
    src/score_cache.cpp
    src/score_cache.h
    src/score_files.h
    src/cmd_score.cpp
    src/proto_utils.h
    "${PROTO_OUT}/shadnet.pb.cc"
    src/matching.h
    src/cmd_matching.cpp
    src/link_server.h
    src/link_server.cpp
    src/admission.h
    src/admission.cpp
    src/admin.h
    src/admin.cpp
    src/http_gate.h
    src/http_gate.cpp
    src/server_link.h
    src/server_link.cpp
    src/region.h
    src/region.cpp
    src/directory_client.h
    src/directory_client.cpp
    src/bloodborne_world.h
    src/bloodborne_world.cpp
    src/lobby_friends.h
    src/lobby_friends.cpp
    src/lobby_friends_db.h
    src/lobby_friends_db.cpp
    src/bloodborne_party_boards.h
    src/bloodborne_party_boards.cpp
    ${COOP_SOURCES}
    src/webapi_server.h
    src/webapi_server.cpp
    src/webapi_auth.h
    src/webapi_auth.cpp
    src/webapi_routes_users.h
    src/webapi_routes_users.cpp
    src/webapi_routes_profile.h
    src/webapi_routes_profile.cpp
    src/webapi_routes_presence.h
    src/webapi_routes_presence.cpp
    src/webapi_routes_session.h
    src/webapi_routes_session.cpp
    src/bloodborne_summon_broker.h
    src/bloodborne_summon_broker.cpp
    src/webapi_routes_bloodborne.h
    src/webapi_routes_bloodborne.cpp
    src/webapi_routes_common.h
    src/bloodborne_backend_json.h
    src/bloodborne_backend_json.cpp
    src/bloodborne_backend.h
    src/bloodborne_backend.cpp
    src/bloodborne_backend_server.h
    src/bloodborne_backend_server.cpp
    src/stats_server.h
    src/stats_server.cpp
)

if(NOT USE_QT_HTTPSERVER)
    list(APPEND SERVER_SOURCES compat_http/qhttpserver_compat.cpp)
endif()

add_executable(bb-coop-server ${SERVER_SOURCES})

# Embed the exact same BB_SCM_REV as libbbcoop.so / bbcoop.dll so local clients pass build checks.
set(BB_REVISION_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/../gpu/bbcoop/vendor/bbcoop/revision.cmake")
if(EXISTS "${BB_REVISION_SCRIPT}")
    add_custom_target(coop_server_revision
        COMMAND "${CMAKE_COMMAND}"
                "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/include/bbcoop_revision.h"
                "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}/.."
                -P "${BB_REVISION_SCRIPT}"
        BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/include/bbcoop_revision.h")
    add_dependencies(bb-coop-server coop_server_revision)
else()
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/include")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/include/bbcoop_revision.h"
         "#pragma once\n#define BB_SCM_REV \"0000000\"\n")
endif()

qt_add_resources(bb-coop-server bloodborne_backend
    PREFIX "/backend"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}/backend"
    FILES "${CMAKE_CURRENT_SOURCE_DIR}/backend/ss_info_template.xml"
)

target_include_directories(bb-coop-server PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${PROTO_OUT}"
    "${CMAKE_CURRENT_BINARY_DIR}/include"
)

if(NOT USE_QT_HTTPSERVER)
    target_include_directories(bb-coop-server BEFORE PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/compat_http"
    )
endif()

if(TARGET protobuf::libprotobuf)
    set(PROTOBUF_TARGET protobuf::libprotobuf)
else()
    set(PROTOBUF_TARGET ${Protobuf_LIBRARIES})
    target_include_directories(bb-coop-server PRIVATE ${Protobuf_INCLUDE_DIRS})
endif()

target_link_libraries(bb-coop-server PRIVATE
    Qt6::Core
    Qt6::Network
    Qt6::Sql
    Qt6::Concurrent
    ${PROTOBUF_TARGET}
)
if(USE_QT_HTTPSERVER)
    target_link_libraries(bb-coop-server PRIVATE Qt6::HttpServer)
endif()

if(WIN32)
    target_compile_definitions(bb-coop-server PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
    target_link_libraries(bb-coop-server PRIVATE ws2_32)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(bb-coop-server PRIVATE
        -march=x86-64-v3 -mtune=generic -mno-avx512f
        -Wno-deprecated-declarations -Wno-unused-parameter)
endif()

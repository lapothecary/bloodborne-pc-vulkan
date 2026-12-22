// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// bb_vulkan: Out-of-Process Shared-Memory Flight Recorder Layout (V3)
// File: gpu/shim/bbport_crash_shm.h
//
// Shared between `bbport_crash_blackbox.cpp` (in-process writer, 0 B PT_TLS,
// lock-free atomic stores) and out-of-process crash watchers
// (`launcher_v2/bloodborne_starter.cpp` on Windows, `run.sh` on Linux).
//
// Even if the OS kernel terminates the game instantaneously without running
// any in-process handler (`0xC0000409 __fastfail`, `0xC0000374` heap check,
// Linux `SIGKILL`/OOM, or GPU driver abort), the sleeping parent watcher wakes
// up on process exit, reads this shared-memory ring buffer, and writes a full
// `logs/crash-external-YYYYMMDD_HHMMSS.log`.
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

namespace BbCrashShm {

inline constexpr std::uint64_t kMagic = 0x4242435253484D31ULL; // "BBCRSHM1"
inline constexpr std::uint32_t kVersion = 1u;
inline constexpr std::size_t kFlightCap = 128u; // Must match kFlightRingCap (power of 2)

struct alignas(64) FlightEntryShm {
    std::uint64_t seq;      // Odd = writing, Even (!= 0) = committed
    std::uint64_t time_us;
    std::uint32_t frame;
    std::uint32_t tid;
    char thread[20];
    char category[16];
    char detail[168];
    char _pad[28];          // Pad to exact 256 bytes (4 cache lines)
};
static_assert(sizeof(FlightEntryShm) == 256u, "FlightEntryShm must be 256 bytes");

struct alignas(64) Block {
    std::uint64_t magic;
    std::uint32_t version;
    std::uint32_t pid;
    std::uint64_t boot_unix_sec;
    std::uint32_t clean_exit;                // 1 = intentional Exit Game / Exit to Desktop / Window Close
    std::uint32_t in_process_report_written; // 1 = logs/crash-*.log or crash-assert.log written
    std::uint32_t frame_counter;
    std::uint32_t has_player_pos;
    float player_x;
    float player_y;
    float player_z;
    std::uint32_t _reserved0;
    std::uint64_t flight_write_idx;
    char build_tag[32];
    char build_commit[32];
    char last_report_path[256];
    char _header_pad[128];                   // Header total = 512 bytes
    FlightEntryShm entries[kFlightCap];      // 128 * 256 = 32,768 bytes
};
static_assert(offsetof(Block, entries) == 512u, "BbCrashShm::Block header must be 512 bytes");
static_assert(sizeof(Block) == 512u + 128u * 256u, "BbCrashShm::Block size mismatch");

} // namespace BbCrashShm

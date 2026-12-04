// SPDX-License-Identifier: GPL-2.0-or-later
// Built-in Offline Chalice Glyph Server (BB_ONLINE=1 + BB_NET_BACKEND=local_chalice).
// Runs a pure C++20 loopback HTTP server strictly on 127.0.0.1 inside libbbnet20.so:
//   - Serves curated data/chalice_glyphs.json (+ optional <user>/custom_glyphs.json)
//   - Deterministic Isaac-style seed fallback for any valid [a-z0-9]{1,8} glyph
//   - Full Makeshift Altar (/channel/random_join) & Chalice Search support
//   - Minimal local-only PSN/NP/Matching2 stubs so "Play Online" enters Hunter's Dream
//     instantly with zero external connections, zero accounts, and zero Python processes.
#pragma once

#include <cstdint>
#include <string>

namespace Core::Loader {
class SymbolsResolver;
}

namespace BbLocalChalice {

// True when BB_ONLINE=1 and BB_NET_BACKEND=local_chalice.
bool Enabled();

// Starts the loopback HTTP server on 127.0.0.1 and loads data/chalice_glyphs.json.
void Initialize();

// Cleanly stops the HTTP server and background threads.
void Shutdown();

// Registers local-only NP/Auth/Score/WebAPI/Signaling/Matching2 imports.
void Register(Core::Loader::SymbolsResolver* sym);

// Returns the bound 127.0.0.1 port (0 if not running).
std::uint16_t Port();

} // namespace BbLocalChalice

// C-linkage hook called by sceHttp's ApplyHostOverride() when local_chalice mode is active.
extern "C" bool bblocal_chalice_override_host(std::string* scheme,
                                              std::string* host,
                                              std::uint16_t* port,
                                              bool* is_secure);

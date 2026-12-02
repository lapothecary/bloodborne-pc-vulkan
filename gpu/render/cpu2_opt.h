// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <cstdlib>

namespace BbCpu2Opt {

struct Counters {
    std::uint64_t smp_l1_hits = 0;
    std::uint64_t smp_l1_total = 0;
    std::uint64_t pass_skip_hits = 0;
    std::uint64_t pass_skip_total = 0;
    std::uint64_t cull_pre_skips = 0;
    std::uint64_t pso_fast_hits = 0;
    std::uint64_t flat_inv_skips = 0;
    std::uint64_t vel_dup_skips = 0;
    std::uint64_t vsm_page_skips = 0;
};

// Stage-A-only plain counters (written solely by bb:GpuComm, read lazily by HUD logger every 15s).
// Zero static TLS, zero atomic bus locks on hot paths.
inline Counters g_counters{};

[[nodiscard]] inline bool Enabled() noexcept {
    static const bool s_on = []() noexcept -> bool {
        const char* env = std::getenv("BB_CPU2_OPT");
        return !(env && env[0] == '0');
    }();
    return s_on;
}

} // namespace BbCpu2Opt

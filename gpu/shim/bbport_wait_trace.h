// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: BB_WAIT_TRACE=1 — where the time waiting for GPU ticks (Scheduler::Wait, "GPU ticks"
// in the frame stats) goes: each wait is attributed to its thread and call stack, and the
// frame stats print the stacks that waited longest. Diagnostic only (a backtrace per wait).
#pragma once

#include <chrono>
#include <cstdint>

#ifndef BB_DIAG_TRACERS
#define BB_DIAG_TRACERS 0
#endif

namespace BbWaitTrace {
#if BB_DIAG_TRACERS
bool Enabled();

/// Measures one wait and attributes it to the calling stack (when enabled).
class Scope {
public:
    Scope();
    ~Scope();

private:
    void* frames[10];
    int depth = 0;
    std::chrono::steady_clock::time_point start;
};

/// Prints the stacks that waited longest since the last report, as a share of `window_s`.
void Report(double window_s);
#else
inline constexpr bool Enabled() noexcept { return false; }

class Scope {
public:
    Scope() noexcept = default;
    ~Scope() noexcept = default;
};

inline void Report(double) noexcept {}
#endif
} // namespace BbWaitTrace

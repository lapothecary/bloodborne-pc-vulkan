// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: checks that stop the port (exit code 23) with a message in the GPU log.
#pragma once

#include "common/logging/log.h"

#ifndef BB_HOST_EXPORT
#define BB_HOST_EXPORT
#endif

/// Stops the port; noreturn in practice (assert.cpp).
BB_HOST_EXPORT void assert_fail_impl();
[[noreturn]] BB_HOST_EXPORT void unreachable_impl();
/// Marks intentional user-initiated process exit so background worker threads tearing down
/// alongside ExitProcess/_Exit do not emit spurious logs/crash-assert.log reports.
BB_HOST_EXPORT void bb_mark_clean_shutdown() noexcept;
/// Optional hooks registered by BbCrashBlackBox so clean exits & assert reports update
/// the out-of-process shared-memory Flight Recorder without adding link dependencies to tests.
BB_HOST_EXPORT void bb_register_crash_hooks(void (*on_clean_shutdown)() noexcept,
                                            void (*on_assert_written)(const char*) noexcept) noexcept;

#define ASSERT(cond)                                                                               \
    do {                                                                                           \
        if (!(cond)) [[unlikely]] {                                                                \
            LOG_CRITICAL(Debug, "Assertion Failed! ({})", #cond);                                  \
            assert_fail_impl();                                                                    \
        }                                                                                          \
    } while (false)

#define ASSERT_MSG(cond, ...)                                                                      \
    do {                                                                                           \
        if (!(cond)) [[unlikely]] {                                                                \
            LOG_CRITICAL(Debug, "Assertion Failed!\n" __VA_ARGS__);                                \
            assert_fail_impl();                                                                    \
        }                                                                                          \
    } while (false)

#define UNREACHABLE()                                                                              \
    do {                                                                                           \
        LOG_CRITICAL(Debug, "Unreachable code!");                                                  \
        unreachable_impl();                                                                        \
    } while (false)

#define UNREACHABLE_MSG(...)                                                                       \
    do {                                                                                           \
        LOG_CRITICAL(Debug, "Unreachable code!\n" __VA_ARGS__);                                    \
        unreachable_impl();                                                                        \
    } while (false)

// Checks that cost something on hot paths: compiled out (as in release builds before).
#define DEBUG_ASSERT(cond)                                                                         \
    do {                                                                                           \
    } while (false)
#define DEBUG_ASSERT_MSG(cond, ...)                                                                \
    do {                                                                                           \
    } while (false)

#define UNIMPLEMENTED() ASSERT_MSG(false, "Unimplemented code!")
#define UNIMPLEMENTED_MSG(...) ASSERT_MSG(false, __VA_ARGS__)
#define UNIMPLEMENTED_IF(cond) ASSERT_MSG(!(cond), "Unimplemented code!")
#define UNIMPLEMENTED_IF_MSG(cond, ...) ASSERT_MSG(!(cond), __VA_ARGS__)

/// ASSERT, then `otherwise` if execution continued past a failed check.
#define ASSERT_OR_EXECUTE(cond, otherwise)                                                         \
    do {                                                                                           \
        ASSERT(cond);                                                                              \
        if (!(cond)) [[unlikely]] {                                                                \
            otherwise                                                                              \
        }                                                                                          \
    } while (false)

#define ASSERT_OR_EXECUTE_MSG(cond, otherwise, ...)                                                \
    do {                                                                                           \
        ASSERT_MSG(cond, __VA_ARGS__);                                                             \
        if (!(cond)) [[unlikely]] {                                                                \
            otherwise                                                                              \
        }                                                                                          \
    } while (false)

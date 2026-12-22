// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: GPU-side check failures stop the port with exit code 23.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include "common/assert.h"
#include "common/logging/log.h"
#include <execinfo.h>
#include <unistd.h>

// bb-probe (probe.c): set while the port restarts itself through run.sh. The device fd is closed
// before exec; Vulkan calls failing then are not errors: this thread waits for the exec instead.
#ifdef _WIN32
extern "C" volatile int runtime_restarting;
#else
extern "C" __attribute__((weak)) volatile int runtime_restarting; // absent in the tests
#endif

bool g_bb_assert_throws = false;
static std::atomic<bool> g_bb_clean_shutdown{false};
static std::atomic<void (*)() noexcept> g_clean_shutdown_hook{nullptr};
static std::atomic<void (*)(const char*) noexcept> g_assert_written_hook{nullptr};

void bb_register_crash_hooks(void (*on_clean_shutdown)() noexcept,
                             void (*on_assert_written)(const char*) noexcept) noexcept {
    g_clean_shutdown_hook.store(on_clean_shutdown, std::memory_order_release);
    g_assert_written_hook.store(on_assert_written, std::memory_order_release);
}

void bb_mark_clean_shutdown() noexcept {
    g_bb_clean_shutdown.store(true, std::memory_order_release);
    if (auto fn = g_clean_shutdown_hook.load(std::memory_order_acquire)) {
        fn();
    }
}

void assert_fail_impl() {
    if (g_bb_assert_throws) {
        throw std::runtime_error("assertion failed");
    }
    if (g_bb_clean_shutdown.load(std::memory_order_acquire) ||
        (&runtime_restarting && runtime_restarting)) {
        for (;;) {
            pause();
        }
    }
    std::fflush(stdout);
    // The calls that led here (module+offset: addr2line -e out/gpu/libbbgpu.so).
    void* frames[48];
    const int depth = backtrace(frames, 48);
    std::fputs("Assertion call stack:\n", stderr);
    backtrace_symbols_fd(frames, depth, STDERR_FILENO);
    std::fputs("STOP: GPU library assertion failed (see GPU log above)\n", stderr);
    std::fflush(stderr);
    char dir_buf[896]{};
    char path_buf[1024]{};
    const char* data_dir = std::getenv("BB_DATA_DIR");
    if (data_dir && data_dir[0] != '\0') {
        std::snprintf(dir_buf, sizeof(dir_buf), "%s/logs", data_dir);
    } else {
        std::snprintf(dir_buf, sizeof(dir_buf), "logs");
    }
#ifdef _WIN32
    ::mkdir(dir_buf);
#else
    ::mkdir(dir_buf, 0755);
#endif
    std::snprintf(path_buf, sizeof(path_buf), "%s/crash-assert.log", dir_buf);
    int log_fd = ::open(path_buf, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (log_fd < 0 && std::strcmp(dir_buf, "logs") != 0) {
#ifdef _WIN32
        ::mkdir("logs");
#else
        ::mkdir("logs", 0755);
#endif
        std::snprintf(path_buf, sizeof(path_buf), "logs/crash-assert.log");
        log_fd = ::open(path_buf, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    }
    if (log_fd >= 0) {
        const char hdr[] = "STOP: GPU library assertion failed\nAssertion call stack:\n";
        (void)::write(log_fd, hdr, sizeof(hdr) - 1);
        backtrace_symbols_fd(frames, depth, log_fd);
        ::close(log_fd);
        if (auto fn = g_assert_written_hook.load(std::memory_order_acquire)) {
            fn(path_buf);
        }
    }
    std::_Exit(23);
}

[[noreturn]] void unreachable_impl() {
    assert_fail_impl();
    throw std::runtime_error("Unreachable code");
}

void assert_fail_debug_msg(const char* msg) {
    LOG_CRITICAL(Debug, "Assertion Failed!\n{}", msg);
    assert_fail_impl();
}

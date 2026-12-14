// SPDX-License-Identifier: GPL-2.0-or-later
// Cross-platform atomic futex wait/notify helper.
// Linux: delegates directly to C++20 std::atomic::wait/notify (FUTEX_PRIVATE).
// Windows: MinGW libc++ std::atomic::wait polls via yield/Sleep(0) instead of blocking in the
// kernel, causing priority inversion and 50-85 ms starvation stalls on 6-core and hybrid P+E CPUs.
// Routes through dynamically resolved Win32 WaitOnAddress / WakeByAddressSingle / WakeByAddressAll.
#pragma once

#include <atomic>
#include <bit>
#include <cstdint>
#include <type_traits>

namespace Common {

template <typename T>
inline void AtomicWait(const std::atomic<T>& atom, T expected,
                       std::memory_order order = std::memory_order_seq_cst) noexcept {
    static_assert(sizeof(T) == 4 || sizeof(T) == 8,
                  "AtomicWait supports 32-bit and 64-bit atomics");
    static_assert(sizeof(std::atomic<T>) == sizeof(T) && alignof(std::atomic<T>) == alignof(T));
    static_assert(std::is_trivially_copyable_v<T>);
#if defined(_WIN32)
    (void)order;
    if constexpr (sizeof(T) == 4) {
        bb_win32_wait_u32(&atom, std::bit_cast<std::uint32_t>(expected));
    } else {
        bb_win32_wait_u64(&atom, std::bit_cast<std::uint64_t>(expected));
    }
#else
    atom.wait(expected, order);
#endif
}

template <typename T>
inline void AtomicNotifyOne(std::atomic<T>& atom) noexcept {
    static_assert(sizeof(T) == 4 || sizeof(T) == 8,
                  "AtomicNotifyOne supports 32-bit and 64-bit atomics");
    static_assert(sizeof(std::atomic<T>) == sizeof(T) && alignof(std::atomic<T>) == alignof(T));
#if defined(_WIN32)
    if constexpr (sizeof(T) == 4) {
        bb_win32_wake_one_u32(&atom);
    } else {
        bb_win32_wake_one_u64(&atom);
    }
#else
    atom.notify_one();
#endif
}

template <typename T>
inline void AtomicNotifyAll(std::atomic<T>& atom) noexcept {
    static_assert(sizeof(T) == 4 || sizeof(T) == 8,
                  "AtomicNotifyAll supports 32-bit and 64-bit atomics");
    static_assert(sizeof(std::atomic<T>) == sizeof(T) && alignof(std::atomic<T>) == alignof(T));
#if defined(_WIN32)
    if constexpr (sizeof(T) == 4) {
        bb_win32_wake_all_u32(&atom);
    } else {
        bb_win32_wake_all_u64(&atom);
    }
#else
    atom.notify_all();
#endif
}

} // namespace Common

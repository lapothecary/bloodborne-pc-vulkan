// SPDX-License-Identifier: GPL-2.0-or-later
// Unified fault-safe guest memory access primitives for gpu/shim/.
//
// Fast path: direct range-checked memcpy when inside the loaded eboot.bin image
// or PS4 DMEM/flexible mapped regions registered via ConfigureFastPath().
// Safe fallback: process_vm_readv() (Linux kernel syscall; Windows ReadProcessMemory
// shim in gpu/platform/win32/posix_win32.cpp) so MAIN heap singletons (WorldChrMan,
// MenuMan, FieldArea, etc.) and host-allocated guest objects work identically on
// Linux and Windows without faulting.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/uio.h>
#include <type_traits>
#include <unistd.h>

namespace BbGuestMem {

inline constexpr std::uintptr_t kMinUserAddr = 0x10000u;
inline constexpr std::uintptr_t kDefaultImageBase = 0x800000000ull;

using IsMappedFn = int (*)(std::uintptr_t address, std::uint64_t size);

inline std::atomic<std::uintptr_t> g_fast_image_base{0};
inline std::atomic<std::size_t> g_fast_image_size{0};
inline std::atomic<IsMappedFn> g_mapped_probe{nullptr};

/// Registers the loaded guest ELF image span and runtime_memory_is_mapped probe once at boot.
inline void ConfigureFastPath(std::uintptr_t image_base, std::size_t image_size,
                              IsMappedFn mapped_probe) noexcept {
    g_fast_image_base.store(image_base, std::memory_order_release);
    g_fast_image_size.store(image_size, std::memory_order_release);
    g_mapped_probe.store(mapped_probe, std::memory_order_release);
}

inline std::uintptr_t FastImageBaseOrDefault() noexcept {
    const std::uintptr_t base = g_fast_image_base.load(std::memory_order_acquire);
    return base != 0u ? base : kDefaultImageBase;
}

inline bool IsCanonicalUserRange(std::uintptr_t addr, std::size_t len,
                                 std::uintptr_t min_addr = kMinUserAddr) noexcept {
    if (addr < min_addr) {
        return false;
    }
    if ((static_cast<std::uint64_t>(addr) >> 48) != 0ull) {
        return false;
    }
    if (len > 0u && addr + len < addr) {
        return false;
    }
    return true;
}

/// Strictly async-signal-safe byte read (no mutexes, no runtime table lookups).
/// Safe for crash-handler / signal-context telemetry (e.g. bbport_crash_blackbox.cpp).
inline bool SafeReadBytesSyscallOnly(std::uintptr_t addr, void* dst, std::size_t len,
                                     std::uintptr_t min_addr = kMinUserAddr) noexcept {
    if (len == 0u) {
        return true;
    }
    if (!dst || !IsCanonicalUserRange(addr, len, min_addr)) {
        return false;
    }
    struct iovec local_iov{dst, len};
    struct iovec remote_iov{reinterpret_cast<void*>(addr), len};
    const ssize_t n = ::process_vm_readv(::getpid(), &local_iov, 1, &remote_iov, 1, 0);
    return n == static_cast<ssize_t>(len);
}

/// Fast-path + safe-fallback guest byte read.
/// Uses the registered (or caller-supplied) ELF image span and DMEM mapped probe for zero-syscall
/// reads, then falls back cleanly to process_vm_readv / ReadProcessMemory for MAIN heap singletons.
inline bool SafeReadBytes(std::uintptr_t addr, void* dst, std::size_t len,
                          std::uintptr_t image_base = 0u, std::size_t image_size = 0u) noexcept {
    if (len == 0u) {
        return true;
    }
    if (!dst || !IsCanonicalUserRange(addr, len)) {
        return false;
    }
    const std::uintptr_t base =
        image_base != 0u ? image_base : g_fast_image_base.load(std::memory_order_acquire);
    const std::size_t size =
        image_size != 0u ? image_size : g_fast_image_size.load(std::memory_order_acquire);
    const bool in_image =
        (base != 0u && size != 0u && addr >= base && (addr - base) <= size &&
         len <= size - (addr - base));
    if (in_image) {
        std::memcpy(dst, reinterpret_cast<const void*>(addr), len);
        return true;
    }
    if (const IsMappedFn probe = g_mapped_probe.load(std::memory_order_acquire);
        probe && probe(addr, static_cast<std::uint64_t>(len)) != 0) {
        std::memcpy(dst, reinterpret_cast<const void*>(addr), len);
        return true;
    }
    return SafeReadBytesSyscallOnly(addr, dst, len);
}

template <typename T>
inline bool SafeRead(std::uintptr_t addr, T& out, std::uintptr_t image_base = 0u,
                     std::size_t image_size = 0u) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    return SafeReadBytes(addr, &out, sizeof(T), image_base, image_size);
}

/// Fault-safely reads a 64-bit guest pointer and validates that it is a canonical user pointer
/// (>= kMinUserAddr).
inline bool SafeReadPtr(std::uintptr_t addr, std::uintptr_t& out, std::uintptr_t image_base = 0u,
                        std::size_t image_size = 0u) noexcept {
    std::uint64_t raw = 0u;
    if (!SafeRead(addr, raw, image_base, image_size)) {
        out = 0u;
        return false;
    }
    if (!IsCanonicalUserRange(static_cast<std::uintptr_t>(raw), 1u)) {
        out = 0u;
        return false;
    }
    out = static_cast<std::uintptr_t>(raw);
    return true;
}

template <typename T>
inline bool SafeReadAt(std::uintptr_t base, std::uintptr_t offset, T& out,
                       std::uintptr_t image_base = 0u, std::size_t image_size = 0u) noexcept {
    if (base < kMinUserAddr || base + offset < base) {
        return false;
    }
    return SafeRead(base + offset, out, image_base, image_size);
}

/// Write-fault-safe byte write using `process_vm_writev` (Linux) / `ntdll!NtWriteVirtualMemory`
/// (Windows). Fails cleanly in O(1) without faulting on unmapped, read-only, or concurrently
/// unmapped pages (never assumes `in_image` / `mapped_probe` implies writable, and never calls
/// `VirtualQuery`, which scans all PTEs across the 2.3 GiB guest heap view on Windows).
inline bool SafeWriteBytesSyscallOnly(std::uintptr_t addr, const void* src, std::size_t len,
                                      std::uintptr_t min_addr = kMinUserAddr) noexcept {
    if (len == 0u) {
        return true;
    }
    if (!src || !IsCanonicalUserRange(addr, len, min_addr)) {
        return false;
    }
    struct iovec local_iov{const_cast<void*>(src), len};
    struct iovec remote_iov{reinterpret_cast<void*>(addr), len};
    const ssize_t n = ::process_vm_writev(::getpid(), &local_iov, 1, &remote_iov, 1, 0);
    return n == static_cast<ssize_t>(len);
}

inline bool SafeWriteBytes(std::uintptr_t addr, const void* src, std::size_t len,
                           std::uintptr_t image_base = 0u, std::size_t image_size = 0u) noexcept {
    (void)image_base;
    (void)image_size;
    return SafeWriteBytesSyscallOnly(addr, src, len);
}

template <typename T>
inline bool SafeWrite(std::uintptr_t addr, const T& val, std::uintptr_t image_base = 0u,
                      std::size_t image_size = 0u) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    return SafeWriteBytes(addr, &val, sizeof(T), image_base, image_size);
}

template <typename T>
inline bool SafeWriteAt(std::uintptr_t base, std::uintptr_t offset, const T& val,
                        std::uintptr_t image_base = 0u, std::size_t image_size = 0u) noexcept {
    if (base < kMinUserAddr || base + offset < base) {
        return false;
    }
    return SafeWrite(base + offset, val, image_base, image_size);
}

/// Fast readability probe for an address range [addr, addr + len).
/// Checks ELF image range & DMEM table first, falling back to a per-page syscall probe so
/// unmapped/PROT_NONE holes inside multi-page ranges are caught reliably.
inline bool IsReadableRange(std::uintptr_t addr, std::size_t len, std::uintptr_t image_base = 0u,
                            std::size_t image_size = 0u) noexcept {
    if (len == 0u || !IsCanonicalUserRange(addr, len)) {
        return false;
    }
    const std::uintptr_t base =
        image_base != 0u ? image_base : g_fast_image_base.load(std::memory_order_acquire);
    const std::size_t size =
        image_size != 0u ? image_size : g_fast_image_size.load(std::memory_order_acquire);
    if (base != 0u && size != 0u && addr >= base && (addr - base) <= size &&
        len <= size - (addr - base)) {
        return true;
    }
    if (const IsMappedFn probe = g_mapped_probe.load(std::memory_order_acquire);
        probe && probe(addr, static_cast<std::uint64_t>(len)) != 0) {
        return true;
    }
    constexpr std::size_t kPageSize = 4096u;
    std::uintptr_t cur = addr;
    const std::uintptr_t end = addr + len;
    while (cur < end) {
        std::uint8_t byte_probe = 0u;
        if (!SafeReadBytesSyscallOnly(cur, &byte_probe, 1u)) {
            return false;
        }
        const std::uintptr_t next_page = (cur & ~std::uintptr_t(kPageSize - 1u)) + kPageSize;
        if (next_page <= cur) {
            break;
        }
        cur = next_page;
    }
    return true;
}

} // namespace BbGuestMem

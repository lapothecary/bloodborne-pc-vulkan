#pragma once
// Fast lock-free and spinlock synchronization helpers for multi-threaded
// Dantelion2 GX deferred command-list submission (`0x2194340`, `0x219d2c0`,
// `0x21b4050`, `0x21b4a00`, `0x21b4b00`).

#include <cstddef>
#include <cstdint>
#include <immintrin.h>

#include "gx_runtime_vma_and_tls.h"

extern "C" {
// 16 cache-line-isolated TTAS spinlock words defined in GXRenderJobQueueAndFlipPacer.cpp.
// Shared across all GXRenderJobQueue::jobQueueMutex call sites (all inside dantelion_gx).
// Explicit hidden visibility is mandatory so Stage-1 ELF -fPIC emits direct RIP-relative
// `leaq` instead of `@GOTPCREL` (which LLVM's Win32 COFF assembler miscompiles into a
// direct `movq` reading zeroed `.bss` contents as a NULL base pointer).
__attribute__((visibility("hidden"), aligned(64))) extern uint32_t g_gx_job_queue_spinlocks[16 * 16];
}

namespace gx_fast_sync {

inline uint32_t* JobQueueSpinlockSlot(const void* queue) noexcept {
    const uintptr_t h = (reinterpret_cast<uintptr_t>(queue) >> 6) ^
                        (reinterpret_cast<uintptr_t>(queue) >> 12);
    return &g_gx_job_queue_spinlocks[(h & 15u) * 16u];
}

inline void LockJobQueue(const void* queue) noexcept {
    uint32_t* lock = JobQueueSpinlockSlot(queue);
    uint32_t spins = 0u;
    for (;;) {
        if (__atomic_exchange_n(lock, 1u, __ATOMIC_ACQUIRE) == 0u) [[likely]] {
            return;
        }
        while (__atomic_load_n(lock, __ATOMIC_RELAXED) != 0u) {
            if ((++spins & 255u) == 0u) {
                __gx_sysv_yield();
            } else {
                _mm_pause();
            }
        }
    }
}

inline void UnlockJobQueue(const void* queue) noexcept {
    uint32_t* lock = JobQueueSpinlockSlot(queue);
    __atomic_store_n(lock, 0u, __ATOMIC_RELEASE);
}

// Lock-free slot acquisition from `GXContextStateShadowPool` (`pCtxPool`).
// Verified: 100% of readers/writers of `pCtxPool + 0x28` (`allocatedUsed`) and
// `pCtxPool + 0x30` (`poolMutex`) reside inside dantelion_gx (`0x2194340`,
// `0x219d2c0`, `0x21b4050`, plus frame-flip idle resets).
inline uint8_t* AcquireContextShadowSlotLockFree(uint8_t* pCtxPool) noexcept {
    uint8_t* const pBegin = *reinterpret_cast<uint8_t* const*>(pCtxPool + 0x08);
    uint8_t* const pEnd   = *reinterpret_cast<uint8_t* const*>(pCtxPool + 0x10);
    const uint64_t capacity = static_cast<uint64_t>(pEnd - pBegin) / 0xF0ULL;
    auto* used_ptr = reinterpret_cast<uint32_t*>(pCtxPool + 0x28);

    uint32_t cur = __atomic_load_n(used_ptr, __ATOMIC_RELAXED);
    while (static_cast<uint64_t>(cur) < capacity) {
        if (__atomic_compare_exchange_n(
                used_ptr, &cur, cur + 1u, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) [[likely]] {
            return pBegin + static_cast<uint64_t>(cur) * 0xF0ULL;
        }
    }
    return nullptr;
}

// Exact 1:1 inline fast path for `GXLinearRingBuffer_Allocate` (`0x0e45560`).
// Falls back to `0x0e45560` whenever a new slab must be allocated from the backing heap.
inline void* LinearRingAllocateFast(void* ring_raw, size_t size, size_t align) noexcept {
    auto* ring = static_cast<uint8_t*>(ring_raw);
    const uintptr_t cur = *reinterpret_cast<const uintptr_t*>(ring + 0x28);
    const uintptr_t end = *reinterpret_cast<const uintptr_t*>(ring + 0x20);
    if (cur != 0u) [[likely]] {
        const uintptr_t mask    = ~(static_cast<uintptr_t>(align) - 1u);
        const uintptr_t aligned = (cur + align - 1u) & mask;
        if (end >= aligned && (end - aligned) >= size) [[likely]] {
            *reinterpret_cast<uintptr_t*>(ring + 0x28) = aligned + size;
            *reinterpret_cast<uint32_t*>(ring + 0x14) += 1u;
            return reinterpret_cast<void*>(aligned);
        }
    }
    return reinterpret_cast<void* (GX_SYSV_ABI *)(void*, size_t, size_t)>(GX_VMA(0x0e45560ULL))(
        ring_raw, size, align);
}

} // namespace gx_fast_sync

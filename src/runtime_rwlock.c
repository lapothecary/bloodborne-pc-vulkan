// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
/* Lock-free atomic PS4 rwlocks (WaitOnAddress on Windows, futex on Linux):
 * - Single 32-bit atomic state word: [bit 31: writer active | bits 20..30: waiting writers |
 *   bits 0..19: active readers]. Uncontended rdlock/wrlock/unlock take 1 atomic RMW, zero
 *   global mutexes, zero heap allocations, and zero syscalls.
 * - Fixed static pool validates arbitrary guest handles (0x1, 0xdead) in O(1) without locking.
 * - Per-thread TLS array tracks active read locks for exact POSIX/Orbis EDEADLK / EPERM /
 *   recursive rdlock semantics without global holder lists or calloc/free. */
#define _GNU_SOURCE
#include "runtime.h"
#include "../gpu/shim/bb_env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <unistd.h>

#ifndef _WIN32
#include <linux/futex.h>
#include <sys/syscall.h>
#endif

#define RW_WRITER       0x80000000u
#define RW_WWAIT_SHIFT  20u
#define RW_WWAIT_ONE    (1u << RW_WWAIT_SHIFT)
#define RW_WWAIT_MASK   0x7FF00000u
#define RW_READERS_MASK 0x000FFFFFu
#define RW_POOL_SLOTS   4096u
#define TLS_RW_MAX      64u

typedef struct Rwlock {
    uint32_t state;
    uint32_t read_waiters;
    uint32_t writer_tid;
    uint32_t alive;
    struct Rwlock *next; /* only used for rare >4096 heap overflow */
} Rwlock;

typedef struct { int64_t seconds, nanoseconds; } GuestTime;

typedef struct {
    Rwlock *lock;
    uint32_t count;
} TlsReadEntry;

static Rwlock rw_pool[RW_POOL_SLOTS];
static uint32_t rw_pool_bump = 0;
static Rwlock *rw_overflow_head = NULL;
static uint32_t rw_meta_lock = 0;
static size_t created, reads, writes, unlocks;

static _Thread_local TlsReadEntry tls_reads[TLS_RW_MAX];
static _Thread_local uint32_t tls_read_n = 0;

static int rw_stats_verbose(void) {
    static int cached = -1;
    if (cached < 0) cached = bb_env_on("BB_VERBOSE_RUNTIME") ? 1 : 0;
    return cached;
}

static inline uint32_t rw_tid(void) {
#ifdef _WIN32
    return bb_win32_tid();
#else
    static _Thread_local uint32_t cached_tid = 0;
    if (!cached_tid) {
        long t = syscall(SYS_gettid);
        cached_tid = t > 0 ? (uint32_t)t : 1u;
    }
    return cached_tid;
#endif
}

static inline void rw_wake_all(uint32_t *addr) {
#ifdef _WIN32
    bb_win32_wake_all_u32(addr);
#else
    syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
#endif
}

static inline void rw_wake_one(uint32_t *addr) {
#ifdef _WIN32
    bb_win32_wake_one_u32(addr);
#else
    syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
#endif
}

/* Returns 0 on normal wake / spurious / value changed, ETIMEDOUT on deadline expiry. */
static int rw_wait_u32(uint32_t *addr, uint32_t expected, int timed, const GuestTime *deadline) {
#ifdef _WIN32
    if (!timed) {
        bb_win32_wait_u32_until_ns(addr, expected, 0ULL);
        return 0;
    }
    struct timespec now_rt;
    clock_gettime(CLOCK_REALTIME, &now_rt);
    if (deadline->seconds < now_rt.tv_sec ||
        (deadline->seconds == now_rt.tv_sec && deadline->nanoseconds <= now_rt.tv_nsec)) {
        return ETIMEDOUT;
    }
    const int64_t ds = deadline->seconds - (int64_t)now_rt.tv_sec;
    const int64_t dn = deadline->nanoseconds - (int64_t)now_rt.tv_nsec;
    uint64_t rem_ns;
    if (ds > 1000000000LL) {
        rem_ns = 1000000000ULL * 1000000000ULL;
    } else {
        int64_t total = ds * 1000000000LL + dn;
        if (total <= 0) return ETIMEDOUT;
        rem_ns = (uint64_t)total;
    }
    uint64_t target = bb_win32_mono_ns() + rem_ns;
    if (!target) target = 1ULL;
    return bb_win32_wait_u32_until_ns(addr, expected, target) ? 0 : ETIMEDOUT;
#else
    if (!timed) {
        syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expected, NULL, NULL, 0);
        return 0;
    }
    struct timespec ts = {
        .tv_sec = (time_t)deadline->seconds,
        .tv_nsec = (long)deadline->nanoseconds,
    };
    long rc = syscall(SYS_futex, addr, FUTEX_WAIT_BITSET_PRIVATE | FUTEX_CLOCK_REALTIME,
                      expected, &ts, NULL, FUTEX_BITSET_MATCH_ANY);
    if (rc < 0 && errno == ETIMEDOUT) return ETIMEDOUT;
    return 0;
#endif
}

static inline void meta_lock(void) {
    uint32_t c = 0;
    if (__atomic_compare_exchange_n(&rw_meta_lock, &c, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
    }
    if (c != 2u) c = __atomic_exchange_n(&rw_meta_lock, 2u, __ATOMIC_ACQUIRE);
    while (c != 0u) {
        rw_wait_u32(&rw_meta_lock, 2u, 0, NULL);
        c = __atomic_exchange_n(&rw_meta_lock, 2u, __ATOMIC_ACQUIRE);
    }
}

static inline void meta_unlock(void) {
    if (__atomic_exchange_n(&rw_meta_lock, 0u, __ATOMIC_RELEASE) == 2u) {
        rw_wake_one(&rw_meta_lock);
    }
}

static int32_t error(int e) {
    if (!e) return 0;
    unsigned code;
    switch (e) {
    case EPERM: code = 1; break;
    case EDEADLK: code = 11; break;
    case ENOMEM: code = 12; break;
    case EBUSY: code = 16; break;
    case EINVAL: code = 22; break;
    case EAGAIN: code = 35; break;
    case ETIMEDOUT: code = 60; break;
    default: fprintf(stderr, "STOP: unmapped rwlock error %d\n", e); exit(21);
    }
    return (int32_t)(UINT32_C(0x80020000) | code);
}

static inline int is_pool_ptr(const Rwlock *p) {
    const uintptr_t addr = (uintptr_t)p;
    const uintptr_t base = (uintptr_t)rw_pool;
    if (addr < base || addr >= base + sizeof(rw_pool)) return 0;
    return ((addr - base) % sizeof(Rwlock)) == 0;
}

static Rwlock *validate_handle(Rwlock *h) {
    if (!h) return NULL;
    if (is_pool_ptr(h)) {
        return __atomic_load_n(&h->alive, __ATOMIC_ACQUIRE) ? h : NULL;
    }
    if (!__atomic_load_n(&rw_overflow_head, __ATOMIC_ACQUIRE)) return NULL;
    meta_lock();
    Rwlock *found = NULL;
    for (Rwlock *r = rw_overflow_head; r; r = r->next) {
        if (r == h) {
            found = __atomic_load_n(&r->alive, __ATOMIC_ACQUIRE) ? r : NULL;
            break;
        }
    }
    meta_unlock();
    return found;
}

static int create_locked(Rwlock **out) {
    Rwlock *r = NULL;
    if (rw_pool_bump < RW_POOL_SLOTS) {
        r = &rw_pool[rw_pool_bump++];
    } else {
        for (uint32_t i = 0; i < RW_POOL_SLOTS; ++i) {
            if (!__atomic_load_n(&rw_pool[i].alive, __ATOMIC_RELAXED) &&
                __atomic_load_n(&rw_pool[i].state, __ATOMIC_RELAXED) == 0u &&
                __atomic_load_n(&rw_pool[i].read_waiters, __ATOMIC_RELAXED) == 0u) {
                r = &rw_pool[i];
                break;
            }
        }
    }
    if (r) {
        r->state = 0u;
        r->read_waiters = 0u;
        r->writer_tid = 0u;
        r->next = NULL;
        __atomic_store_n(&r->alive, 1u, __ATOMIC_RELEASE);
    } else {
        r = calloc(1, sizeof(*r));
        if (!r) return ENOMEM;
        r->alive = 1u;
        r->next = rw_overflow_head;
        __atomic_store_n(&rw_overflow_head, r, __ATOMIC_RELEASE);
    }
    __atomic_store_n(out, r, __ATOMIC_RELEASE);
    ++created;
    return 0;
}

static Rwlock *resolve_or_init(Rwlock **handle, int *out_err) {
    Rwlock *h = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
    if (h) {
        Rwlock *r = validate_handle(h);
        if (!r) *out_err = EINVAL;
        return r;
    }
    meta_lock();
    h = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
    if (!h) {
        int e = create_locked(handle);
        if (e) {
            meta_unlock();
            *out_err = e;
            return NULL;
        }
        h = *handle;
    }
    meta_unlock();
    Rwlock *r = validate_handle(h);
    if (!r) *out_err = EINVAL;
    return r;
}

static inline TlsReadEntry *tls_find_read(Rwlock *r) {
    for (uint32_t i = 0; i < tls_read_n; ++i) {
        if (tls_reads[i].lock == r) return &tls_reads[i];
    }
    return NULL;
}

static inline int tls_add_read(Rwlock *r) {
    TlsReadEntry *e = tls_find_read(r);
    if (e) {
        if (e->count == UINT32_MAX) return EAGAIN;
        ++e->count;
        return 0;
    }
    if (tls_read_n >= TLS_RW_MAX) return EAGAIN;
    tls_reads[tls_read_n].lock = r;
    tls_reads[tls_read_n].count = 1u;
    ++tls_read_n;
    return 0;
}

static inline void tls_remove_read_entry(TlsReadEntry *e) {
    if (e->count > 1u) {
        --e->count;
        return;
    }
    const uint32_t idx = (uint32_t)(e - tls_reads);
    --tls_read_n;
    if (idx < tls_read_n) {
        tls_reads[idx] = tls_reads[tls_read_n];
    }
}

static ABI int32_t rw_init(Rwlock **out, void *const *attr, const char *name) {
    (void)name;
    if (!out || (attr && !*attr)) return error(EINVAL);
    if (attr) {
        fputs("STOP: non-default PS4 rwlock attributes are not implemented\n", stderr);
        exit(21);
    }
    meta_lock();
    /* POSIX allows uninitialized storage, so never read *out during init. */
    int e = create_locked(out);
    meta_unlock();
    return error(e);
}

enum Operation { READ, WRITE, TRY_READ, TRY_WRITE, TIMED_READ, TIMED_WRITE };

static int32_t acquire(Rwlock **handle, enum Operation op, const GuestTime *time) {
    if (!handle) return error(EINVAL);
    const int writer = (op == WRITE || op == TRY_WRITE || op == TIMED_WRITE);
    const int attempt = (op == TRY_READ || op == TRY_WRITE);
    const int timed = (op == TIMED_READ || op == TIMED_WRITE);

    int err = 0;
    Rwlock *r = resolve_or_init(handle, &err);
    if (!r) return error(err);

    const uint32_t self = rw_tid();
    if (__atomic_load_n(&r->writer_tid, __ATOMIC_RELAXED) == self) {
        return error(attempt ? EBUSY : EDEADLK);
    }
    TlsReadEntry *held_read = tls_find_read(r);
    if (writer && held_read) {
        return error(attempt ? EBUSY : EDEADLK);
    }

    if (!writer) {
        /* Recursive read-lock on a thread that already holds a read lock: never block even if
         * a writer is waiting, preventing POSIX reader-recursion deadlock. */
        if (held_read) {
            if (held_read->count == UINT32_MAX) return error(EAGAIN);
            uint32_t s = __atomic_load_n(&r->state, __ATOMIC_RELAXED);
            if ((s & RW_READERS_MASK) >= RW_READERS_MASK) return error(EAGAIN);
            __atomic_fetch_add(&r->state, 1u, __ATOMIC_RELAXED);
            ++held_read->count;
            if (rw_stats_verbose()) __atomic_fetch_add(&reads, 1, __ATOMIC_RELAXED);
            return 0;
        }
        /* Fast path: no writer active and no writer waiting. */
        uint32_t s = __atomic_load_n(&r->state, __ATOMIC_RELAXED);
        while ((s & (RW_WRITER | RW_WWAIT_MASK)) == 0u) {
            if ((s & RW_READERS_MASK) >= RW_READERS_MASK) return error(EAGAIN);
            if (__atomic_compare_exchange_n(&r->state, &s, s + 1u, 1,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                int te = tls_add_read(r);
                if (te) {
                    uint32_t prev = __atomic_fetch_sub(&r->state, 1u, __ATOMIC_RELEASE);
                    if ((prev & RW_READERS_MASK) == 1u && (prev & RW_WWAIT_MASK) != 0u) {
                        rw_wake_all(&r->state);
                    }
                    return error(te);
                }
                if (rw_stats_verbose()) __atomic_fetch_add(&reads, 1, __ATOMIC_RELAXED);
                return 0;
            }
        }
        if (attempt) return error(EBUSY);
        if (timed && (!time || time->seconds < 0 || time->nanoseconds < 0 ||
                      time->nanoseconds >= 1000000000)) {
            return error(EINVAL);
        }
        /* Contended reader slow path. */
        const int prof = runtime_wait_profile_on();
        const uint64_t wait_start = prof ? runtime_wait_clock() : 0ULL;
        __atomic_fetch_add(&r->read_waiters, 1u, __ATOMIC_SEQ_CST);
        int res = 0;
        for (;;) {
            s = __atomic_load_n(&r->state, __ATOMIC_SEQ_CST);
            if ((s & (RW_WRITER | RW_WWAIT_MASK)) == 0u) {
                if ((s & RW_READERS_MASK) >= RW_READERS_MASK) {
                    res = EAGAIN;
                    break;
                }
                if (__atomic_compare_exchange_n(&r->state, &s, s + 1u, 1,
                                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                    res = tls_add_read(r);
                    if (res) {
                        uint32_t prev = __atomic_fetch_sub(&r->state, 1u, __ATOMIC_RELEASE);
                        if ((prev & RW_READERS_MASK) == 1u && (prev & RW_WWAIT_MASK) != 0u) {
                            rw_wake_all(&r->state);
                        }
                    }
                    break;
                }
                continue;
            }
            if (rw_wait_u32(&r->state, s, timed, time) == ETIMEDOUT) {
                res = ETIMEDOUT;
                break;
            }
        }
        __atomic_fetch_sub(&r->read_waiters, 1u, __ATOMIC_SEQ_CST);
        if (prof) runtime_wait_note(1, runtime_wait_clock() - wait_start);
        if (!res && rw_stats_verbose()) __atomic_fetch_add(&reads, 1, __ATOMIC_RELAXED);
        return error(res);
    }

    /* Writer fast path: completely uncontended (state == 0). */
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&r->state, &expected, RW_WRITER, 0,
                                    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        __atomic_store_n(&r->writer_tid, self, __ATOMIC_RELAXED);
        if (rw_stats_verbose()) __atomic_fetch_add(&writes, 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (attempt) return error(EBUSY);
    if (timed && (!time || time->seconds < 0 || time->nanoseconds < 0 ||
                  time->nanoseconds >= 1000000000)) {
        return error(EINVAL);
    }

    /* Contended writer slow path: register in RW_WWAIT bits so new readers queue behind us. */
    const int prof = runtime_wait_profile_on();
    const uint64_t wait_start = prof ? runtime_wait_clock() : 0ULL;
    uint32_t s = __atomic_fetch_add(&r->state, RW_WWAIT_ONE, __ATOMIC_SEQ_CST) + RW_WWAIT_ONE;
    int res = 0;
    for (;;) {
        if ((s & (RW_WRITER | RW_READERS_MASK)) == 0u) {
            const uint32_t next = (s - RW_WWAIT_ONE) | RW_WRITER;
            if (__atomic_compare_exchange_n(&r->state, &s, next, 1,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                __atomic_store_n(&r->writer_tid, self, __ATOMIC_RELAXED);
                break;
            }
            continue;
        }
        if (rw_wait_u32(&r->state, s, timed, time) == ETIMEDOUT) {
            uint32_t after =
                __atomic_sub_fetch(&r->state, RW_WWAIT_ONE, __ATOMIC_SEQ_CST);
            if ((after & (RW_WRITER | RW_WWAIT_MASK)) == 0u &&
                __atomic_load_n(&r->read_waiters, __ATOMIC_SEQ_CST) != 0u) {
                rw_wake_all(&r->state);
            }
            res = ETIMEDOUT;
            break;
        }
        s = __atomic_load_n(&r->state, __ATOMIC_SEQ_CST);
    }
    if (prof) runtime_wait_note(1, runtime_wait_clock() - wait_start);
    if (!res && rw_stats_verbose()) __atomic_fetch_add(&writes, 1, __ATOMIC_RELAXED);
    return error(res);
}

static ABI int32_t rw_read(Rwlock **r) { return acquire(r, READ, NULL); }
static ABI int32_t rw_write(Rwlock **r) { return acquire(r, WRITE, NULL); }
static ABI int32_t rw_tryread(Rwlock **r) { return acquire(r, TRY_READ, NULL); }
static ABI int32_t rw_trywrite(Rwlock **r) { return acquire(r, TRY_WRITE, NULL); }
static ABI int32_t rw_timedread(Rwlock **r, const GuestTime *t) { return acquire(r, TIMED_READ, t); }
static ABI int32_t rw_timedwrite(Rwlock **r, const GuestTime *t) { return acquire(r, TIMED_WRITE, t); }

static ABI int32_t rw_unlock(Rwlock **handle) {
    if (!handle) return error(EINVAL);
    Rwlock *r = validate_handle(__atomic_load_n(handle, __ATOMIC_ACQUIRE));
    if (!r) return error(EINVAL);

    const uint32_t self = rw_tid();
    if (__atomic_load_n(&r->writer_tid, __ATOMIC_RELAXED) == self) {
        __atomic_store_n(&r->writer_tid, 0u, __ATOMIC_RELAXED);
        const uint32_t prev = __atomic_fetch_and(&r->state, ~RW_WRITER, __ATOMIC_SEQ_CST);
        if ((prev & RW_WWAIT_MASK) != 0u ||
            __atomic_load_n(&r->read_waiters, __ATOMIC_SEQ_CST) != 0u) {
            rw_wake_all(&r->state);
        }
        if (rw_stats_verbose()) __atomic_fetch_add(&unlocks, 1, __ATOMIC_RELAXED);
        return 0;
    }

    TlsReadEntry *e = tls_find_read(r);
    if (!e) return error(EPERM);
    tls_remove_read_entry(e);
    const uint32_t prev = __atomic_fetch_sub(&r->state, 1u, __ATOMIC_RELEASE);
    if ((prev & RW_READERS_MASK) == 1u && (prev & RW_WWAIT_MASK) != 0u) {
        rw_wake_all(&r->state);
    }
    if (rw_stats_verbose()) __atomic_fetch_add(&unlocks, 1, __ATOMIC_RELAXED);
    return 0;
}

static ABI int32_t rw_destroy(Rwlock **handle) {
    if (!handle) return error(EINVAL);
    Rwlock *h = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
    if (!h) return 0;
    meta_lock();
    h = __atomic_load_n(handle, __ATOMIC_ACQUIRE);
    if (!h) {
        meta_unlock();
        return 0;
    }
    Rwlock *r = NULL;
    int in_pool = is_pool_ptr(h);
    if (in_pool) {
        if (__atomic_load_n(&h->alive, __ATOMIC_ACQUIRE)) r = h;
    } else {
        for (Rwlock *it = rw_overflow_head; it; it = it->next) {
            if (it == h && __atomic_load_n(&it->alive, __ATOMIC_ACQUIRE)) {
                r = it;
                break;
            }
        }
    }
    if (!r) {
        meta_unlock();
        return error(EINVAL);
    }
    if (__atomic_load_n(&r->state, __ATOMIC_SEQ_CST) != 0u ||
        __atomic_load_n(&r->read_waiters, __ATOMIC_SEQ_CST) != 0u) {
        meta_unlock();
        return error(EBUSY);
    }
    __atomic_store_n(&r->alive, 0u, __ATOMIC_RELEASE);
    if (!in_pool) {
        Rwlock **link = &rw_overflow_head;
        while (*link && *link != r) link = &(*link)->next;
        if (*link == r) *link = r->next;
        free(r);
    }
    __atomic_store_n(handle, (Rwlock *)(uintptr_t)1, __ATOMIC_RELEASE);
    meta_unlock();
    return 0;
}

uintptr_t runtime_rwlock_resolve(const char *name) {
    if (runtime_nid_is(name, "6ULAa0fq4jA")) return (uintptr_t)rw_init;
    if (runtime_nid_is(name, "BB+kb08Tl9A")) return (uintptr_t)rw_destroy;
    if (runtime_nid_is(name, "Ox9i0c7L5w0")) return (uintptr_t)rw_read;
    if (runtime_nid_is(name, "mqdNorrB+gI")) return (uintptr_t)rw_write;
    if (runtime_nid_is(name, "XD3mDeybCnk")) return (uintptr_t)rw_tryread;
    if (runtime_nid_is(name, "bIHoZCTomsI")) return (uintptr_t)rw_trywrite;
    if (runtime_nid_is(name, "+L98PIbGttk")) return (uintptr_t)rw_unlock;
    if (runtime_nid_is(name, "iPtZRWICjrM")) return (uintptr_t)rw_timedread;
    if (runtime_nid_is(name, "adh--6nIqTk")) return (uintptr_t)rw_timedwrite;
    return 0;
}

void runtime_rwlock_report(void) {
    meta_lock();
    printf("Runtime: rwlocks created=%zu, reads=%zu, writes=%zu, unlocks=%zu\n",
           created, reads, writes, unlocks);
    meta_unlock();
}

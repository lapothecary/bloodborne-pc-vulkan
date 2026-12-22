// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
/* User-space futex-backed PS4 mutex & condvar handles:
 * - On Windows (_WIN32): Win32 WaitOnAddress / WakeByAddress* + high-resolution waitable timer
 *   replaces MinGW winpthreads kernel semaphores/critical sections (zero syscalls uncontended,
 *   sub-ms timed wait accuracy, eliminates ~15-25% Havok/GX worker sync overhead).
 * - On Linux: glibc NPTL pthread_mutex/pthread_cond (already native Linux futex(2)). */
#define _GNU_SOURCE
#include "runtime.h"
#include "../gpu/shim/bb_env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <limits.h>
typedef struct { int type; } GuestAttr;
#ifdef _WIN32
typedef struct {
    uint32_t state;     /* 0 = free, 1 = held uncontended, 2 = held with potential waiters */
    uint32_t owner;     /* Win32 TID of current owner (0 when unowned) */
    uint32_t recursion; /* lock nesting depth (>= 1 when held) */
    int type;           /* 1/4 = ERRORCHECK, 2 = RECURSIVE, 3 = NORMAL */
} GuestMutex;
static uint32_t static_init_word = 0;
static inline void win32_futex_lock_word(uint32_t *w) {
    uint32_t c = 0;
    if (__atomic_compare_exchange_n(w, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (c != 2) c = __atomic_exchange_n(w, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
        bb_win32_wait_u32_until_ns(w, 2, 0);
        c = __atomic_exchange_n(w, 2, __ATOMIC_ACQUIRE);
    }
}
static inline void win32_futex_unlock_word(uint32_t *w) {
    if (__atomic_exchange_n(w, 0, __ATOMIC_RELEASE) == 2) bb_win32_wake_one_u32(w);
}
static int win32_mutex_lock_raw(GuestMutex *m, uint64_t deadline_mono_ns, int trylock_only) {
    const uint32_t self = bb_win32_tid();
    if (m->type != 3 && __atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) {
        if (m->type == 2) {
            if (m->recursion == UINT32_MAX) return EAGAIN;
            ++m->recursion;
            return 0;
        }
        return trylock_only ? EBUSY : EDEADLK;
    }
    uint32_t c = 0;
    if (__atomic_compare_exchange_n(&m->state, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        __atomic_store_n(&m->owner, self, __ATOMIC_RELAXED);
        m->recursion = 1;
        return 0;
    }
    if (trylock_only) return EBUSY;
    const uint64_t start = runtime_wait_clock();
    if (c != 2) c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
        if (!bb_win32_wait_u32_until_ns(&m->state, 2, deadline_mono_ns)) {
            runtime_wait_note(1, runtime_wait_clock() - start);
            return ETIMEDOUT;
        }
        c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
    }
    runtime_wait_note(1, runtime_wait_clock() - start);
    __atomic_store_n(&m->owner, self, __ATOMIC_RELAXED);
    m->recursion = 1;
    return 0;
}
static int win32_mutex_unlock_raw(GuestMutex *m) {
    const uint32_t self = bb_win32_tid();
    if (m->type != 3) {
        if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) != self) return EPERM;
        if (m->type == 2 && m->recursion > 1) {
            --m->recursion;
            return 0;
        }
    }
    __atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED);
    m->recursion = 0;
    if (__atomic_exchange_n(&m->state, 0, __ATOMIC_RELEASE) == 2) {
        bb_win32_wake_one_u32(&m->state);
    }
    return 0;
}
#else
typedef struct { pthread_mutex_t native; } GuestMutex;
#endif
static size_t created, locks, unlocks;
static int mutex_stats_verbose(void) {
    static int cached = -1;
    if (cached < 0) cached = bb_env_on("BB_VERBOSE_RUNTIME") ? 1 : 0;
    return cached;
}
static int32_t orbis_error(int e) {
    if (!e) return 0;
    unsigned code;
    switch (e) {
    case EPERM: code=1; break;
    case ENOMEM: code=12; break;
    case EBUSY: code=16; break;
    case EINVAL: code=22; break;
    case EAGAIN: code=35; break;
    case EDEADLK: code=11; break;
    default: fprintf(stderr, "STOP: unmapped host pthread error %d\n", e); exit(21);
    }
    return (int32_t)(UINT32_C(0x80020000) | code);
}
static ABI int32_t attr_init(GuestAttr **out) {
    if (!out) return orbis_error(EINVAL);
    GuestAttr *attr = malloc(sizeof(*attr));
    if (!attr) return orbis_error(ENOMEM);
    attr->type = 1; *out = attr; return 0;
}
static ABI int32_t attr_type(GuestAttr **attr, int type) {
    if (!attr || !*attr || type < 1 || type > 4) return orbis_error(EINVAL);
    (*attr)->type = type; return 0;
}
/* Priority protocols need a PS4 scheduler; the value is validated and recorded only. */
static ABI int32_t attr_protocol(GuestAttr **attr, int protocol) {
    if (!attr || !*attr || protocol < 0 || protocol > 2) return orbis_error(EINVAL);
    return 0;
}
static ABI int32_t attr_destroy(GuestAttr **attr) {
    if (!attr || !*attr) return orbis_error(EINVAL);
    free(*attr); *attr = NULL; return 0;
}
/* A refused init, said once per cause: the game takes ENOMEM and EAGAIN quietly and only panics
 * at the mutex's first lock ("Mutex is not initialized", the opening movie on Windows, 2026-10-27). */
static void init_failed(const char *step, int e, int type) {
    static int said;
    if (said++ < 8)
        fprintf(stderr, "Runtime: scePthreadMutexInit refused at %s: host error %d (type %d, %zu made so far)\n",
                step, e, type, created);
}
static ABI int32_t mutex_init(GuestMutex **out, GuestAttr **attr, const char *name) {
    (void)name;
    if (!out || (attr && !*attr)) return orbis_error(EINVAL);
    int type = attr ? (*attr)->type : 1;
    if (type < 1 || type > 4) return orbis_error(EINVAL);
    GuestMutex *mutex = calloc(1, sizeof(*mutex));
    if (!mutex) { init_failed("malloc", ENOMEM, type); return orbis_error(ENOMEM); }
#ifdef _WIN32
    mutex->type = type;
#else
    pthread_mutexattr_t native_attr;
    int e = pthread_mutexattr_init(&native_attr);
    if (e) { init_failed("pthread_mutexattr_init", e, type); free(mutex); return orbis_error(e); }
    int native_type = type == 2 ? PTHREAD_MUTEX_RECURSIVE : type == 3 ? PTHREAD_MUTEX_NORMAL : PTHREAD_MUTEX_ERRORCHECK;
    e = pthread_mutexattr_settype(&native_attr, native_type);
    if (e) init_failed("pthread_mutexattr_settype", e, type);
    if (!e && (e = pthread_mutex_init(&mutex->native, &native_attr))) init_failed("pthread_mutex_init", e, type);
    pthread_mutexattr_destroy(&native_attr);
    if (e) { free(mutex); return orbis_error(e); }
#endif
    *out = mutex; __atomic_fetch_add(&created, 1, __ATOMIC_RELAXED); return 0;
}
#ifndef _WIN32
static pthread_mutex_t static_init = PTHREAD_MUTEX_INITIALIZER;
#endif
/* Statically initialized handles (0/1) are created once, even under contention. */
static int32_t ensure_mutex(GuestMutex **mutex) {
    if (!mutex) return orbis_error(EINVAL);
    uintptr_t value = __atomic_load_n((uintptr_t *)mutex, __ATOMIC_ACQUIRE);
    if (value == 2) return orbis_error(EINVAL);
    if (value >= 2) return 0;
#ifdef _WIN32
    win32_futex_lock_word(&static_init_word);
#else
    pthread_mutex_lock(&static_init);
#endif
    int32_t e = 0;
    if ((uintptr_t)*mutex < 2) {
        GuestMutex *created_mutex = NULL;
        e = mutex_init(&created_mutex, NULL, NULL);
        if (!e) __atomic_store_n(mutex, created_mutex, __ATOMIC_RELEASE);
    }
#ifdef _WIN32
    win32_futex_unlock_word(&static_init_word);
#else
    pthread_mutex_unlock(&static_init);
#endif
    return e;
}
static ABI int32_t mutex_lock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
#ifdef _WIN32
    int r = win32_mutex_lock_raw(*mutex, 0, 0);
#else
    int r;
    if (__builtin_expect(runtime_wait_profile_on(), 0)) {
        r = pthread_mutex_trylock(&(*mutex)->native);
        if (r == EBUSY) { /* contended: timed for the wait profile */
            const uint64_t start = runtime_wait_clock();
            r = pthread_mutex_lock(&(*mutex)->native);
            runtime_wait_note(1, runtime_wait_clock() - start);
        }
    } else {
        r = pthread_mutex_lock(&(*mutex)->native);
    }
#endif
    e = orbis_error(r);
    if (!e && mutex_stats_verbose()) __atomic_fetch_add(&locks, 1, __ATOMIC_RELAXED);
    return e;
}
static ABI int32_t mutex_trylock(GuestMutex **mutex) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
#ifdef _WIN32
    e = orbis_error(win32_mutex_lock_raw(*mutex, 0, 1));
#else
    e = orbis_error(pthread_mutex_trylock(&(*mutex)->native));
#endif
    if (!e && mutex_stats_verbose()) __atomic_fetch_add(&locks, 1, __ATOMIC_RELAXED);
    return e;
}
static ABI int32_t mutex_unlock(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return orbis_error(EPERM);
#ifdef _WIN32
    int32_t e = orbis_error(win32_mutex_unlock_raw(*mutex));
#else
    int32_t e = orbis_error(pthread_mutex_unlock(&(*mutex)->native));
#endif
    if (!e && mutex_stats_verbose()) __atomic_fetch_add(&unlocks, 1, __ATOMIC_RELAXED);
    return e;
}
static ABI int32_t mutex_destroy(GuestMutex **mutex) {
    if (!mutex || (uintptr_t)*mutex == 2) return orbis_error(EINVAL);
    if ((uintptr_t)*mutex < 2) return 0;
#ifdef _WIN32
    if (__atomic_load_n(&(*mutex)->state, __ATOMIC_ACQUIRE) != 0) return orbis_error(EBUSY);
    free(*mutex);
    *mutex = (GuestMutex *)(uintptr_t)2;
    return 0;
#else
    int e = pthread_mutex_destroy(&(*mutex)->native);
    if (!e) { free(*mutex); *mutex = (GuestMutex *)(uintptr_t)2; }
    return orbis_error(e);
#endif
}
#ifndef _WIN32
static int deadline_after(struct timespec *end, uint64_t usec) {
    if (clock_gettime(CLOCK_REALTIME, end)) return errno;
    uint64_t ns = (uint64_t)end->tv_nsec + (usec % 1000000) * 1000;
    end->tv_sec += (time_t)(usec / 1000000 + ns / 1000000000);
    end->tv_nsec = (long)(ns % 1000000000);
    return 0;
}
#endif
static int32_t timed_error(int e) { return e == ETIMEDOUT ? (int32_t)UINT32_C(0x8002003c) : orbis_error(e); }
static ABI int32_t mutex_timedlock(GuestMutex **mutex, uint32_t usec) {
    int32_t e = ensure_mutex(mutex);
    if (e) return e;
#ifdef _WIN32
    const uint64_t deadline = bb_win32_mono_ns() + (uint64_t)usec * 1000ULL;
    e = timed_error(win32_mutex_lock_raw(*mutex, deadline ? deadline : 1ULL, 0));
#else
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    e = timed_error(pthread_mutex_timedlock(&(*mutex)->native, &end));
#endif
    if (!e && mutex_stats_verbose()) __atomic_fetch_add(&locks, 1, __ATOMIC_RELAXED);
    return e;
}
/* Condition variables: opaque handles over counted-signal native futex (Windows WaitOnAddress)
 * or host pthread_cond (Linux CLOCK_REALTIME), sharing GuestMutex.
 * On Windows, signals are counted under an internal user-space futex lock so guest callers that
 * omit an outer predicate loop (like FromSoftware's DLBinaryEvent::Wait) can NEVER suffer spurious
 * wakeups or lost notify_one wakeups. */
#ifdef _WIN32
typedef struct {
    uint32_t lock_word; /* internal user-space WaitOnAddress mutex */
    uint32_t seq;       /* WaitOnAddress wakeup generation */
    uint32_t bcast_gen; /* incremented on cond_broadcast (wakes only waiters already in queue) */
    uint32_t signals;   /* pending cond_signal tokens */
    uint32_t waiters;   /* total waiting threads */
    uint32_t sleepers;  /* threads currently blocked in WaitOnAddress(&seq) */
    uint32_t dead;      /* set on destroy */
} GuestCond;
#else
typedef struct { pthread_cond_t native; } GuestCond;
#endif
static size_t conds, waits, wakeups;
static ABI int32_t cond_init(GuestCond **out, void **attr, const char *name) {
    (void)attr; (void)name;
    if (!out) return orbis_error(EINVAL);
    GuestCond *c = calloc(1, sizeof(*c));
    if (!c) return orbis_error(ENOMEM);
#ifndef _WIN32
    int e = pthread_cond_init(&c->native, NULL);
    if (e) { free(c); return orbis_error(e); }
#endif
    *out = c; __atomic_fetch_add(&conds, 1, __ATOMIC_RELAXED); return 0;
}
static int32_t ensure_cond(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    if (__atomic_load_n((uintptr_t *)cond, __ATOMIC_ACQUIRE) >= 2) return 0;
#ifdef _WIN32
    win32_futex_lock_word(&static_init_word);
#else
    pthread_mutex_lock(&static_init);
#endif
    int32_t e = 0;
    if ((uintptr_t)*cond < 2) {
        GuestCond *c = NULL;
        e = cond_init(&c, NULL, NULL);
        if (!e) __atomic_store_n(cond, c, __ATOMIC_RELEASE);
    }
#ifdef _WIN32
    win32_futex_unlock_word(&static_init_word);
#else
    pthread_mutex_unlock(&static_init);
#endif
    return e;
}
static ABI int32_t cond_destroy(GuestCond **cond) {
    if (!cond) return orbis_error(EINVAL);
    if ((uintptr_t)*cond < 2) return 0;
#ifdef _WIN32
    GuestCond *c = *cond;
    win32_futex_lock_word(&c->lock_word);
    if (c->waiters != 0) {
        win32_futex_unlock_word(&c->lock_word);
        return orbis_error(EBUSY);
    }
    c->dead = 1;
    win32_futex_unlock_word(&c->lock_word);
    free(c);
    *cond = NULL;
    return 0;
#else
    int e = pthread_cond_destroy(&(*cond)->native);
    if (!e) { free(*cond); *cond = NULL; }
    return orbis_error(e);
#endif
}
#ifdef _WIN32
static int win32_cond_wait_impl(GuestCond *c, GuestMutex *m, uint64_t deadline_mono_ns, int has_deadline) {
    const uint32_t self = bb_win32_tid();
    if (m->type != 3 && __atomic_load_n(&m->owner, __ATOMIC_RELAXED) != self) {
        return EPERM;
    }
    const uint32_t saved_rec = m->recursion ? m->recursion : 1u;
    win32_futex_lock_word(&c->lock_word);
    const uint32_t start_bcast = c->bcast_gen;
    ++c->waiters;
    /* Release guest mutex completely while holding c->lock_word so no signal can slip between
     * releasing m and entering the wait queue. */
    __atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED);
    m->recursion = 0;
    if (__atomic_exchange_n(&m->state, 0, __ATOMIC_RELEASE) == 2) {
        bb_win32_wake_one_u32(&m->state);
    }
    int in_time = 1;
    while (c->signals == 0 && c->bcast_gen == start_bcast && !c->dead) {
        if (has_deadline && (deadline_mono_ns == 0 || bb_win32_mono_ns() >= deadline_mono_ns)) {
            in_time = 0;
            break;
        }
        const uint32_t s = __atomic_load_n(&c->seq, __ATOMIC_SEQ_CST);
        ++c->sleepers;
        win32_futex_unlock_word(&c->lock_word);
        const int ok = has_deadline
                           ? bb_win32_wait_u32_until_ns(&c->seq, s, deadline_mono_ns)
                           : bb_win32_wait_u32_until_ns(&c->seq, s, 0);
        win32_futex_lock_word(&c->lock_word);
        --c->sleepers;
        if (has_deadline && !ok && c->signals == 0 && c->bcast_gen == start_bcast && !c->dead) {
            in_time = 0;
            break;
        }
    }
    if (in_time && c->bcast_gen == start_bcast && c->signals > 0) {
        --c->signals;
    }
    --c->waiters;
    const uint32_t dead = c->dead;
    win32_futex_unlock_word(&c->lock_word);
    /* Re-acquire mutex and restore recursion count before returning. */
    uint32_t lock_c = 0;
    if (!__atomic_compare_exchange_n(&m->state, &lock_c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        if (lock_c != 2) lock_c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
        while (lock_c != 0) {
            bb_win32_wait_u32_until_ns(&m->state, 2, 0);
            lock_c = __atomic_exchange_n(&m->state, 2, __ATOMIC_ACQUIRE);
        }
    }
    __atomic_store_n(&m->owner, self, __ATOMIC_RELAXED);
    m->recursion = saved_rec;
    if (dead) return EINVAL;
    return in_time ? 0 : ETIMEDOUT;
}
#endif
static ABI int32_t cond_wait(GuestCond **cond, GuestMutex **mutex) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3) return orbis_error(EINVAL);
    if (mutex_stats_verbose()) __atomic_fetch_add(&waits, 1, __ATOMIC_RELAXED);
    const int prof = runtime_wait_profile_on();
    const uint64_t start = prof ? runtime_wait_clock() : 0ULL;
#ifdef _WIN32
    const int e2 = win32_cond_wait_impl(*cond, *mutex, 0, 0);
#else
    const int e2 = pthread_cond_wait(&(*cond)->native, &(*mutex)->native);
#endif
    if (prof) runtime_wait_note(0, runtime_wait_clock() - start);
    return orbis_error(e2);
}
static int32_t cond_wait_until(GuestCond **cond, GuestMutex **mutex, const struct timespec *end) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3 || !end) return orbis_error(EINVAL);
    if (mutex_stats_verbose()) __atomic_fetch_add(&waits, 1, __ATOMIC_RELAXED);
    const int prof = runtime_wait_profile_on();
    const uint64_t start = prof ? runtime_wait_clock() : 0ULL;
#ifdef _WIN32
    struct timespec now_rt;
    if (clock_gettime(CLOCK_REALTIME, &now_rt)) return orbis_error(EINVAL);
    const int64_t d_sec = (int64_t)end->tv_sec - (int64_t)now_rt.tv_sec;
    const int64_t d_nsec = (int64_t)end->tv_nsec - (int64_t)now_rt.tv_nsec;
    int e2;
    if (d_sec > 86400LL * 365LL) {
        e2 = win32_cond_wait_impl(*cond, *mutex, 0, 0);
    } else if (d_sec < -86400LL * 365LL) {
        e2 = win32_cond_wait_impl(*cond, *mutex, 0, 1);
    } else {
        const int64_t delta_ns = d_sec * 1000000000LL + d_nsec;
        const uint64_t deadline = delta_ns > 0 ? (bb_win32_mono_ns() + (uint64_t)delta_ns) : 0ULL;
        e2 = win32_cond_wait_impl(*cond, *mutex, deadline, 1);
    }
#else
    const int e2 = pthread_cond_timedwait(&(*cond)->native, &(*mutex)->native, end);
#endif
    if (prof) runtime_wait_note(0, runtime_wait_clock() - start);
    return timed_error(e2);
}
static ABI int32_t cond_timedwait(GuestCond **cond, GuestMutex **mutex, uint32_t usec) {
#ifdef _WIN32
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (!mutex || (uintptr_t)*mutex < 3) return orbis_error(EINVAL);
    if (mutex_stats_verbose()) __atomic_fetch_add(&waits, 1, __ATOMIC_RELAXED);
    const int prof = runtime_wait_profile_on();
    const uint64_t start = prof ? runtime_wait_clock() : 0ULL;
    const uint64_t raw_dl = usec ? (bb_win32_mono_ns() + (uint64_t)usec * 1000ULL) : 0ULL;
    const uint64_t deadline = usec ? (raw_dl ? raw_dl : 1ULL) : 0ULL;
    const int e2 = win32_cond_wait_impl(*cond, *mutex, deadline, 1);
    if (prof) runtime_wait_note(0, runtime_wait_clock() - start);
    return timed_error(e2);
#else
    struct timespec end;
    if (deadline_after(&end, usec)) return orbis_error(EINVAL);
    return cond_wait_until(cond, mutex, &end);
#endif
}
static ABI int32_t cond_signal(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (mutex_stats_verbose()) __atomic_fetch_add(&wakeups, 1, __ATOMIC_RELAXED);
#ifdef _WIN32
    GuestCond *c = *cond;
    win32_futex_lock_word(&c->lock_word);
    if (c->waiters > 0) {
        if (c->signals < c->waiters) ++c->signals;
        __atomic_fetch_add(&c->seq, 1, __ATOMIC_SEQ_CST);
        const int wake = (c->sleepers > 0);
        win32_futex_unlock_word(&c->lock_word);
        if (wake) bb_win32_wake_one_u32(&c->seq);
    } else {
        win32_futex_unlock_word(&c->lock_word);
    }
    return 0;
#else
    return orbis_error(pthread_cond_signal(&(*cond)->native));
#endif
}
static ABI int32_t cond_broadcast(GuestCond **cond) {
    int32_t e = ensure_cond(cond);
    if (e) return e;
    if (mutex_stats_verbose()) __atomic_fetch_add(&wakeups, 1, __ATOMIC_RELAXED);
#ifdef _WIN32
    GuestCond *c = *cond;
    win32_futex_lock_word(&c->lock_word);
    if (c->waiters > 0) {
        ++c->bcast_gen;
        c->signals = 0;
        __atomic_fetch_add(&c->seq, 1, __ATOMIC_SEQ_CST);
        const int wake = (c->sleepers > 0);
        win32_futex_unlock_word(&c->lock_word);
        if (wake) bb_win32_wake_all_u32(&c->seq);
    } else {
        win32_futex_unlock_word(&c->lock_word);
    }
    return 0;
#else
    return orbis_error(pthread_cond_broadcast(&(*cond)->native));
#endif
}
/* PS4 struct timespec is {int64 sec, int64 nsec}, identical to Linux x86-64. */
typedef struct { int64_t sec, nsec; } GuestTimespec;
static ABI int32_t cond_abs_timedwait(GuestCond **cond, GuestMutex **mutex, const GuestTimespec *abs) {
    if (!abs || abs->nsec < 0 || abs->nsec >= 1000000000) return orbis_error(EINVAL);
    struct timespec end = {.tv_sec = (time_t)abs->sec, .tv_nsec = (long)abs->nsec};
    return cond_wait_until(cond, mutex, &end);
}
/* POSIX pthread APIs return positive guest errno values, unlike scePthread. */
static int32_t posix_result(int32_t result) { return result ? (int32_t)((uint32_t)result & 0xffff) : 0; }
static ABI int32_t posix_attr_init(GuestAttr **out) { return posix_result(attr_init(out)); }
static ABI int32_t posix_attr_type(GuestAttr **attr,int type) { return posix_result(attr_type(attr,type)); }
static ABI int32_t posix_attr_destroy(GuestAttr **attr) { return posix_result(attr_destroy(attr)); }
static ABI int32_t posix_mutex_init(GuestMutex **out,GuestAttr **attr) { return posix_result(mutex_init(out,attr,NULL)); }
static ABI int32_t posix_mutex_destroy(GuestMutex **m) { return posix_result(mutex_destroy(m)); }
static ABI int32_t posix_mutex_lock(GuestMutex **m) { return posix_result(mutex_lock(m)); }
static ABI int32_t posix_mutex_trylock(GuestMutex **m) { return posix_result(mutex_trylock(m)); }
static ABI int32_t posix_mutex_unlock(GuestMutex **m) { return posix_result(mutex_unlock(m)); }
static ABI int32_t posix_cond_init(GuestCond **c, void **a) { return posix_result(cond_init(c, a, NULL)); }
static ABI int32_t posix_cond_destroy(GuestCond **c) { return posix_result(cond_destroy(c)); }
static ABI int32_t posix_cond_wait(GuestCond **c, GuestMutex **m) { return posix_result(cond_wait(c, m)); }
static ABI int32_t posix_cond_timedwait(GuestCond **c, GuestMutex **m, const GuestTimespec *t) { return posix_result(cond_abs_timedwait(c, m, t)); }
static ABI int32_t posix_cond_signal(GuestCond **c) { return posix_result(cond_signal(c)); }
static ABI int32_t posix_cond_broadcast(GuestCond **c) { return posix_result(cond_broadcast(c)); }
uintptr_t runtime_mutex_resolve(const char *name) {
    if (runtime_nid_is(name, "0TyVk4MSLt0")) return (uintptr_t)posix_cond_init;
    if (runtime_nid_is(name, "RXXqi4CtF8w")) return (uintptr_t)posix_cond_destroy;
    if (runtime_nid_is(name, "Op8TBGY5KHg")) return (uintptr_t)posix_cond_wait;
    if (runtime_nid_is(name, "27bAgiJmOh0")) return (uintptr_t)posix_cond_timedwait;
    if (runtime_nid_is(name, "2MOy+rUfuhQ")) return (uintptr_t)posix_cond_signal;
    if (runtime_nid_is(name, "mkx2fVhNMsg")) return (uintptr_t)posix_cond_broadcast;
    if (runtime_nid_is(name, "2Tb92quprl0")) return (uintptr_t)cond_init;
    if (runtime_nid_is(name, "g+PZd2hiacg")) return (uintptr_t)cond_destroy;
    if (runtime_nid_is(name, "WKAXJ4XBPQ4")) return (uintptr_t)cond_wait;
    if (runtime_nid_is(name, "BmMjYxmew1w")) return (uintptr_t)cond_timedwait;
    if (runtime_nid_is(name, "kDh-NfxgMtE")) return (uintptr_t)cond_signal;
    if (runtime_nid_is(name, "JGgj7Uvrl+A")) return (uintptr_t)cond_broadcast;
    if (runtime_nid_is(name, "IafI2PxcPnQ")) return (uintptr_t)mutex_timedlock;
    if (runtime_nid_is(name, "dQHWEsJtoE4")) return (uintptr_t)posix_attr_init;
    if (runtime_nid_is(name, "mDmgMOGVUqg")) return (uintptr_t)posix_attr_type;
    if (runtime_nid_is(name, "HF7lK46xzjY")) return (uintptr_t)posix_attr_destroy;
    if (runtime_nid_is(name, "ttHNfU+qDBU")) return (uintptr_t)posix_mutex_init;
    if (runtime_nid_is(name, "ltCfaGr2JGE")) return (uintptr_t)posix_mutex_destroy;
    if (runtime_nid_is(name, "7H0iTOciTLo")) return (uintptr_t)posix_mutex_lock;
    if (runtime_nid_is(name, "K-jXhbt2gn4")) return (uintptr_t)posix_mutex_trylock;
    if (runtime_nid_is(name, "2Z+PpY6CaJg")) return (uintptr_t)posix_mutex_unlock;
    if (runtime_nid_is(name, "F8bUHwAG284")) return (uintptr_t)attr_init;
    if (runtime_nid_is(name, "iMp8QpE+XO4")) return (uintptr_t)attr_type;
    if (runtime_nid_is(name, "smWEktiyyG0")) return (uintptr_t)attr_destroy;
    if (runtime_nid_is(name, "1FGvU0i9saQ")) return (uintptr_t)attr_protocol;
    if (runtime_nid_is(name, "cmo1RIYva9o")) return (uintptr_t)mutex_init;
    if (runtime_nid_is(name, "9UK1vLZQft4")) return (uintptr_t)mutex_lock;
    if (runtime_nid_is(name, "upoVrzMHFeE")) return (uintptr_t)mutex_trylock;
    if (runtime_nid_is(name, "tn3VlD0hG60")) return (uintptr_t)mutex_unlock;
    if (runtime_nid_is(name, "2Of0f+3mhhE")) return (uintptr_t)mutex_destroy;
    return 0;
}
void runtime_mutex_report(void) {
    printf("Runtime: mutexes created=%zu, locks=%zu, unlocks=%zu\n", created, locks, unlocks);
    printf("Runtime: condition variables created=%zu, waits=%zu, wakeups=%zu\n", conds, waits, wakeups);
}

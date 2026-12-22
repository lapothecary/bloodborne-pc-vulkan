// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
/* Kernel semaphores: 32-bit IDs, counted tokens and FIFO waiters.
 * Per-semaphore lock + pre-initialized condvar + adaptive brief user-space spin eliminate global
 * mutex contention and kernel futex wakeup overhead across Havok/FD4/GX worker barriers.
 * Priority-ordered semaphores are approximated by FIFO order. */
#define _GNU_SOURCE
#include "runtime.h"
#include "../gpu/shim/bb_env.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>

#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
#define SEMA_SLOTS 4096u

/* Disable contended semaphore user-space busy-spin on <= 8-thread CPUs (6c/6t i5-8400, 4c/8t
 * Steam Deck / laptops) where spinning waiters steal cores from the thread holding the token.
 * Override via BB_SEMA_SPIN=0|1. */
static int sema_spin_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *env = bb_env("BB_SEMA_SPIN");
        if (env && env[0]) {
            cached = (env[0] != '0') ? 1 : 0;
        } else {
            long cpus = sysconf(_SC_NPROCESSORS_ONLN);
            cached = (cpus > 8) ? 1 : 0;
        }
    }
    return cached;
}

static inline void cpu_pause(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}

typedef struct Waiter {
    int32_t need, result;
    int done;
    int sleeping;
    struct Waiter *next;
} Waiter;

typedef struct Sema {
#ifdef _WIN32
    uint32_t lock_word; /* user-space Win32 WaitOnAddress futex lock */
    uint32_t wake_seq;  /* sequence counter for WaitOnAddress sleepers */
#else
    pthread_mutex_t mtx;
    pthread_cond_t cond;
#endif
    uint32_t id, attr;
    int32_t count, initial, maximum;
    unsigned sleepers;
    int deleted;
    unsigned fast_streak;
    Waiter *first;
    size_t acquired, signaled, timed_out;
    struct Sema *next;
} Sema;

#ifdef _WIN32
static uint32_t reg_lock_word = 0;
static inline void sema_lock_word(uint32_t *w) {
    uint32_t c = 0;
    if (__atomic_compare_exchange_n(w, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (c != 2) c = __atomic_exchange_n(w, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
        bb_win32_wait_u32_until_ns(w, 2, 0);
        c = __atomic_exchange_n(w, 2, __ATOMIC_ACQUIRE);
    }
}
static inline void sema_unlock_word(uint32_t *w) {
    if (__atomic_exchange_n(w, 0, __ATOMIC_RELEASE) == 2) bb_win32_wake_one_u32(w);
}
#define SEMA_LOCK(s) sema_lock_word(&(s)->lock_word)
#define SEMA_UNLOCK(s) sema_unlock_word(&(s)->lock_word)
#define REG_LOCK() sema_lock_word(&reg_lock_word)
#define REG_UNLOCK() sema_unlock_word(&reg_lock_word)
#else
static pthread_mutex_t reg_lock = PTHREAD_MUTEX_INITIALIZER;
#define SEMA_LOCK(s) pthread_mutex_lock(&(s)->mtx)
#define SEMA_UNLOCK(s) pthread_mutex_unlock(&(s)->mtx)
#define REG_LOCK() pthread_mutex_lock(&reg_lock)
#define REG_UNLOCK() pthread_mutex_unlock(&reg_lock)
#endif
static Sema *sema_slots[SEMA_SLOTS];
static Sema *overflow_list;
static uint32_t next_id = 1;
static size_t created, deleted;

#ifndef _WIN32
static void host_check(int e) {
    if (e) { fprintf(stderr, "STOP: semaphore host error %d\n", e); exit(21); }
}
#endif

static uint64_t now_ns(void) {
#ifdef _WIN32
    return bb_win32_mono_ns();
#else
    struct timespec t;
    if (clock_gettime(RUNTIME_COND_CLOCK, &t)) { perror("clock_gettime"); exit(1); }
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
#endif
}

static Sema *lookup_sema(uint32_t id) {
    if (id > 0 && id < SEMA_SLOTS) {
        return __atomic_load_n(&sema_slots[id], __ATOMIC_ACQUIRE);
    }
    if (id == 0) return NULL;
    REG_LOCK();
    Sema *found = NULL;
    for (Sema *s = overflow_list; s; s = s->next) {
        if (s->id == id) { found = s; break; }
    }
    REG_UNLOCK();
    return found;
}

static ABI int32_t sem_create(uint32_t *out, const char *name, uint32_t attr,
                              int32_t initial, int32_t maximum, const void *options) {
    if (!out || !name || attr > 2 || initial < 0 || maximum <= 0 || initial > maximum)
        return ERR(22);
    if (options) { fputs("STOP: semaphore options are not implemented\n", stderr); exit(21); }
    Sema *s = NULL;
#if defined(_WIN32)
    s = calloc(1, sizeof(*s));
#else
    if (posix_memalign((void **)&s, 64, sizeof(*s)) == 0) memset(s, 0, sizeof(*s));
    else s = NULL;
#endif
    if (!s) return ERR(12);
#ifndef _WIN32
    host_check(pthread_mutex_init(&s->mtx, NULL));
    pthread_condattr_t cattr;
    host_check(pthread_condattr_init(&cattr));
    host_check(pthread_condattr_setclock(&cattr, RUNTIME_COND_CLOCK));
    host_check(pthread_cond_init(&s->cond, &cattr));
    host_check(pthread_condattr_destroy(&cattr));
#endif

    REG_LOCK();
    if (next_id == UINT32_MAX) {
        REG_UNLOCK();
#ifndef _WIN32
        pthread_cond_destroy(&s->cond);
        pthread_mutex_destroy(&s->mtx);
#endif
        free(s);
        return ERR(28);
    }
    uint32_t id = next_id++;
    s->id = id;
    s->attr = attr;
    s->count = s->initial = initial;
    s->maximum = maximum;
    if (id < SEMA_SLOTS) {
        __atomic_store_n(&sema_slots[id], s, __ATOMIC_RELEASE);
    } else {
        s->next = overflow_list;
        overflow_list = s;
    }
    *out = id;
    ++created;
    if (bb_env_on("BB_VERBOSE_RUNTIME")) {
        printf("Runtime: semaphore id=%u, attr=%u, initial=%d, max=%d\n",
               s->id, attr, initial, maximum);
    }
    REG_UNLOCK();
    return 0;
}

static int32_t wait_count(uint32_t id, int32_t need, uint32_t *timeout, int block) {
    Sema *s = lookup_sema(id);
    if (!s) return ERR(3);
    static int trace_sema = -1;
    if (trace_sema < 0) trace_sema = bb_env("BB_TRACE_SEMA") != NULL ? 1 : 0;

    SEMA_LOCK(s);
    if (s->deleted) { SEMA_UNLOCK(s); return ERR(3); }
    if (need <= 0 || need > s->maximum) { SEMA_UNLOCK(s); return ERR(22); }
    if (s->count >= need) {
        s->count -= need;
        ++s->acquired;
        SEMA_UNLOCK(s);
        return 0;
    }
    if (!block) { SEMA_UNLOCK(s); return ERR(16); }
    if (timeout && !*timeout) { ++s->timed_out; SEMA_UNLOCK(s); return ERR(60); }

    /* Priority-ordered semaphores (attr 2) are served FIFO: there is no
       PS4 priority scheduler, host threads run at equal priority. */
    if (trace_sema) {
        fprintf(stderr, "Runtime: blocking wait on semaphore %u (need %d, count %d)\n",
                id, need, s->count);
    }
    Waiter w = {.need = need, .result = 0, .done = 0, .sleeping = 0, .next = NULL};
    Waiter **tail = &s->first;
    while (*tail) tail = &(*tail)->next;
    *tail = &w;
    /* Adaptive spin budget: 16 us for hot worker barriers, 2 us for idle/long waits (off on <= 8T). */
    uint64_t spin_ns = sema_spin_enabled() ? ((s->fast_streak > 0) ? 16000ULL : 2000ULL) : 0ULL;
    if (timeout) {
        const uint64_t t_ns = (uint64_t)*timeout * 1000ULL;
        if (t_ns < 100000ULL) spin_ns = 0;
        else if (spin_ns > t_ns / 4ULL) spin_ns = t_ns / 4ULL;
    }

    const int prof = runtime_wait_profile_on();
    const int need_wait_clock = prof || (spin_ns > 0);
    const uint64_t wait_start = need_wait_clock ? runtime_wait_clock() : 0ULL;
    const uint64_t cond_start = timeout ? now_ns() : 0ULL;
    const uint64_t deadline = timeout ? cond_start + (uint64_t)*timeout * 1000ULL : 0ULL;

    int woke_fast = 0;
    /* Only drop & reacquire SEMA_LOCK when actually spinning in user space (> 8T CPUs).
       On <= 8T CPUs (spin_ns == 0), stay locked and enter the sleep path directly with zero
       redundant unlock+relock CAS round-trip. */
    if (spin_ns > 0) {
        SEMA_UNLOCK(s);
        unsigned iter = 0;
        while (!__atomic_load_n(&w.done, __ATOMIC_ACQUIRE)) {
            cpu_pause();
            if ((++iter & 31u) == 0u) {
                if (runtime_wait_clock() - wait_start >= spin_ns) break;
            }
        }
        woke_fast = __atomic_load_n(&w.done, __ATOMIC_ACQUIRE);
        if (!woke_fast) {
            SEMA_LOCK(s);
        }
    }

    if (!woke_fast) {
#ifdef _WIN32
        if (!__atomic_load_n(&w.done, __ATOMIC_ACQUIRE)) {
            w.sleeping = 1;
            ++s->sleepers;
            while (!__atomic_load_n(&w.done, __ATOMIC_ACQUIRE)) {
                const uint32_t seq = __atomic_load_n(&s->wake_seq, __ATOMIC_SEQ_CST);
                SEMA_UNLOCK(s);
                const int ok = bb_win32_wait_u32_until_ns(
                    &s->wake_seq, seq, timeout ? (deadline ? deadline : 1ULL) : 0ULL);
                SEMA_LOCK(s);
                if (!ok && !__atomic_load_n(&w.done, __ATOMIC_ACQUIRE)) {
                    Waiter **p = &s->first;
                    while (*p && *p != &w) p = &(*p)->next;
                    if (*p == &w) *p = w.next;
                    w.result = ERR(60);
                    __atomic_store_n(&w.done, 1, __ATOMIC_RELEASE);
                    ++s->timed_out;
                }
            }
            w.sleeping = 0;
            --s->sleepers;
            if (s->fast_streak > 0) --s->fast_streak;
        } else {
            woke_fast = 1;
        }
        SEMA_UNLOCK(s);
#else
        struct timespec end = {
            .tv_sec = (time_t)(deadline / 1000000000ULL),
            .tv_nsec = (long)(deadline % 1000000000ULL),
        };
        if (!__atomic_load_n(&w.done, __ATOMIC_ACQUIRE)) {
            w.sleeping = 1;
            ++s->sleepers;
            while (!__atomic_load_n(&w.done, __ATOMIC_ACQUIRE)) {
                int e = timeout ? pthread_cond_timedwait(&s->cond, &s->mtx, &end)
                                : pthread_cond_wait(&s->cond, &s->mtx);
                if (e == ETIMEDOUT && !__atomic_load_n(&w.done, __ATOMIC_ACQUIRE)) {
                    Waiter **p = &s->first;
                    while (*p && *p != &w) p = &(*p)->next;
                    if (*p == &w) *p = w.next;
                    w.result = ERR(60);
                    __atomic_store_n(&w.done, 1, __ATOMIC_RELEASE);
                    ++s->timed_out;
                } else if (e != 0 && e != ETIMEDOUT) {
                    host_check(e);
                }
            }
            w.sleeping = 0;
            --s->sleepers;
            if (s->fast_streak > 0) --s->fast_streak;
        } else {
            woke_fast = 1;
        }
        SEMA_UNLOCK(s);
#endif
    }

    if (need_wait_clock) {
        const uint64_t wait_elapsed = runtime_wait_clock() - wait_start;
        if (prof) runtime_wait_note(2, wait_elapsed);
        if (woke_fast && wait_elapsed < 16000ULL) {
            unsigned cur = __atomic_load_n(&s->fast_streak, __ATOMIC_RELAXED);
            if (cur < 8u) __atomic_store_n(&s->fast_streak, cur + 2u, __ATOMIC_RELAXED);
        }
    }
    const int32_t result = w.result;
    if (timeout) {
        uint64_t now = now_ns();
        *timeout = result ? 0u : (uint32_t)(now >= deadline ? 0ULL : (deadline - now) / 1000ULL);
    }
    return result;
}

static ABI int32_t sem_wait(uint32_t id, int32_t need, uint32_t *timeout) {
    return wait_count(id, need, timeout, 1);
}

static ABI int32_t sem_poll(uint32_t id, int32_t need) {
    return wait_count(id, need, NULL, 0);
}

static ABI int32_t sem_signal(uint32_t id, int32_t count) {
    Sema *s = lookup_sema(id);
    if (!s) return ERR(3);
    SEMA_LOCK(s);
    if (s->deleted) { SEMA_UNLOCK(s); return ERR(3); }
    if (count <= 0 || count > s->maximum - s->count) {
        SEMA_UNLOCK(s);
        return ERR(22);
    }
    s->count += count;
    ++s->signaled;
    int woken_sleepers = 0;
    Waiter **p = &s->first;
    while (*p) {
        Waiter *w = *p;
        if (w->need > s->count) { p = &w->next; continue; }
        s->count -= w->need;
        *p = w->next;
        w->result = 0;
        ++s->acquired;
        if (w->sleeping) ++woken_sleepers;
        __atomic_store_n(&w->done, 1, __ATOMIC_RELEASE);
    }
#ifdef _WIN32
    /* Bump wake_seq under lock, then UNLOCK BEFORE waking waiters to avoid Windows futex lock
       convoy. Always use wake_all (not wake_one) once unlocked so a spinning waiter that enters
       WaitOnAddress during the unlock window can never steal the sole wakeup from the done waiter.
       Sema slots are immortal (never freed), so &s->wake_seq stays valid after SEMA_UNLOCK. */
    if (woken_sleepers > 0) {
        __atomic_fetch_add(&s->wake_seq, 1, __ATOMIC_SEQ_CST);
    }
    SEMA_UNLOCK(s);
    if (woken_sleepers > 0) {
        bb_win32_wake_all_u32(&s->wake_seq);
    }
#else
    /* Keep pthread_cond_signal/broadcast inside SEMA_LOCK on Linux: glibc wait-morphing avoids
       convoy AND guarantees no spinning waiter can enter pthread_cond_wait and steal signal(). */
    if (woken_sleepers > 0) {
        if (woken_sleepers == 1 && s->sleepers == 1) host_check(pthread_cond_signal(&s->cond));
        else host_check(pthread_cond_broadcast(&s->cond));
    }
    SEMA_UNLOCK(s);
#endif
    return 0;
}

static int32_t wake_all_locked(Sema *s, int32_t result) {
    int32_t count = 0;
    while (s->first) {
        Waiter *w = s->first;
        s->first = w->next;
        w->result = result;
        __atomic_store_n(&w->done, 1, __ATOMIC_RELEASE);
        ++count;
    }
    return count;
}

static ABI int32_t sem_cancel(uint32_t id, int32_t count, int32_t *waiters) {
    Sema *s = lookup_sema(id);
    if (!s) return ERR(3);
    SEMA_LOCK(s);
    if (s->deleted) { SEMA_UNLOCK(s); return ERR(3); }
    if (count > s->maximum) { SEMA_UNLOCK(s); return ERR(22); }
    const int32_t n = wake_all_locked(s, ERR(85));
    if (waiters) *waiters = n;
    s->count = count < 0 ? s->initial : count;
    if (n > 0 && s->sleepers > 0) {
#ifdef _WIN32
        __atomic_fetch_add(&s->wake_seq, 1, __ATOMIC_SEQ_CST);
        bb_win32_wake_all_u32(&s->wake_seq);
#else
        host_check(pthread_cond_broadcast(&s->cond));
#endif
    }
    SEMA_UNLOCK(s);
    return 0;
}

static ABI int32_t sem_delete(uint32_t id) {
    Sema *s = lookup_sema(id);
    if (!s) return ERR(3);
    SEMA_LOCK(s);
    if (s->deleted) { SEMA_UNLOCK(s); return ERR(3); }
    s->deleted = 1;
    const int32_t n = wake_all_locked(s, ERR(13));
    if (n > 0 && s->sleepers > 0) {
#ifdef _WIN32
        __atomic_fetch_add(&s->wake_seq, 1, __ATOMIC_SEQ_CST);
        bb_win32_wake_all_u32(&s->wake_seq);
#else
        host_check(pthread_cond_broadcast(&s->cond));
#endif
    }
    SEMA_UNLOCK(s);
    __atomic_fetch_add(&deleted, 1, __ATOMIC_RELAXED);
    return 0;
}

/* Read-only test/diagnostic snapshot, not exposed to guest code. */
unsigned runtime_sema_waiters(uint32_t id) {
    Sema *s = lookup_sema(id);
    if (!s) return 0;
    SEMA_LOCK(s);
    unsigned n = 0;
    if (!s->deleted) {
        for (Waiter *w = s->first; w; w = w->next) ++n;
    }
    SEMA_UNLOCK(s);
    return n;
}

uintptr_t runtime_sema_resolve(const char *name) {
    if (runtime_nid_is(name, "188x57JYp0g")) return (uintptr_t)sem_create;
    if (runtime_nid_is(name, "Zxa0VhQVTsk")) return (uintptr_t)sem_wait;
    if (runtime_nid_is(name, "4czppHBiriw")) return (uintptr_t)sem_signal;
    if (runtime_nid_is(name, "12wOHk8ywb0")) return (uintptr_t)sem_poll;
    if (runtime_nid_is(name, "4DM06U2BNEY")) return (uintptr_t)sem_cancel;
    if (runtime_nid_is(name, "R1Jvn8bSCW8")) return (uintptr_t)sem_delete;
    return 0;
}

void runtime_sema_report(void) {
    size_t tot_acq = 0, tot_sig = 0, tot_to = 0;
    REG_LOCK();
    const uint32_t lim = next_id < SEMA_SLOTS ? next_id : SEMA_SLOTS;
    for (uint32_t i = 1; i < lim; ++i) {
        Sema *s = __atomic_load_n(&sema_slots[i], __ATOMIC_ACQUIRE);
        if (s) {
            tot_acq += s->acquired;
            tot_sig += s->signaled;
            tot_to += s->timed_out;
        }
    }
    for (Sema *s = overflow_list; s; s = s->next) {
        tot_acq += s->acquired;
        tot_sig += s->signaled;
        tot_to += s->timed_out;
    }
    printf("Runtime: semaphores created=%zu, deleted=%zu, acquired=%zu, signals=%zu, timeouts=%zu\n",
           created, deleted, tot_acq, tot_sig, tot_to);
    REG_UNLOCK();
}

// In-process pthread_rwlock replacement for pspkgd.
//
// OpenSSL 3.5.x (shipped by the payload SDK) creates a pthread_rwlock for
// every SSL_CTX via CRYPTO_THREAD_lock_new(). On the console libkernel's
// pthread_rwlock_init starts failing after a workload of crawl/verify/cover
// requests (the kernel objects accumulate/fail; PS5 homebrew projects hit the
// same thing with OpenSSL 3.5.2). Once it fails, SSL_CTX_new fails and every
// new HTTPS handshake dies as curl "SSL connect error" (HTTP 0) - which is
// exactly the download failure seen on 12.20.
//
// pspkgd links with --wrap=pthread_rwlock_* so the OpenSSL calls never reach
// libkernel: the lock state lives in the pthread_rwlock_t word itself and is
// driven with GCC atomics only. No syscalls, nothing to exhaust.
//
// State word layout (32 bits):
//   bits  0..19  active readers
//   bit   20     writer holds the lock
//   bits  21..31 waiting writers (count; each waiter owns one unit)
// A single "waiter" bit is NOT enough: with two blocked writers the second
// one's waiter bit could be cleared by the first writer's unlock, leaving the
// loser spinning forever in wrlock() - that wedged libcurl threads inside
// OpenSSL handshakes (10 workers connecting at once) and made crawls/requests
// hang indefinitely with no timeout. Counting waiters fixes that.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#define RL_READERS     0x000FFFFFu /* 20 bits */
#define RL_WRITER      0x00100000u /* bit 20 */
#define RL_WAIT_MASK   0xFFE00000u /* bits 21..31 */
#define RL_WAIT_UNIT   0x00200000u /* one waiting writer */

static inline uint32_t rl_load(uint32_t* w) {
    return __atomic_load_n(w, __ATOMIC_ACQUIRE);
}

static void rl_backoff(unsigned* spins) {
    (*spins)++;
    if (*spins < 2000) {
        __asm__ __volatile__("pause" ::: "memory");
    } else {
        usleep(100);
    }
}

int __wrap_pthread_rwlock_init(pthread_rwlock_t* lock, const pthread_rwlockattr_t* attr) {
    (void)attr;
    if (!lock) return EINVAL;
    memset(lock, 0, sizeof(*lock));
    return 0;
}

int __wrap_pthread_rwlock_destroy(pthread_rwlock_t* lock) {
    if (!lock) return EINVAL;
    __atomic_store_n((uint32_t*)(void*)lock, 0u, __ATOMIC_RELEASE);
    return 0;
}

int __wrap_pthread_rwlock_rdlock(pthread_rwlock_t* lock) {
    if (!lock) return EINVAL;
    uint32_t* w = (uint32_t*)(void*)lock;
    unsigned spins = 0;
    for (;;) {
        uint32_t v = rl_load(w);
        /* writer active or writers waiting: block new readers (writer pref) */
        if (v & (RL_WRITER | RL_WAIT_MASK)) {
            rl_backoff(&spins);
            continue;
        }
        if (__atomic_compare_exchange_n(w, &v, v + 1, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
        rl_backoff(&spins);
    }
}

int __wrap_pthread_rwlock_wrlock(pthread_rwlock_t* lock) {
    if (!lock) return EINVAL;
    uint32_t* w = (uint32_t*)(void*)lock;
    unsigned spins = 0;
    __atomic_fetch_add(w, RL_WAIT_UNIT, __ATOMIC_RELAXED);
    for (;;) {
        uint32_t v = rl_load(w);
        /* no active readers and no writer: take the lock, consuming my wait
           unit (other waiting writers keep theirs) */
        if (!(v & RL_READERS) && !(v & RL_WRITER) && (v & RL_WAIT_MASK)) {
            uint32_t nv = (v - RL_WAIT_UNIT) | RL_WRITER;
            if (__atomic_compare_exchange_n(w, &v, nv, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
        }
        rl_backoff(&spins);
    }
}

int __wrap_pthread_rwlock_tryrdlock(pthread_rwlock_t* lock) {
    if (!lock) return EINVAL;
    uint32_t* w = (uint32_t*)(void*)lock;
    uint32_t v = rl_load(w);
    if (v & (RL_WRITER | RL_WAIT_MASK)) return EBUSY;
    if (__atomic_compare_exchange_n(w, &v, v + 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
    return EBUSY;
}

int __wrap_pthread_rwlock_trywrlock(pthread_rwlock_t* lock) {
    if (!lock) return EINVAL;
    uint32_t* w = (uint32_t*)(void*)lock;
    uint32_t zero = 0;
    if (__atomic_compare_exchange_n(w, &zero, RL_WRITER, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
    return EBUSY;
}

int __wrap_pthread_rwlock_unlock(pthread_rwlock_t* lock) {
    if (!lock) return EINVAL;
    uint32_t* w = (uint32_t*)(void*)lock;
    uint32_t v = rl_load(w);
    if (v & RL_WRITER) {
        /* clear only the writer bit; keep waiting-writer units intact so the
           next blocked writer can take over */
        for (;;) {
            uint32_t nv = v & ~RL_WRITER;
            if (__atomic_compare_exchange_n(w, &v, nv, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 0;
        }
    }
    for (;;) {
        if ((v & RL_READERS) == 0) return 0;
        uint32_t nv = v - 1; /* only decrements the reader count */
        if (__atomic_compare_exchange_n(w, &v, nv, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return 0;
    }
}

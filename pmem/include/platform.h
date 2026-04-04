/*
 * platform.h — Platform abstraction for pmem-tier.
 *
 * Provides threading primitives that compile on:
 *   - Linux (pthreads)
 *   - macOS (pthreads + os_unfair_lock for spinlocks)
 *   - Windows (SRWLOCK + CRITICAL_SECTION)
 *   - Bare-metal ARM (single-threaded no-ops)
 *
 * Included by cache.h and tinylfu.h when PMEM_THREAD_SAFE is defined.
 */
#ifndef PMEM_PLATFORM_H
#define PMEM_PLATFORM_H

#ifdef BARE_METAL

/* ---- Bare-metal: single-threaded stubs ---- */
typedef int pthread_rwlock_t;
typedef int pthread_spinlock_t;
#define PTHREAD_PROCESS_PRIVATE 0

static inline int pthread_rwlock_init(pthread_rwlock_t *l, const void *a)
    { (void)l; (void)a; return 0; }
static inline int pthread_rwlock_destroy(pthread_rwlock_t *l)
    { (void)l; return 0; }
static inline int pthread_rwlock_rdlock(pthread_rwlock_t *l)
    { (void)l; return 0; }
static inline int pthread_rwlock_wrlock(pthread_rwlock_t *l)
    { (void)l; return 0; }
static inline int pthread_rwlock_unlock(pthread_rwlock_t *l)
    { (void)l; return 0; }

static inline int pthread_spin_init(pthread_spinlock_t *l, int pshared)
    { (void)l; (void)pshared; return 0; }
static inline int pthread_spin_destroy(pthread_spinlock_t *l)
    { (void)l; return 0; }
static inline int pthread_spin_lock(pthread_spinlock_t *l)
    { (void)l; return 0; }
static inline int pthread_spin_unlock(pthread_spinlock_t *l)
    { (void)l; return 0; }

/* Separate rd/wr unlock (no-op on bare-metal) */
static inline int pmem_rwlock_rdunlock(pthread_rwlock_t *l) { (void)l; return 0; }
static inline int pmem_rwlock_wrunlock(pthread_rwlock_t *l) { (void)l; return 0; }

#elif defined(_WIN32)

/* ---- Windows: SRWLOCK + CRITICAL_SECTION ---- */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

/* Map pthread types to Windows equivalents */
typedef SRWLOCK            pthread_rwlock_t;
typedef CRITICAL_SECTION   pthread_spinlock_t;
#define PTHREAD_PROCESS_PRIVATE 0

/* ssize_t not defined in MSVC */
#ifndef _SSIZE_T_DEFINED
typedef intptr_t ssize_t;
#define _SSIZE_T_DEFINED
#endif

/* rwlock: backed by SRWLOCK (zero-init, no destroy needed) */
static inline int pthread_rwlock_init(pthread_rwlock_t *l, const void *a)
    { (void)a; InitializeSRWLock(l); return 0; }
static inline int pthread_rwlock_destroy(pthread_rwlock_t *l)
    { (void)l; return 0; }
static inline int pthread_rwlock_rdlock(pthread_rwlock_t *l)
    { AcquireSRWLockShared(l); return 0; }
static inline int pthread_rwlock_wrlock(pthread_rwlock_t *l)
    { AcquireSRWLockExclusive(l); return 0; }

/* SRWLOCK requires separate shared/exclusive release.
 * pthread_rwlock_unlock doesn't know which mode — use pmem_rwlock_*unlock instead. */
static inline int pmem_rwlock_rdunlock(pthread_rwlock_t *l)
    { ReleaseSRWLockShared(l); return 0; }
static inline int pmem_rwlock_wrunlock(pthread_rwlock_t *l)
    { ReleaseSRWLockExclusive(l); return 0; }

/* Legacy: pthread_rwlock_unlock — SHOULD NOT be called on Windows.
 * Provided to avoid compile errors in code that doesn't use the split macros. */
static inline int pthread_rwlock_unlock(pthread_rwlock_t *l)
    { ReleaseSRWLockExclusive(l); return 0; }

/* spinlock: backed by CRITICAL_SECTION with high spin count */
static inline int pthread_spin_init(pthread_spinlock_t *l, int pshared)
    { (void)pshared; InitializeCriticalSectionAndSpinCount(l, 4000); return 0; }
static inline int pthread_spin_destroy(pthread_spinlock_t *l)
    { DeleteCriticalSection(l); return 0; }
static inline int pthread_spin_lock(pthread_spinlock_t *l)
    { EnterCriticalSection(l); return 0; }
static inline int pthread_spin_unlock(pthread_spinlock_t *l)
    { LeaveCriticalSection(l); return 0; }

#elif defined(__APPLE__)

/* ---- macOS: pthreads + os_unfair_lock (no pthread_spinlock_t on macOS) ---- */
#include <pthread.h>
#include <os/lock.h>

/* macOS doesn't have pthread_spinlock_t — use os_unfair_lock instead */
typedef os_unfair_lock pthread_spinlock_t;
#ifndef PTHREAD_PROCESS_PRIVATE
#define PTHREAD_PROCESS_PRIVATE 0
#endif

static inline int pthread_spin_init(pthread_spinlock_t *l, int pshared)
    { (void)pshared; *l = OS_UNFAIR_LOCK_INIT; return 0; }
static inline int pthread_spin_destroy(pthread_spinlock_t *l)
    { (void)l; return 0; }
static inline int pthread_spin_lock(pthread_spinlock_t *l)
    { os_unfair_lock_lock(l); return 0; }
static inline int pthread_spin_unlock(pthread_spinlock_t *l)
    { os_unfair_lock_unlock(l); return 0; }

static inline int pmem_rwlock_rdunlock(pthread_rwlock_t *l)
    { return pthread_rwlock_unlock(l); }
static inline int pmem_rwlock_wrunlock(pthread_rwlock_t *l)
    { return pthread_rwlock_unlock(l); }

#else

/* ---- Linux: real pthreads ---- */
#include <pthread.h>

/* On pthreads, both rd and wr unlock call the same function */
static inline int pmem_rwlock_rdunlock(pthread_rwlock_t *l)
    { return pthread_rwlock_unlock(l); }
static inline int pmem_rwlock_wrunlock(pthread_rwlock_t *l)
    { return pthread_rwlock_unlock(l); }

#endif /* BARE_METAL / _WIN32 / __APPLE__ / Linux */

#endif /* PMEM_PLATFORM_H */

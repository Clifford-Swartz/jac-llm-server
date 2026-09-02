#ifndef PMEM_TIER_CACHE_H
#define PMEM_TIER_CACHE_H

#include "types.h"
#include "tinylfu.h"
#include "include/clockpro.h"

/* ---- Thread-safety (enabled by -DPMEM_THREAD_SAFE on Linux daemon builds) ----
 *
 * Locking order (always acquire in this order to prevent deadlock):
 *   1. page_table_lock  (rwlock  — rd for hits, wr for insertions/evictions)
 *   2. lru_lock         (spinlock — LRU list mutations, eviction selection)
 *   3. tinylfu->lock    (spinlock — inside tinylfu.c, acquired from handle_miss)
 *   4. stats            (atomics  — no lock needed)
 */
#ifdef PMEM_THREAD_SAFE
#  include "include/platform.h"
#  ifdef _WIN32
#    include <intrin.h>
#    define STAT_INC(x)    ((void)_InterlockedIncrement64((volatile long long*)&(x)))
#    define STAT_ADD(x, n) ((void)_InterlockedExchangeAdd64((volatile long long*)&(x), (long long)(n)))
#  else
#    define STAT_INC(x)    ((void)__atomic_add_fetch(&(x), 1,   __ATOMIC_RELAXED))
#    define STAT_ADD(x, n) ((void)__atomic_add_fetch(&(x), (n), __ATOMIC_RELAXED))
#  endif
#  define PT_RDLOCK(cm)    pthread_rwlock_rdlock(&(cm)->page_table_lock)
#  define PT_RDUNLOCK(cm)  pmem_rwlock_rdunlock(&(cm)->page_table_lock)
#  define PT_WRLOCK(cm)    pthread_rwlock_wrlock(&(cm)->page_table_lock)
#  define PT_WRUNLOCK(cm)  pmem_rwlock_wrunlock(&(cm)->page_table_lock)
#  define LRU_LOCK(cm)     pthread_spin_lock(&(cm)->lru_lock)
#  define LRU_UNLOCK(cm)   pthread_spin_unlock(&(cm)->lru_lock)
#else
#  define STAT_INC(x)      ((x)++)
#  define STAT_ADD(x, n)   ((x) += (n))
#  define PT_RDLOCK(cm)    ((void)0)
#  define PT_RDUNLOCK(cm)  ((void)0)
#  define PT_WRLOCK(cm)    ((void)0)
#  define PT_WRUNLOCK(cm)  ((void)0)
#  define LRU_LOCK(cm)     ((void)0)
#  define LRU_UNLOCK(cm)   ((void)0)
#endif

/* Hash table bucket for page lookup */
typedef struct page_bucket {
    page_entry_t        entry;
    struct page_bucket  *hash_next;   /* hash chain */
} page_bucket_t;

/* Region tracker for huge page promotion */
typedef struct {
    uint32_t    access_count;       /* accesses to pages in this region */
    uint32_t    unique_pages;       /* distinct pages accessed */
    bool        promoted;           /* already promoted to huge page */
} region_tracker_t;

/* Prefetch state */
typedef struct {
    page_id_t   last_page;
    page_id_t   last_last_page;     /* for stride detection */
    int64_t     last_stride;
    uint32_t    sequential_count;   /* consecutive sequential accesses */
} prefetch_state_t;

/* Main cache/tier manager */
typedef struct {
    tier_config_t   config;
    tier_stats_t    stats;

    /* Page table (hash table) — protected by page_table_lock */
    page_bucket_t   **hash_table;
    uint32_t        hash_size;      /* number of buckets (power of 2) */
    uint32_t        hash_mask;

    /* LRU list (doubly-linked, intrusive) — protected by lru_lock */
    page_bucket_t   *lru_head;      /* most recently used */
    page_bucket_t   *lru_tail;      /* least recently used (eviction candidate) */
    uint64_t        cached_pages;   /* current pages in DRAM */
    uint64_t        max_cached_pages; /* max pages that fit in DRAM */

    /* Ghost cache for thrashing detection — protected by lru_lock */
    page_id_t       *ghost_buffer;      /* ring buffer: eviction order */
    uint32_t        ghost_size;
    uint32_t        ghost_head;
    uint32_t        ghost_count;
    page_id_t       *ghost_hash;        /* open-addressing hash set: O(1) lookup */
    uint32_t        ghost_hash_size;    /* power of 2, >= ghost_size * 4 */
    uint32_t        ghost_hash_mask;

    /* TinyLFU (used when eviction_policy == EVICTION_LRU_TINYLFU) */
    tinylfu_t       *tinylfu;

    /* CLOCK-Pro (used when eviction_policy == EVICTION_CLOCKPRO) */
    clockpro_t      *clockpro;

    /* Region trackers for huge page promotion */
    region_tracker_t *regions;
    uint64_t        num_regions;    /* total_size / 2MB */

    /* Prefetch state — protected by lru_lock */
    prefetch_state_t prefetch;

    /* Tick counter for LRU ordering — atomic increment */
    uint64_t        tick;

    /* Log-structured write buffer */
    uint64_t        log_write_pos;  /* next write position in NAND log */

    /* Phase B: DRAM slot allocator (NULL in simulation mode) */
    void            *dram_buffer;      /* copy of config.dram_buffer */
    uint32_t        *free_slots;       /* stack of available cache slot indices */
    uint32_t        free_slot_top;     /* stack pointer (0 = empty, max = all free) */

#ifdef PMEM_THREAD_SAFE
    pthread_rwlock_t   page_table_lock; /* rd=hits, wr=insert/evict */
    pthread_spinlock_t lru_lock;        /* LRU list and ghost cache mutations */
#endif
} cache_manager_t;

/* Lifecycle */
cache_manager_t *cache_create(tier_config_t *config);
void cache_destroy(cache_manager_t *cm);

/* Core access path - returns latency in ns */
uint64_t cache_access(cache_manager_t *cm, page_id_t page, access_type_t type);

/* Get current statistics */
tier_stats_t *cache_get_stats(cache_manager_t *cm);

/* Print statistics summary */
void cache_print_stats(cache_manager_t *cm);

/* Reset statistics (for warmup period) */
void cache_reset_stats(cache_manager_t *cm);

/* Returns pointer into the DRAM buffer for a cached page (NULL in sim mode or on miss) */
void *cache_get_page_ptr(cache_manager_t *cm, page_id_t page);

/* jac-llm: admit a page whose data the caller already has in `src`.
 * Allocates a cache slot, performs eviction if needed, and memcpy's `src`
 * into the slot — skipping the per-page backend.read_page call. Used by
 * the SEH fault handler to prewarm a 64 KB chunk after one bulk ReadFile.
 * `src` must point to at least `cm->config.page_size` bytes. */
void cache_admit_with_data(cache_manager_t *cm, page_id_t page, const void *src);

#endif /* PMEM_TIER_CACHE_H */

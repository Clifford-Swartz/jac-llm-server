#ifndef PMEM_TIER_TYPES_H
#define PMEM_TIER_TYPES_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Page sizes */
#define PAGE_4K     (4ULL * 1024)
#define PAGE_64K    (64ULL * 1024)
#define PAGE_2M     (2ULL * 1024 * 1024)

/* Default config */
#define DEFAULT_PAGE_SIZE       PAGE_4K
#define DEFAULT_CACHE_MB        8192        /* 8 GB DRAM cache */
#define DEFAULT_TOTAL_GB        1024        /* 1 TB total capacity */
#define DEFAULT_NAND_LATENCY_NS 10000       /* 10 µs */
#define DEFAULT_DRAM_LATENCY_NS 150         /* 150 ns (includes CXL/NVMe overhead) */
#define DEFAULT_PREFETCH_DEPTH  16          /* pages to prefetch ahead */
#define DEFAULT_PROMOTION_THRESH 8          /* accesses before huge page promotion */

/* TinyLFU config */
#define TINYLFU_HASH_COUNT      4           /* number of hash functions */
#define TINYLFU_COUNTER_BITS    4           /* bits per counter (max value 15) */
#define TINYLFU_COUNTER_MAX     ((1 << TINYLFU_COUNTER_BITS) - 1)

/* Thrashing detection */
#define MIGRATION_RATIO_WARN    0.05        /* 5% = warning */
#define MIGRATION_RATIO_CRIT    0.20        /* 20% = thrashing */
#define MIN_RESIDENCY_ACCESSES  8           /* hysteresis: min accesses before eviction */

typedef uint64_t page_addr_t;   /* page-aligned address */
typedef uint64_t page_id_t;     /* page number = addr >> page_shift */

typedef enum {
    PAGE_LOC_NONE = 0,      /* not tracked */
    PAGE_LOC_DRAM,          /* in DRAM cache */
    PAGE_LOC_NAND,          /* in NAND backing store */
    PAGE_LOC_MIGRATING,     /* being moved between tiers */
} page_location_t;

typedef enum {
    PAGE_SIZE_4K = 0,
    PAGE_SIZE_64K,
    PAGE_SIZE_2M,
    PAGE_SIZE_COUNT,
} page_size_class_t;

typedef enum {
    ACCESS_READ = 0,
    ACCESS_WRITE,
} access_type_t;

typedef enum {
    EVICTION_LRU_TINYLFU = 0,   /* LRU eviction + TinyLFU admission (default) */
    EVICTION_CLOCKPRO,          /* CLOCK-Pro: scan-resistant, FPGA-friendly */
    EVICTION_LRU_ONLY,          /* plain LRU, no admission gate */
} eviction_policy_t;

/* Forward declaration so page_entry_t can use typed LRU pointers */
struct page_bucket;

/* Sentinel: page has no DRAM cache slot assigned */
#define CACHE_SLOT_NONE ((uint32_t)-1)

/* Backend I/O callbacks — swappable between sim (NULL) and real I/O */
typedef struct {
    void *ctx;   /* opaque handle passed to each callback (e.g. file descriptor) */
    int (*read_page)(void *ctx, uint64_t offset, void *buf, uint32_t len);
    int (*write_page)(void *ctx, uint64_t offset, const void *buf, uint32_t len);
} backend_ops_t;

/* Per-page metadata */
typedef struct {
    page_id_t       id;
    page_location_t location;
    page_size_class_t size_class;
    bool            dirty;
    bool            prefetched;         /* loaded via background prefetch */
    uint32_t        access_count;       /* total accesses since cached */
    uint32_t        residency_count;    /* accesses since last migration */
    uint64_t        last_access_tick;   /* for LRU ordering */
    uint64_t        nand_lba;           /* byte offset in backing store */
    uint32_t        cache_slot;         /* index into dram_buffer (CACHE_SLOT_NONE in sim) */
    /* LRU doubly-linked list — typed to avoid aliasing UB */
    struct page_bucket *lru_prev;
    struct page_bucket *lru_next;
} page_entry_t;

/* Runtime statistics */
typedef struct {
    uint64_t total_accesses;
    uint64_t dram_hits;
    uint64_t nand_misses;
    uint64_t evictions;
    uint64_t dirty_writebacks;
    uint64_t promotions;        /* huge page promotions */
    uint64_t demotions;         /* huge page splits */
    uint64_t prefetch_issued;
    uint64_t prefetch_hits;     /* prefetched pages that were later accessed */
    uint64_t admissions_rejected; /* TinyLFU rejections */
    uint64_t migrations;        /* total page movements between tiers */
    uint64_t total_latency_ns;
    uint64_t max_latency_ns;
    /* rolling window for migration ratio (resets every 100K accesses) */
    uint64_t window_accesses;
    uint64_t window_migrations;
    double   peak_window_migration_ratio;
    /* write amplification tracking */
    uint64_t host_writes;       /* total write accesses from host */
    uint64_t nand_reads;        /* pages loaded from NAND (= cache misses) */
    uint64_t nand_writes;       /* pages written to NAND (dirty evictions) */
    uint64_t dirty_evictions;   /* evictions that required writeback */
    uint64_t clean_evictions;   /* evictions with no writeback needed */
} tier_stats_t;

/* Configuration */
typedef struct {
    uint64_t    cache_size_bytes;    /* DRAM cache size */
    uint64_t    total_size_bytes;    /* total addressable capacity */
    uint32_t    page_size;           /* base page size (4K) */
    uint32_t    page_shift;          /* log2(page_size) */
    uint32_t    nand_latency_ns;
    uint32_t    dram_latency_ns;
    uint32_t    prefetch_depth;
    uint32_t    promotion_threshold;
    bool        enable_tinylfu;
    bool        enable_huge_pages;
    bool        enable_prefetch;
    bool        enable_log_writes;
    bool        enable_hysteresis;
    eviction_policy_t eviction_policy;  /* default: EVICTION_LRU_TINYLFU */
    /* Phase B: real I/O backend. NULL read_page/write_page = simulation mode */
    backend_ops_t backend;
    void        *dram_buffer;        /* pre-allocated DRAM cache buffer (NULL in sim) */
    /* Eviction notification — called when a page is removed from DRAM cache.
     * Used by SEH frontend to VirtualFree(MEM_DECOMMIT) the virtual page. */
    void        (*on_evict)(void *evict_ctx, page_id_t page_id);
    void        *evict_ctx;
} tier_config_t;

/* Initialize config with defaults */
static inline void tier_config_defaults(tier_config_t *cfg) {
    cfg->cache_size_bytes    = (uint64_t)DEFAULT_CACHE_MB * 1024 * 1024;
    cfg->total_size_bytes    = (uint64_t)DEFAULT_TOTAL_GB * 1024 * 1024 * 1024;
    cfg->page_size           = DEFAULT_PAGE_SIZE;
    /* compute page_shift from page_size instead of hardcoding */
    uint32_t shift = 0, ps = DEFAULT_PAGE_SIZE;
    while (ps > 1) { ps >>= 1; shift++; }
    cfg->page_shift          = shift;
    cfg->nand_latency_ns     = DEFAULT_NAND_LATENCY_NS;
    cfg->dram_latency_ns     = DEFAULT_DRAM_LATENCY_NS;
    cfg->prefetch_depth      = DEFAULT_PREFETCH_DEPTH;
    cfg->promotion_threshold = DEFAULT_PROMOTION_THRESH;
    cfg->enable_tinylfu      = true;
    cfg->enable_huge_pages   = true;
    cfg->enable_prefetch     = true;
    cfg->enable_log_writes   = true;
    cfg->enable_hysteresis   = true;
    cfg->eviction_policy     = EVICTION_LRU_TINYLFU;
    /* Phase B: disabled by default — simulator runs without a real backend */
    cfg->backend.ctx        = NULL;
    cfg->backend.read_page  = NULL;
    cfg->backend.write_page = NULL;
    cfg->dram_buffer        = NULL;
    cfg->on_evict           = NULL;
    cfg->evict_ctx          = NULL;
}

#endif /* PMEM_TIER_TYPES_H */

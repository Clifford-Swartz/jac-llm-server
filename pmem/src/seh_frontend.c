/*
 * seh_frontend.c — Windows SEH frontend for pmem-tier.
 *
 * Uses VirtualAlloc(MEM_RESERVE) to create a large virtual address space,
 * then catches EXCEPTION_ACCESS_VIOLATION via a Vectored Exception Handler
 * (VEH) to transparently resolve page faults through the cache engine.
 *
 * This is the Windows equivalent of uffd_frontend.c (Linux userfaultfd).
 *
 * Key differences from uffd:
 *   - Fault handler runs in the faulting thread (not a separate handler thread)
 *   - Uses VirtualAlloc(MEM_COMMIT) to map physical pages on demand
 *   - Eviction uses VirtualFree(MEM_DECOMMIT) to release physical pages
 *   - No separate fault delivery fd — VEH is process-wide
 */
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>   /* getenv, atoi — without this, getenv is implicitly
                       * declared int() and the returned pointer is truncated
                       * to 32 bits on x64, causing a crash later. */
#include <string.h>
#include <malloc.h>   /* _aligned_malloc for the per-thread bulk buffer */

#include "../cache.h"
#include "../include/seh_frontend.h"

#define SEH_PAGE_SIZE  4096

/* ---- Module state -------------------------------------------------------- */

#define SEH_MAX_REGIONS 16

typedef struct {
    void              *region;       /* VirtualAlloc'd reserved region */
    uint64_t           region_size;
    cache_manager_t   *cm;
    uint32_t           page_size;
    uint32_t           page_shift;
} seh_region_t;

static struct {
    seh_region_t       regions[SEH_MAX_REGIONS];
    int                n_regions;
    PVOID              veh_handle;   /* AddVectoredExceptionHandler handle */
    volatile LONG64    faults;       /* total faults resolved */
    volatile LONG64    hits;         /* faults where page was already in cache */
} g_seh;

/* ---- VEH fault handler -------------------------------------------------- */

/* jac-llm: chunk size for bulk fault reads. NVMe random 4K read maxes
 * around 200 MB/s; 64 KB hits ~3 GB/s; 1 MB hits ~6 GB/s. Tunable via
 * PMEM_FAULT_CHUNK_KB (default 64; max 1024).
 *
 * The bulk buffer is a PER-THREAD HEAP allocation reached through an
 * 8-byte TLS *pointer* (t_bulk_buf), lazily allocated on first fault in
 * each thread. This is the fix for the old crash: a `__declspec(thread)`
 * static *array* placed the whole 1 MB in the .tls section, which the
 * loader eagerly commits per thread and which broke thread/process
 * creation mid-load. A TLS pointer costs 8 bytes; the backing store
 * (up to 1 MB) lives on the heap, one allocation per worker thread. */
#define SEH_BULK_BUF_MAX_BYTES (1024 * 1024)   /* upper bound = max chunk */
static uint32_t s_fault_chunk_pages = 0;

static uint32_t fault_chunk_pages(uint32_t page_size) {
    if (s_fault_chunk_pages != 0) return s_fault_chunk_pages;
    const char *env = getenv("PMEM_FAULT_CHUNK_KB");
    uint32_t kb = env ? (uint32_t)atoi(env) : 64;
    if (kb < 4)    kb = 4;
    if (kb > 1024) kb = 1024;   /* 1 MB heap buffer per thread */
    s_fault_chunk_pages = (kb * 1024u) / page_size;
    if (s_fault_chunk_pages == 0) s_fault_chunk_pages = 1;
    return s_fault_chunk_pages;
}

/* Per-thread bulk-read buffer: 8-byte TLS pointer + lazy heap alloc.
 * Aligned to the page size so it also satisfies FILE_FLAG_NO_BUFFERING
 * reads in the file backend. Never freed — one allocation per worker
 * thread, reclaimed by the OS at process exit. */
static __declspec(thread) uint8_t *t_bulk_buf = NULL;

static uint8_t *get_bulk_buf(void) {
    if (!t_bulk_buf)
        t_bulk_buf = (uint8_t *)_aligned_malloc(SEH_BULK_BUF_MAX_BYTES, SEH_PAGE_SIZE);
    return t_bulk_buf;
}

static LONG CALLBACK seh_veh_handler(EXCEPTION_POINTERS *ep) {
    /* Only handle access violations */
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;

    /* ExceptionInformation[0]: 0=read, 1=write, 8=DEP
     * ExceptionInformation[1]: fault address */
    ULONG_PTR fault_addr = ep->ExceptionRecord->ExceptionInformation[1];
    int is_write = (ep->ExceptionRecord->ExceptionInformation[0] == 1);

    /* Find which region owns this fault address */
    seh_region_t *r = NULL;
    for (int i = 0; i < g_seh.n_regions; i++) {
        ULONG_PTR start = (ULONG_PTR)g_seh.regions[i].region;
        ULONG_PTR end   = start + g_seh.regions[i].region_size;
        if (fault_addr >= start && fault_addr < end) {
            r = &g_seh.regions[i];
            break;
        }
    }
    if (!r) return EXCEPTION_CONTINUE_SEARCH;  /* Not our region */

    /* Calculate page-aligned address and page ID for the actual fault */
    ULONG_PTR region_start = (ULONG_PTR)r->region;
    ULONG_PTR page_start = fault_addr & ~((ULONG_PTR)r->page_size - 1);
    uint64_t  page_id    = (page_start - region_start) >> r->page_shift;

    /* Commit just the faulting page — that's the only one we'll write to.
     * The other pages in the chunk get cached (in cm->dram_buffer) and
     * commit lazily when they fault later. Eviction in cache_manager will
     * decommit committed SEH pages via seh_evict_callback as expected. */
    void *committed = VirtualAlloc((void *)page_start, r->page_size,
                                   MEM_COMMIT, PAGE_READWRITE);
    if (!committed) {
        fprintf(stderr, "[seh] VirtualAlloc(MEM_COMMIT) failed at %p: err=%lu\n",
                (void *)page_start, (unsigned long)GetLastError());
        return EXCEPTION_CONTINUE_SEARCH;
    }

    access_type_t type = is_write ? ACCESS_WRITE : ACCESS_READ;

    /* jac-llm: bulk-read fault clustering. One ReadFile of N pages, then
     * admit each page to the cache. Subsequent faults within this chunk
     * hit the cache without further disk I/O. */
    uint32_t chunk_pages = fault_chunk_pages(r->page_size);
    uint8_t *bulk_buf = (chunk_pages > 1 && r->cm->config.backend.read_page)
                        ? get_bulk_buf() : NULL;
    if (bulk_buf) {   /* NULL = single-page mode or OOM → fall through below */
        uint64_t chunk_bytes = (uint64_t)chunk_pages * r->page_size;
        ULONG_PTR fault_off  = fault_addr - region_start;
        ULONG_PTR chunk_off  = fault_off & ~(ULONG_PTR)(chunk_bytes - 1);

        /* Don't read past file end */
        uint64_t this_chunk = chunk_bytes;
        if (chunk_off + this_chunk > r->region_size)
            this_chunk = r->region_size - chunk_off;
        uint32_t this_pages = (uint32_t)(this_chunk / r->page_size);

        int rc = r->cm->config.backend.read_page(
            r->cm->config.backend.ctx,
            (uint64_t)chunk_off, bulk_buf, (uint32_t)this_chunk);

        if (rc == 0 || rc == -1) {
            /* fb_read_page returns -1 on short read at EOF but still
             * fills + zero-pads — its data is usable either way. Admit
             * each page in the chunk so future faults hit the cache. */
            uint64_t chunk_start_page = chunk_off >> r->page_shift;
            for (uint32_t i = 0; i < this_pages; i++) {
                cache_admit_with_data(
                    r->cm,
                    chunk_start_page + i,
                    bulk_buf + (size_t)i * r->page_size);
            }
        }
    }

    /* Either chunk admit happened (fault page now in cache) or we fell
     * through. Standard cache_access for the faulting page, with the
     * legacy single-page fallback if cache rejected the admission. */
    cache_access(r->cm, page_id, type);
    void *cached = cache_get_page_ptr(r->cm, page_id);
    if (cached) {
        memcpy((void *)page_start, cached, r->page_size);
        _InterlockedIncrement64(&g_seh.hits);
    } else {
        uint64_t offset = (uint64_t)page_id * r->page_size;
        if (r->cm->config.backend.read_page) {
            r->cm->config.backend.read_page(
                r->cm->config.backend.ctx,
                offset, (void *)page_start, r->page_size);
        } else {
            memset((void *)page_start, 0, r->page_size);
        }
    }

    _InterlockedIncrement64(&g_seh.faults);
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* ---- Eviction callback -------------------------------------------------- */

void seh_evict_callback(void *ctx, page_id_t page_id) {
    /* ctx is the seh_region_t pointer */
    seh_region_t *r = (seh_region_t *)ctx;
    if (!r || !r->region) return;
    ULONG_PTR page_start = (ULONG_PTR)r->region +
                           (ULONG_PTR)page_id * r->page_size;
    /* Decommit the physical page — next access will fault again */
    VirtualFree((void *)page_start, r->page_size, MEM_DECOMMIT);
}

/* ---- Public API --------------------------------------------------------- */

void *seh_create(cache_manager_t *cm, uint64_t region_size, uint32_t prefetch_pages) {
    (void)prefetch_pages;

    if (g_seh.n_regions >= SEH_MAX_REGIONS) {
        fprintf(stderr, "[seh] Max regions (%d) reached\n", SEH_MAX_REGIONS);
        return NULL;
    }

    /* Round up to page boundary */
    region_size = (region_size + SEH_PAGE_SIZE - 1) & ~((uint64_t)SEH_PAGE_SIZE - 1);

    /* Reserve virtual address space — no physical pages committed yet */
    void *region = VirtualAlloc(NULL, (SIZE_T)region_size,
                                MEM_RESERVE, PAGE_NOACCESS);
    if (!region) {
        fprintf(stderr, "[seh] VirtualAlloc(MEM_RESERVE, %llu) failed: err=%lu\n",
                (unsigned long long)region_size, (unsigned long)GetLastError());
        return NULL;
    }

    /* Store state in next available slot */
    seh_region_t *r = &g_seh.regions[g_seh.n_regions];
    r->region      = region;
    r->region_size = region_size;
    r->cm          = cm;
    r->page_size   = cm->config.page_size;

    /* Compute page_shift */
    uint32_t shift = 0, ps = r->page_size;
    while (ps > 1) { ps >>= 1; shift++; }
    r->page_shift = shift;

    /* Install VEH on first region only */
    if (g_seh.n_regions == 0) {
        g_seh.faults = 0;
        g_seh.hits   = 0;
        g_seh.veh_handle = AddVectoredExceptionHandler(1, seh_veh_handler);
        if (!g_seh.veh_handle) {
            fprintf(stderr, "[seh] AddVectoredExceptionHandler failed: err=%lu\n",
                    (unsigned long)GetLastError());
            VirtualFree(region, 0, MEM_RELEASE);
            memset(r, 0, sizeof(*r));
            return NULL;
        }
    }

    g_seh.n_regions++;

    /* Wire up eviction callback so decommit happens on cache eviction */
    cm->config.on_evict   = seh_evict_callback;
    cm->config.evict_ctx  = r;

    printf("[seh] Reserved region %d at %p (%.1f MB, page_size=%u)\n",
           g_seh.n_regions, region, region_size / (1024.0 * 1024.0), r->page_size);
    return region;
}

void seh_destroy(void) {
    if (g_seh.veh_handle) {
        RemoveVectoredExceptionHandler(g_seh.veh_handle);
        g_seh.veh_handle = NULL;
    }

    printf("[seh] Final stats: faults=%lld hits=%lld across %d region(s)\n",
           (long long)g_seh.faults, (long long)g_seh.hits, g_seh.n_regions);

    for (int i = 0; i < g_seh.n_regions; i++) {
        if (g_seh.regions[i].region) {
            VirtualFree(g_seh.regions[i].region, 0, MEM_RELEASE);
        }
    }

    memset(&g_seh, 0, sizeof(g_seh));
}

uint64_t seh_faults_handled(void) {
    return (uint64_t)g_seh.faults;
}

#endif /* _WIN32 */

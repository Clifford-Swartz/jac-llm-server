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
#include <string.h>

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

    /* Calculate page-aligned address and page ID */
    ULONG_PTR region_start = (ULONG_PTR)r->region;
    ULONG_PTR page_start = fault_addr & ~((ULONG_PTR)r->page_size - 1);
    uint64_t  page_id    = (page_start - region_start) >> r->page_shift;

    /* Commit the physical page (no-op if already committed) */
    void *committed = VirtualAlloc((void *)page_start, r->page_size,
                                   MEM_COMMIT, PAGE_READWRITE);
    if (!committed) {
        fprintf(stderr, "[seh] VirtualAlloc(MEM_COMMIT) failed at %p: err=%lu\n",
                (void *)page_start, (unsigned long)GetLastError());
        return EXCEPTION_CONTINUE_SEARCH;  /* Let it crash */
    }

    /* Access the cache engine — this loads from backing store on miss */
    access_type_t type = is_write ? ACCESS_WRITE : ACCESS_READ;
    cache_access(r->cm, page_id, type);

    /* Copy data from the DRAM cache buffer into the committed virtual page */
    void *cached = cache_get_page_ptr(r->cm, page_id);
    if (cached) {
        memcpy((void *)page_start, cached, r->page_size);
        _InterlockedIncrement64(&g_seh.hits);
    } else {
        /* Page was rejected by TinyLFU or evicted before we could copy.
         * We MUST still provide correct data — read directly from the
         * backing store. Without this, the committed page would contain
         * zeros and never fault again, corrupting model weights. */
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

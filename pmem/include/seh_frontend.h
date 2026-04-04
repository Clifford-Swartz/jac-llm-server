/*
 * seh_frontend.h — Windows SEH (Structured Exception Handling) frontend.
 *
 * Replaces userfaultfd on Windows.  Reserves a large virtual address region
 * with VirtualAlloc(MEM_RESERVE, PAGE_NOACCESS).  Access violations within
 * the region are caught by a Vectored Exception Handler that resolves the
 * fault through the cache engine + file backend — transparent to the caller.
 *
 * Usage:
 *   void *region = seh_create(cm, region_size, prefetch_pages);
 *   // use region[0..region_size-1] — page faults resolved automatically
 *   seh_destroy();
 */
#ifndef PMEM_SEH_FRONTEND_H
#define PMEM_SEH_FRONTEND_H

#ifdef _WIN32

#include <stdint.h>
#include "../cache.h"

/*
 * seh_create — reserve virtual region and install VEH fault handler.
 *
 * @cm             Cache manager (must have a DRAM buffer and file backend).
 * @region_size    Bytes to reserve (will be rounded up to page boundary).
 * @prefetch_pages Unused for now (prefetch handled by cache engine).
 *
 * Returns a pointer to the reserved region.  Any access within this region
 * will transparently resolve through the cache engine.  Returns NULL on error.
 */
void *seh_create(cache_manager_t *cm, uint64_t region_size, uint32_t prefetch_pages);

/*
 * seh_destroy — remove VEH handler and release the virtual region.
 */
void seh_destroy(void);

/*
 * seh_faults_handled — return total page faults resolved by the VEH handler.
 */
uint64_t seh_faults_handled(void);

/*
 * seh_evict_callback — eviction callback for tier_config_t.on_evict.
 * Decommits the virtual page so the next access re-faults.
 */
void seh_evict_callback(void *ctx, page_id_t page_id);

#endif /* _WIN32 */
#endif /* PMEM_SEH_FRONTEND_H */

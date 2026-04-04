/*
 * clockpro.h — CLOCK-Pro eviction policy.
 *
 * CLOCK-Pro (Jiang et al., USENIX 2005) is a scan-resistant page replacement
 * algorithm that uses hot/cold page classification without a frequency sketch.
 * Compared to LRU+TinyLFU:
 *   - No count-min sketch → less BRAM required on FPGA
 *   - Scan resistance via the test-period window (pages must earn hot status)
 *   - Similar hit rates to TinyLFU on Zipf workloads
 *
 * Three page states:
 *   hot      — proven frequently reused; never directly evicted
 *   cold     — recently loaded but unproven; eviction candidates
 *   test     — non-resident metadata; tracks recently evicted cold pages
 *              If a test page is re-accessed before expiry, it earns hot status.
 */
#ifndef PMEM_CLOCKPRO_H
#define PMEM_CLOCKPRO_H

#include <stdint.h>
#include <stdbool.h>
#include "../types.h"   /* page_id_t */

typedef struct clockpro clockpro_t;

/*
 * clockpro_create — allocate a CLOCK-Pro instance.
 *
 * @max_cached_pages  Cache capacity in pages (= hot + cold capacity).
 * @max_test_pages    Test window size (non-resident metadata).
 *                    Recommended: equal to max_cached_pages.
 * @max_hot_ratio     Fraction of cache reserved for hot pages (0.0–1.0).
 *                    Recommended: 0.5 (50%).
 */
clockpro_t *clockpro_create(uint64_t max_cached_pages, uint64_t max_test_pages,
                             double max_hot_ratio);

void clockpro_destroy(clockpro_t *cp);

/*
 * clockpro_access — notify CLOCK-Pro of a page access.
 *
 * @page    Page identifier being accessed.
 * @is_hit  True if the page is already resident in the DRAM cache.
 *
 * Returns true (always admit — CLOCK-Pro controls quality via eviction order).
 * Internal effects:
 *   hit on hot/cold → set reference bit
 *   miss on test    → promote to hot (page proved reuse); caller must load it
 *   miss on unknown → insert as cold resident
 */
bool clockpro_access(clockpro_t *cp, page_id_t page, bool is_hit);

/*
 * clockpro_evict — select the next eviction victim.
 *
 * Advances the cold hand until it finds an unreferenced cold page.
 * Referenced cold pages are promoted to hot first.
 * Returns the page_id to evict, or UINT64_MAX if no victim found.
 */
page_id_t clockpro_evict(clockpro_t *cp);

/*
 * clockpro_remove — explicitly remove a page from all CLOCK-Pro state.
 * Call when a page_bucket_t is freed (e.g., in cache_destroy).
 */
void clockpro_remove(clockpro_t *cp, page_id_t page);

#endif /* PMEM_CLOCKPRO_H */

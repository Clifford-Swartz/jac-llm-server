#ifndef PMEM_TIER_TINYLFU_H
#define PMEM_TIER_TINYLFU_H

#include "types.h"

#ifdef PMEM_THREAD_SAFE
#  include "include/platform.h"
#endif

typedef struct {
    uint8_t     *counters;      /* 4-bit counters packed into bytes */
    uint32_t    width;          /* counters per hash row */
    uint32_t    depth;          /* number of hash functions */
    uint64_t    total_increments;
    uint64_t    reset_threshold; /* halve counters when reached */
#ifdef PMEM_THREAD_SAFE
    pthread_spinlock_t lock;    /* protects counters + total_increments */
#endif
} tinylfu_t;

/* Create a TinyLFU sketch sized for num_pages total pages */
tinylfu_t *tinylfu_create(uint64_t num_pages);
void tinylfu_destroy(tinylfu_t *t);

/* Record an access to a page */
void tinylfu_increment(tinylfu_t *t, page_id_t page);

/* Estimate frequency of a page */
uint8_t tinylfu_estimate(tinylfu_t *t, page_id_t page);

/* Admission decision: should candidate replace victim? */
bool tinylfu_should_admit(tinylfu_t *t, page_id_t candidate, page_id_t victim);

/* Reset (halve) all counters to prevent saturation */
void tinylfu_reset(tinylfu_t *t);

#endif /* PMEM_TIER_TINYLFU_H */

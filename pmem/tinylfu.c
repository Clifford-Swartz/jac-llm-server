#include "tinylfu.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* Simple but effective hash mixing - different seeds per row */
static uint32_t hash_page(page_id_t page, uint32_t seed) {
    uint64_t h = page * 0x517cc1b727220a95ULL + seed * 0x6c62272e07bb0142ULL;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return (uint32_t)h;
}

/* Get 4-bit counter at index */
static uint8_t get_counter(tinylfu_t *t, uint32_t row, uint32_t col) {
    uint32_t idx = row * t->width + col;
    uint32_t byte_idx = idx >> 1;
    if (idx & 1)
        return (t->counters[byte_idx] >> 4) & 0x0F;
    else
        return t->counters[byte_idx] & 0x0F;
}

/* Set 4-bit counter at index */
static void set_counter(tinylfu_t *t, uint32_t row, uint32_t col, uint8_t val) {
    uint32_t idx = row * t->width + col;
    uint32_t byte_idx = idx >> 1;
    if (val > TINYLFU_COUNTER_MAX)
        val = TINYLFU_COUNTER_MAX;
    if (idx & 1)
        t->counters[byte_idx] = (t->counters[byte_idx] & 0x0F) | (val << 4);
    else
        t->counters[byte_idx] = (t->counters[byte_idx] & 0xF0) | val;
}

tinylfu_t *tinylfu_create(uint64_t num_pages) {
    tinylfu_t *t = calloc(1, sizeof(tinylfu_t));
    if (!t) return NULL;

    /* Width ~10x num_pages for low collision rate, rounded to power of 2 */
    uint64_t w = num_pages * 10;
    /* Clamp to reasonable size - at 268M pages (1TB/4K), this is ~2.5B entries */
    /* Use at most 256M entries per row to keep memory under ~512MB */
    if (w > 256 * 1024 * 1024)
        w = 256 * 1024 * 1024;
    /* Round down to power of 2 for fast modulo */
    t->width = 1;
    while (t->width < w && t->width < (1U << 28))
        t->width <<= 1;

    t->depth = TINYLFU_HASH_COUNT;

    /* 4-bit counters, 2 per byte */
    uint64_t total_counters = (uint64_t)t->depth * t->width;
    uint64_t bytes_needed = (total_counters + 1) / 2;
    t->counters = calloc(1, bytes_needed);
    if (!t->counters) {
        free(t);
        return NULL;
    }

    /* Reset threshold: when total increments reach this, halve all counters */
    t->reset_threshold = (uint64_t)t->width * 10;
    t->total_increments = 0;

#ifdef PMEM_THREAD_SAFE
    pthread_spin_init(&t->lock, PTHREAD_PROCESS_PRIVATE);
#endif

    printf("[TinyLFU] Created: width=%u, depth=%u, memory=%.1f MB\n",
           t->width, t->depth, bytes_needed / (1024.0 * 1024.0));
    return t;
}

void tinylfu_destroy(tinylfu_t *t) {
    if (t) {
#ifdef PMEM_THREAD_SAFE
        pthread_spin_destroy(&t->lock);
#endif
        free(t->counters);
        free(t);
    }
}

void tinylfu_increment(tinylfu_t *t, page_id_t page) {
#ifdef PMEM_THREAD_SAFE
    pthread_spin_lock(&t->lock);
#endif
    for (uint32_t row = 0; row < t->depth; row++) {
        uint32_t col = hash_page(page, row) & (t->width - 1);
        uint8_t val = get_counter(t, row, col);
        if (val < TINYLFU_COUNTER_MAX)
            set_counter(t, row, col, val + 1);
    }
    t->total_increments++;
    /* tinylfu_reset called with lock already held */
    if (t->total_increments >= t->reset_threshold)
        tinylfu_reset(t);
#ifdef PMEM_THREAD_SAFE
    pthread_spin_unlock(&t->lock);
#endif
}

uint8_t tinylfu_estimate(tinylfu_t *t, page_id_t page) {
    uint8_t min_val = TINYLFU_COUNTER_MAX;
    for (uint32_t row = 0; row < t->depth; row++) {
        uint32_t col = hash_page(page, row) & (t->width - 1);
        uint8_t val = get_counter(t, row, col);
        if (val < min_val)
            min_val = val;
    }
    return min_val;
}

bool tinylfu_should_admit(tinylfu_t *t, page_id_t candidate, page_id_t victim) {
    /* Hold lock for the duration so both estimates are consistent */
#ifdef PMEM_THREAD_SAFE
    pthread_spin_lock(&t->lock);
#endif
    uint8_t cand_freq = tinylfu_estimate(t, candidate);
    uint8_t vict_freq = tinylfu_estimate(t, victim);
#ifdef PMEM_THREAD_SAFE
    pthread_spin_unlock(&t->lock);
#endif
    return cand_freq > vict_freq;
}

void tinylfu_reset(tinylfu_t *t) {
    uint64_t total_counters = (uint64_t)t->depth * t->width;
    uint64_t bytes = (total_counters + 1) / 2;
    /* Halve all counters: shift each 4-bit nibble right by 1 */
    for (uint64_t i = 0; i < bytes; i++) {
        uint8_t b = t->counters[i];
        uint8_t lo = (b & 0x0F) >> 1;
        uint8_t hi = ((b >> 4) & 0x0F) >> 1;
        t->counters[i] = lo | (hi << 4);
    }
    t->total_increments = 0;
}

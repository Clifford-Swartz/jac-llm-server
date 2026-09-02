#include "cache.h"
#include "include/clockpro.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ============================================================
 * Hash table operations
 * ============================================================ */

static uint32_t hash_page_id(page_id_t id, uint32_t mask) {
    uint64_t h = id * 0x9e3779b97f4a7c15ULL;
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    return (uint32_t)h & mask;
}

static page_bucket_t *hash_lookup(cache_manager_t *cm, page_id_t id) {
    uint32_t idx = hash_page_id(id, cm->hash_mask);
    page_bucket_t *b = cm->hash_table[idx];
    while (b) {
        if (b->entry.id == id)
            return b;
        b = b->hash_next;
    }
    return NULL;
}

static void hash_insert(cache_manager_t *cm, page_bucket_t *bucket) {
    uint32_t idx = hash_page_id(bucket->entry.id, cm->hash_mask);
    bucket->hash_next = cm->hash_table[idx];
    cm->hash_table[idx] = bucket;
}

static void hash_remove(cache_manager_t *cm, page_bucket_t *bucket) {
    uint32_t idx = hash_page_id(bucket->entry.id, cm->hash_mask);
    page_bucket_t **pp = &cm->hash_table[idx];
    while (*pp) {
        if (*pp == bucket) {
            *pp = bucket->hash_next;
            bucket->hash_next = NULL;
            return;
        }
        pp = &(*pp)->hash_next;
    }
}

/* ============================================================
 * LRU list operations  (caller must hold lru_lock)
 * ============================================================ */

static void lru_remove(cache_manager_t *cm, page_bucket_t *b) {
    page_bucket_t *prev = b->entry.lru_prev;
    page_bucket_t *next = b->entry.lru_next;
    if (prev) prev->entry.lru_next = next;
    else      cm->lru_head = next;
    if (next) next->entry.lru_prev = prev;
    else      cm->lru_tail = prev;
    b->entry.lru_prev = NULL;
    b->entry.lru_next = NULL;
}

static void lru_push_front(cache_manager_t *cm, page_bucket_t *b) {
    b->entry.lru_prev = NULL;
    b->entry.lru_next = cm->lru_head;
    if (cm->lru_head)
        cm->lru_head->entry.lru_prev = b;
    cm->lru_head = b;
    if (!cm->lru_tail)
        cm->lru_tail = b;
}

/* ============================================================
 * Ghost cache — ring buffer + O(1) hash set  (caller holds lru_lock)
 * ============================================================ */

#define GHOST_EMPTY ((page_id_t)-1)

static uint32_t ghost_hash_slot(cache_manager_t *cm, page_id_t id) {
    return (uint32_t)(id * 0x9e3779b97f4a7c15ULL >> 32) & cm->ghost_hash_mask;
}

static bool ghost_contains(cache_manager_t *cm, page_id_t id) {
    uint32_t idx = ghost_hash_slot(cm, id);
    while (cm->ghost_hash[idx] != GHOST_EMPTY) {
        if (cm->ghost_hash[idx] == id)
            return true;
        idx = (idx + 1) & cm->ghost_hash_mask;
    }
    return false;
}

static void ghost_hash_insert(cache_manager_t *cm, page_id_t id) {
    uint32_t idx = ghost_hash_slot(cm, id);
    while (cm->ghost_hash[idx] != GHOST_EMPTY && cm->ghost_hash[idx] != id)
        idx = (idx + 1) & cm->ghost_hash_mask;
    cm->ghost_hash[idx] = id;
}

static void ghost_hash_remove(cache_manager_t *cm, page_id_t id) {
    uint32_t idx = ghost_hash_slot(cm, id);
    while (cm->ghost_hash[idx] != GHOST_EMPTY) {
        if (cm->ghost_hash[idx] == id) {
            cm->ghost_hash[idx] = GHOST_EMPTY;
            uint32_t j = (idx + 1) & cm->ghost_hash_mask;
            while (cm->ghost_hash[j] != GHOST_EMPTY) {
                page_id_t rid = cm->ghost_hash[j];
                cm->ghost_hash[j] = GHOST_EMPTY;
                ghost_hash_insert(cm, rid);
                j = (j + 1) & cm->ghost_hash_mask;
            }
            return;
        }
        idx = (idx + 1) & cm->ghost_hash_mask;
    }
}

static void ghost_add(cache_manager_t *cm, page_id_t id) {
    if (cm->ghost_count < cm->ghost_size) {
        uint32_t idx = (cm->ghost_head + cm->ghost_count) % cm->ghost_size;
        cm->ghost_buffer[idx] = id;
        cm->ghost_count++;
    } else {
        page_id_t evicted = cm->ghost_buffer[cm->ghost_head];
        ghost_hash_remove(cm, evicted);
        cm->ghost_buffer[cm->ghost_head] = id;
        cm->ghost_head = (cm->ghost_head + 1) % cm->ghost_size;
    }
    ghost_hash_insert(cm, id);
}

/* ============================================================
 * Region tracking (huge page promotion)
 * ============================================================ */

#define REGION_SHIFT    21  /* 2MB regions */
#define REGION_PAGES    (PAGE_2M / PAGE_4K)  /* 512 pages per region */

static uint64_t page_to_region(page_id_t page) {
    return page >> (REGION_SHIFT - 12);
}

static void region_record_access(cache_manager_t *cm, page_id_t page) {
    if (!cm->config.enable_huge_pages || !cm->regions)
        return;
    uint64_t region = page_to_region(page);
    if (region < cm->num_regions)
        STAT_INC(cm->regions[region].access_count);
}

static bool region_should_promote(cache_manager_t *cm, page_id_t page) {
    if (!cm->config.enable_huge_pages || !cm->regions)
        return false;
    uint64_t region = page_to_region(page);
    if (region >= cm->num_regions)
        return false;
    region_tracker_t *r = &cm->regions[region];
    return !r->promoted &&
           r->access_count >= cm->config.promotion_threshold * REGION_PAGES;
}

/* ============================================================
 * Prefetch engine  (caller must hold page_table_lock WRITE + lru_lock)
 * ============================================================ */

static void prefetch_detect(cache_manager_t *cm, page_id_t page) {
    if (!cm->config.enable_prefetch)
        return;

    prefetch_state_t *pf = &cm->prefetch;

    if (pf->last_page != 0) {
        int64_t stride = (int64_t)page - (int64_t)pf->last_page;

        if (stride == 1) {
            pf->sequential_count++;
        } else if (stride == pf->last_stride && stride != 0) {
            pf->sequential_count++;
        } else {
            pf->sequential_count = 0;
        }

        pf->last_stride = stride;
    }

    pf->last_last_page = pf->last_page;
    pf->last_page = page;
}

static uint32_t prefetch_get_targets(cache_manager_t *cm, page_id_t page,
                                      page_id_t *targets, uint32_t max_targets) {
    if (!cm->config.enable_prefetch)
        return 0;

    prefetch_state_t *pf = &cm->prefetch;
    uint32_t count = 0;

    if (pf->sequential_count < 3)
        return 0;

    int64_t stride = pf->last_stride;
    if (stride == 0)
        return 0;

    uint32_t depth = cm->config.prefetch_depth;
    if (depth > max_targets)
        depth = max_targets;

    uint64_t max_page = cm->config.total_size_bytes >> cm->config.page_shift;
    for (uint32_t i = 1; i <= depth; i++) {
        page_id_t target = (page_id_t)((int64_t)page + stride * (int64_t)i);
        if (target < max_page)
            targets[count++] = target;
    }

    STAT_ADD(cm->stats.prefetch_issued, count);
    return count;
}

/* Caller must hold page_table_lock WRITE + lru_lock */
static void prefetch_load(cache_manager_t *cm, page_id_t page) {
    page_bucket_t *b = hash_lookup(cm, page);
    if (b && b->entry.location == PAGE_LOC_DRAM)
        return;

    if (cm->cached_pages >= cm->max_cached_pages) {
        page_bucket_t *victim = cm->lru_tail;
        if (!victim) return;
        if (victim->entry.dirty) {
            if (cm->dram_buffer && cm->config.backend.write_page) {
                void *src = (uint8_t *)cm->dram_buffer +
                            (size_t)victim->entry.cache_slot * cm->config.page_size;
                cm->config.backend.write_page(cm->config.backend.ctx,
                                              victim->entry.nand_lba, src,
                                              cm->config.page_size);
            }
            if (cm->config.enable_log_writes)
                victim->entry.nand_lba = cm->log_write_pos;
            cm->log_write_pos += cm->config.page_size;
            STAT_INC(cm->stats.dirty_writebacks);
            victim->entry.dirty = false;
        }
        if (cm->dram_buffer) {
            cm->free_slots[cm->free_slot_top++] = victim->entry.cache_slot;
            victim->entry.cache_slot = CACHE_SLOT_NONE;
        }
        lru_remove(cm, victim);
        victim->entry.location = PAGE_LOC_NAND;
        cm->cached_pages--;
        STAT_INC(cm->stats.evictions);
        if (cm->config.on_evict)
            cm->config.on_evict(cm->config.evict_ctx, victim->entry.id);
        ghost_add(cm, victim->entry.id);
    }

    if (!b) {
        b = calloc(1, sizeof(page_bucket_t));
        if (!b) return;
        b->entry.id = page;
        b->entry.size_class = PAGE_SIZE_4K;
        hash_insert(cm, b);
    }

    if (cm->dram_buffer) {
        uint32_t slot = cm->free_slots[--cm->free_slot_top];
        b->entry.cache_slot = slot;
        b->entry.nand_lba   = page * cm->config.page_size;
        if (cm->config.backend.read_page) {
            void *dst = (uint8_t *)cm->dram_buffer +
                        (size_t)slot * cm->config.page_size;
            cm->config.backend.read_page(cm->config.backend.ctx,
                                         b->entry.nand_lba, dst,
                                         cm->config.page_size);
        }
    } else {
        b->entry.cache_slot = CACHE_SLOT_NONE;
    }

    b->entry.location = PAGE_LOC_DRAM;
    b->entry.access_count = 0;
    b->entry.residency_count = 0;
    b->entry.last_access_tick = cm->tick;
    b->entry.dirty = false;
    b->entry.prefetched = true;
    lru_push_front(cm, b);
    cm->cached_pages++;
}

/* jac-llm: public sibling of prefetch_load() that takes pre-fetched data.
 * Acquires the page_table + lru locks itself. Used by the SEH fault handler
 * after a bulk ReadFile to admit each page of the chunk without doing a
 * separate per-page backend read. Eviction happens normally so commit
 * charge stays bounded. */
void cache_admit_with_data(cache_manager_t *cm, page_id_t page, const void *src) {
    if (!cm || !src) return;

    PT_WRLOCK(cm);
    LRU_LOCK(cm);

    page_bucket_t *b = hash_lookup(cm, page);
    if (b && b->entry.location == PAGE_LOC_DRAM) {
        /* Already cached — refresh LRU position and update slot data
         * (cheap; data should already match unless caller has newer copy). */
        if (cm->dram_buffer && b->entry.cache_slot != CACHE_SLOT_NONE) {
            void *dst = (uint8_t *)cm->dram_buffer +
                        (size_t)b->entry.cache_slot * cm->config.page_size;
            memcpy(dst, src, cm->config.page_size);
        }
        lru_remove(cm, b);
        lru_push_front(cm, b);
        b->entry.last_access_tick = cm->tick;
        LRU_UNLOCK(cm);
        PT_WRUNLOCK(cm);
        return;
    }

    /* Evict if cache is full — same logic as prefetch_load() above. */
    if (cm->cached_pages >= cm->max_cached_pages) {
        page_bucket_t *victim = cm->lru_tail;
        if (!victim) {
            LRU_UNLOCK(cm);
            PT_WRUNLOCK(cm);
            return;
        }
        if (victim->entry.dirty) {
            if (cm->dram_buffer && cm->config.backend.write_page) {
                void *vsrc = (uint8_t *)cm->dram_buffer +
                             (size_t)victim->entry.cache_slot * cm->config.page_size;
                cm->config.backend.write_page(cm->config.backend.ctx,
                                              victim->entry.nand_lba, vsrc,
                                              cm->config.page_size);
            }
            if (cm->config.enable_log_writes)
                victim->entry.nand_lba = cm->log_write_pos;
            cm->log_write_pos += cm->config.page_size;
            STAT_INC(cm->stats.dirty_writebacks);
            victim->entry.dirty = false;
        }
        if (cm->dram_buffer) {
            cm->free_slots[cm->free_slot_top++] = victim->entry.cache_slot;
            victim->entry.cache_slot = CACHE_SLOT_NONE;
        }
        lru_remove(cm, victim);
        victim->entry.location = PAGE_LOC_NAND;
        cm->cached_pages--;
        STAT_INC(cm->stats.evictions);
        if (cm->config.on_evict)
            cm->config.on_evict(cm->config.evict_ctx, victim->entry.id);
        ghost_add(cm, victim->entry.id);
    }

    if (!b) {
        b = calloc(1, sizeof(page_bucket_t));
        if (!b) {
            LRU_UNLOCK(cm);
            PT_WRUNLOCK(cm);
            return;
        }
        b->entry.id = page;
        b->entry.size_class = PAGE_SIZE_4K;
        hash_insert(cm, b);
    }

    if (cm->dram_buffer) {
        uint32_t slot = cm->free_slots[--cm->free_slot_top];
        b->entry.cache_slot = slot;
        b->entry.nand_lba   = page * cm->config.page_size;
        void *dst = (uint8_t *)cm->dram_buffer +
                    (size_t)slot * cm->config.page_size;
        memcpy(dst, src, cm->config.page_size);
    } else {
        b->entry.cache_slot = CACHE_SLOT_NONE;
    }

    b->entry.location = PAGE_LOC_DRAM;
    b->entry.access_count = 0;
    b->entry.residency_count = 0;
    b->entry.last_access_tick = cm->tick;
    b->entry.dirty = false;
    b->entry.prefetched = true;
    lru_push_front(cm, b);
    cm->cached_pages++;

    LRU_UNLOCK(cm);
    PT_WRUNLOCK(cm);
}

/* ============================================================
 * Eviction  (caller must hold page_table_lock WRITE + lru_lock)
 * ============================================================ */

static page_bucket_t *find_eviction_victim(cache_manager_t *cm) {
    page_bucket_t *victim = cm->lru_tail;

    if (cm->config.enable_hysteresis) {
        uint32_t attempts = 0;
        while (victim && attempts < 16) {
            if (victim->entry.residency_count >= MIN_RESIDENCY_ACCESSES)
                break;
            victim = victim->entry.lru_prev;
            attempts++;
        }
        if (!victim)
            victim = cm->lru_tail;
    }

    return victim;
}

static uint64_t evict_page(cache_manager_t *cm, page_bucket_t *victim) {
    uint64_t latency = 0;

    if (victim->entry.dirty) {
        if (cm->dram_buffer && cm->config.backend.write_page) {
            void *src = (uint8_t *)cm->dram_buffer +
                        (size_t)victim->entry.cache_slot * cm->config.page_size;
            cm->config.backend.write_page(cm->config.backend.ctx,
                                          victim->entry.nand_lba, src,
                                          cm->config.page_size);
        }
        if (cm->config.enable_log_writes) {
            victim->entry.nand_lba = cm->log_write_pos;
            cm->log_write_pos += cm->config.page_size;
        }
        latency += cm->config.nand_latency_ns;
        STAT_INC(cm->stats.dirty_writebacks);
        STAT_INC(cm->stats.dirty_evictions);
        STAT_INC(cm->stats.nand_writes);
        victim->entry.dirty = false;
    } else {
        STAT_INC(cm->stats.clean_evictions);
    }

    if (cm->dram_buffer) {
        cm->free_slots[cm->free_slot_top++] = victim->entry.cache_slot;
        victim->entry.cache_slot = CACHE_SLOT_NONE;
    }

    if (cm->config.eviction_policy != EVICTION_CLOCKPRO)
        lru_remove(cm, victim);

    victim->entry.location = PAGE_LOC_NAND;
    cm->cached_pages--;
    STAT_INC(cm->stats.evictions);

    /* Notify frontend (e.g. SEH decommit) before ghost_add */
    if (cm->config.on_evict)
        cm->config.on_evict(cm->config.evict_ctx, victim->entry.id);

    ghost_add(cm, victim->entry.id);

    return latency;
}

/* ============================================================
 * Core access path helpers  (caller holds appropriate locks)
 * ============================================================ */

/* Called with page_table_lock (rd or wr) + lru_lock held */
static uint64_t handle_hit(cache_manager_t *cm, page_bucket_t *b, access_type_t type) {
    if (b->entry.prefetched) {
        STAT_INC(cm->stats.prefetch_hits);
        b->entry.prefetched = false;
    }

    if (cm->config.eviction_policy == EVICTION_CLOCKPRO && cm->clockpro)
        clockpro_access(cm->clockpro, b->entry.id, true);

    if (cm->config.eviction_policy != EVICTION_CLOCKPRO) {
        lru_remove(cm, b);
        lru_push_front(cm, b);
    }

    b->entry.access_count++;
    b->entry.residency_count++;
    b->entry.last_access_tick = cm->tick;

    if (type == ACCESS_WRITE)
        b->entry.dirty = true;

    STAT_INC(cm->stats.dram_hits);
    return cm->config.dram_latency_ns;
}

/* Called with page_table_lock WRITE + lru_lock held */
static uint64_t handle_miss(cache_manager_t *cm, page_id_t page, access_type_t type) {
    uint64_t latency = 0;

    page_bucket_t *b = hash_lookup(cm, page);

    page_bucket_t *victim = NULL;
    if (cm->cached_pages >= cm->max_cached_pages) {
        if (cm->config.eviction_policy == EVICTION_CLOCKPRO && cm->clockpro) {
            page_id_t evict_id = clockpro_evict(cm->clockpro);
            if (evict_id != UINT64_MAX)
                victim = hash_lookup(cm, evict_id);
        } else {
            victim = find_eviction_victim(cm);
        }
    }

    /* TinyLFU admission: tinylfu spinlock acquired inside tinylfu_should_admit.
     * Lock order: page_table(W) → lru_spinlock → tinylfu_spinlock ✓ */
    if (cm->config.eviction_policy == EVICTION_LRU_TINYLFU &&
        cm->config.enable_tinylfu && cm->tinylfu && victim) {
        if (!tinylfu_should_admit(cm->tinylfu, page, victim->entry.id)) {
            STAT_INC(cm->stats.admissions_rejected);
            STAT_INC(cm->stats.nand_misses);
            STAT_INC(cm->stats.nand_reads);
            return cm->config.nand_latency_ns;
        }
    }

    if (!b) {
        b = calloc(1, sizeof(page_bucket_t));
        if (!b) return cm->config.nand_latency_ns;
        b->entry.id = page;
        b->entry.location = PAGE_LOC_NAND;
        b->entry.size_class = PAGE_SIZE_4K;
        hash_insert(cm, b);
    }

    (void)ghost_contains(cm, page);

    if (victim)
        latency += evict_page(cm, victim);

    if (cm->dram_buffer) {
        uint32_t slot = cm->free_slots[--cm->free_slot_top];
        b->entry.cache_slot = slot;
        b->entry.nand_lba   = page * cm->config.page_size;
        if (cm->config.backend.read_page && type == ACCESS_READ) {
            void *dst = (uint8_t *)cm->dram_buffer +
                        (size_t)slot * cm->config.page_size;
            cm->config.backend.read_page(cm->config.backend.ctx,
                                         b->entry.nand_lba, dst,
                                         cm->config.page_size);
        }
    } else {
        b->entry.cache_slot = CACHE_SLOT_NONE;
    }

    latency += cm->config.nand_latency_ns;
    b->entry.location = PAGE_LOC_DRAM;
    b->entry.access_count = 1;
    b->entry.residency_count = 0;
    b->entry.last_access_tick = cm->tick;
    b->entry.dirty = (type == ACCESS_WRITE);
    b->entry.prefetched = false;

    if (cm->config.eviction_policy == EVICTION_CLOCKPRO && cm->clockpro)
        clockpro_access(cm->clockpro, page, false);
    else
        lru_push_front(cm, b);

    cm->cached_pages++;
    STAT_INC(cm->stats.nand_misses);
    STAT_INC(cm->stats.nand_reads);
    STAT_INC(cm->stats.migrations);
    STAT_INC(cm->stats.window_migrations);

    return latency;
}

/* ============================================================
 * Huge page promotion
 * ============================================================ */

static void handle_promotion(cache_manager_t *cm, page_id_t page) {
    uint64_t region = page_to_region(page);
    if (region >= cm->num_regions)
        return;
    cm->regions[region].promoted = true;
    STAT_INC(cm->stats.promotions);
}

/* ============================================================
 * Public API
 * ============================================================ */

cache_manager_t *cache_create(tier_config_t *config) {
    cache_manager_t *cm = calloc(1, sizeof(cache_manager_t));
    if (!cm) return NULL;

    cm->config = *config;
    cm->tick = 0;

    cm->max_cached_pages = config->cache_size_bytes / config->page_size;
    cm->cached_pages = 0;

    cm->hash_size = 1;
    while (cm->hash_size < cm->max_cached_pages * 4)
        cm->hash_size <<= 1;
    cm->hash_mask = cm->hash_size - 1;
    cm->hash_table = calloc(cm->hash_size, sizeof(page_bucket_t *));
    if (!cm->hash_table) { free(cm); return NULL; }

    cm->ghost_size = (uint32_t)(cm->max_cached_pages / 4);
    if (cm->ghost_size < 1024) cm->ghost_size = 1024;
    cm->ghost_buffer = calloc(cm->ghost_size, sizeof(page_id_t));
    cm->ghost_head = 0;
    cm->ghost_count = 0;

    cm->ghost_hash_size = 1;
    while (cm->ghost_hash_size < cm->ghost_size * 4)
        cm->ghost_hash_size <<= 1;
    cm->ghost_hash_mask = cm->ghost_hash_size - 1;
    cm->ghost_hash = malloc(cm->ghost_hash_size * sizeof(page_id_t));
    if (!cm->ghost_hash) { free(cm->ghost_buffer); free(cm->hash_table); free(cm); return NULL; }
    memset(cm->ghost_hash, 0xFF, cm->ghost_hash_size * sizeof(page_id_t));

    if (config->eviction_policy == EVICTION_LRU_TINYLFU && config->enable_tinylfu) {
        uint64_t total_pages = config->total_size_bytes / config->page_size;
        cm->tinylfu = tinylfu_create(total_pages);
    }

    if (config->eviction_policy == EVICTION_CLOCKPRO) {
        cm->clockpro = clockpro_create(cm->max_cached_pages, cm->max_cached_pages, 0.5);
        if (!cm->clockpro) {
            free(cm->ghost_hash); free(cm->ghost_buffer);
            free(cm->hash_table); free(cm);
            return NULL;
        }
    }

    if (config->enable_huge_pages) {
        cm->num_regions = config->total_size_bytes / PAGE_2M;
        if (cm->num_regions > 0)
            cm->regions = calloc(cm->num_regions, sizeof(region_tracker_t));
    }

    memset(&cm->prefetch, 0, sizeof(prefetch_state_t));
    cm->log_write_pos = 0;

    cm->dram_buffer = config->dram_buffer;
    if (cm->dram_buffer) {
        cm->free_slots = malloc(cm->max_cached_pages * sizeof(uint32_t));
        if (!cm->free_slots) {
            free(cm->ghost_hash); free(cm->ghost_buffer); free(cm->hash_table); free(cm);
            return NULL;
        }
        for (uint32_t i = 0; i < cm->max_cached_pages; i++)
            cm->free_slots[i] = i;
        cm->free_slot_top = (uint32_t)cm->max_cached_pages;
    }

#ifdef PMEM_THREAD_SAFE
    pthread_rwlock_init(&cm->page_table_lock, NULL);
    pthread_spin_init(&cm->lru_lock, PTHREAD_PROCESS_PRIVATE);
#endif

    printf("[Cache] Created: cache=%.1f MB (%lu pages), total=%.1f GB, "
           "ratio=%.2f%%\n",
           config->cache_size_bytes / (1024.0 * 1024.0),
           (unsigned long)cm->max_cached_pages,
           config->total_size_bytes / (1024.0 * 1024.0 * 1024.0),
           100.0 * cm->max_cached_pages /
               (config->total_size_bytes / config->page_size));
    const char *policy_name = (config->eviction_policy == EVICTION_CLOCKPRO) ? "CLOCK-Pro" :
                               (config->eviction_policy == EVICTION_LRU_ONLY) ? "LRU-only" :
                               "LRU+TinyLFU";
    printf("[Cache] Policy: %s | HugePages=%s Prefetch=%s "
           "LogWrites=%s Hysteresis=%s\n",
           policy_name,
           config->enable_huge_pages ? "ON" : "OFF",
           config->enable_prefetch ? "ON" : "OFF",
           config->enable_log_writes ? "ON" : "OFF",
           config->enable_hysteresis ? "ON" : "OFF");

    return cm;
}

void cache_destroy(cache_manager_t *cm) {
    if (!cm) return;

#ifdef PMEM_THREAD_SAFE
    pthread_rwlock_destroy(&cm->page_table_lock);
    pthread_spin_destroy(&cm->lru_lock);
#endif

    for (uint32_t i = 0; i < cm->hash_size; i++) {
        page_bucket_t *b = cm->hash_table[i];
        while (b) {
            page_bucket_t *next = b->hash_next;
            free(b);
            b = next;
        }
    }
    free(cm->hash_table);
    free(cm->ghost_buffer);
    free(cm->ghost_hash);
    free(cm->regions);
    free(cm->free_slots);
    tinylfu_destroy(cm->tinylfu);
    clockpro_destroy(cm->clockpro);
    free(cm);
}

uint64_t cache_access(cache_manager_t *cm, page_id_t page, access_type_t type) {
    uint64_t latency = 0;
    STAT_INC(cm->tick);
    STAT_INC(cm->stats.total_accesses);
    STAT_INC(cm->stats.window_accesses);

    if (type == ACCESS_WRITE)
        STAT_INC(cm->stats.host_writes);

    /* TinyLFU increment has its own spinlock; called before page_table lock
     * so it doesn't participate in the page_table → lru → tinylfu ordering issue */
    if (cm->config.eviction_policy == EVICTION_LRU_TINYLFU && cm->tinylfu)
        tinylfu_increment(cm->tinylfu, page);

    region_record_access(cm, page);

    /* ---- Fast hit path: acquire page_table READ lock ---- */
    PT_RDLOCK(cm);
    page_bucket_t *b = hash_lookup(cm, page);
    bool is_dram_hit = (b != NULL && b->entry.location == PAGE_LOC_DRAM);

    if (is_dram_hit) {
        /* LRU mutation needs spinlock (order: rd_lock → lru_lock ✓) */
        LRU_LOCK(cm);
        latency = handle_hit(cm, b, type);
        LRU_UNLOCK(cm);
        PT_RDUNLOCK(cm);
    } else {
        PT_RDUNLOCK(cm);

        /* ---- Miss path: upgrade to WRITE lock ---- */
        PT_WRLOCK(cm);
        /* Re-check: another thread may have loaded the page between locks */
        b = hash_lookup(cm, page);
        is_dram_hit = (b != NULL && b->entry.location == PAGE_LOC_DRAM);

        LRU_LOCK(cm);
        if (is_dram_hit)
            latency = handle_hit(cm, b, type);
        else
            latency = handle_miss(cm, page, type);
        LRU_UNLOCK(cm);

        PT_WRUNLOCK(cm);
    }

    /* Prefetch: modifies cache state — needs write lock + lru lock */
    PT_WRLOCK(cm);
    LRU_LOCK(cm);
    prefetch_detect(cm, page);
    page_id_t prefetch_targets[64];
    uint32_t n_prefetch = prefetch_get_targets(cm, page, prefetch_targets, 64);
    for (uint32_t i = 0; i < n_prefetch; i++)
        prefetch_load(cm, prefetch_targets[i]);
    LRU_UNLOCK(cm);
    PT_WRUNLOCK(cm);

    /* Huge page promotion check */
    if (region_should_promote(cm, page)) {
        PT_WRLOCK(cm);
        handle_promotion(cm, page);
        PT_WRUNLOCK(cm);
    }

    /* Rolling window stats — approximate under concurrency (monitoring only) */
    if (cm->stats.window_accesses >= 100000) {
        double wr = (double)cm->stats.window_migrations / cm->stats.window_accesses;
        if (wr > cm->stats.peak_window_migration_ratio)
            cm->stats.peak_window_migration_ratio = wr;
        cm->stats.window_accesses = 0;
        cm->stats.window_migrations = 0;
    }

    STAT_ADD(cm->stats.total_latency_ns, latency);

#ifdef PMEM_THREAD_SAFE
    /* CAS loop for max_latency_ns — avoids a lock for a single gauge value */
#ifdef _WIN32
    {
        long long old_max = _InterlockedOr64((volatile long long*)&cm->stats.max_latency_ns, 0);
        while ((uint64_t)latency > (uint64_t)old_max) {
            long long prev = InterlockedCompareExchange64(
                (volatile long long*)&cm->stats.max_latency_ns,
                (long long)latency, old_max);
            if (prev == old_max) break;
            old_max = prev;
        }
    }
#else
    {
        uint64_t old_max = __atomic_load_n(&cm->stats.max_latency_ns, __ATOMIC_RELAXED);
        while (latency > old_max) {
            if (__atomic_compare_exchange_n(&cm->stats.max_latency_ns, &old_max, latency,
                                            1 /* weak */, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                break;
        }
    }
#endif
#else
    if (latency > cm->stats.max_latency_ns)
        cm->stats.max_latency_ns = latency;
#endif

    return latency;
}

void cache_reset_stats(cache_manager_t *cm) {
    memset(&cm->stats, 0, sizeof(tier_stats_t));
}

void *cache_get_page_ptr(cache_manager_t *cm, page_id_t page) {
    if (!cm->dram_buffer)
        return NULL;
    page_bucket_t *b = hash_lookup(cm, page);
    if (!b || b->entry.location != PAGE_LOC_DRAM || b->entry.cache_slot == CACHE_SLOT_NONE)
        return NULL;
    return (uint8_t *)cm->dram_buffer + (size_t)b->entry.cache_slot * cm->config.page_size;
}

tier_stats_t *cache_get_stats(cache_manager_t *cm) {
    return &cm->stats;
}

void cache_print_stats(cache_manager_t *cm) {
    tier_stats_t *s = &cm->stats;
    double hit_rate = s->total_accesses > 0 ?
        100.0 * s->dram_hits / s->total_accesses : 0;
    double avg_latency = s->total_accesses > 0 ?
        (double)s->total_latency_ns / s->total_accesses : 0;
    double migration_ratio = s->total_accesses > 0 ?
        (double)s->migrations / s->total_accesses : 0;
    double peak_ratio = s->peak_window_migration_ratio;

    printf("\n");
    printf("╔══════════════════════════════════════════════════╗\n");
    printf("║          PMEM-TIER SIMULATION RESULTS           ║\n");
    printf("╠══════════════════════════════════════════════════╣\n");
    printf("║  Total accesses:     %12lu               ║\n", (unsigned long)s->total_accesses);
    printf("║  DRAM hits:          %12lu               ║\n", (unsigned long)s->dram_hits);
    printf("║  NAND misses:        %12lu               ║\n", (unsigned long)s->nand_misses);
    printf("║                                                  ║\n");
    printf("║  Hit rate:              %7.2f%%                ║\n", hit_rate);
    printf("║  Avg latency:         %8.1f ns               ║\n", avg_latency);
    printf("║  Max latency:         %8lu ns               ║\n", (unsigned long)s->max_latency_ns);
    printf("║                                                  ║\n");
    printf("║  Evictions:          %12lu               ║\n", (unsigned long)s->evictions);
    printf("║  Dirty writebacks:   %12lu               ║\n", (unsigned long)s->dirty_writebacks);
    printf("║  TinyLFU rejections: %12lu               ║\n", (unsigned long)s->admissions_rejected);
    printf("║  Migrations:         %12lu               ║\n", (unsigned long)s->migrations);
    printf("║  Migration ratio:       %7.2f%%                ║\n", migration_ratio * 100);
    printf("║  Peak window ratio:     %7.2f%%                ║\n", peak_ratio * 100);
    printf("║  Promotions:         %12lu               ║\n", (unsigned long)s->promotions);
    printf("║  Prefetches issued:  %12lu               ║\n", (unsigned long)s->prefetch_issued);
    printf("║  Prefetch hits:      %12lu               ║\n", (unsigned long)s->prefetch_hits);
    printf("║                                                  ║\n");

    double assess = peak_ratio > migration_ratio ? peak_ratio : migration_ratio;
    if (assess > MIGRATION_RATIO_CRIT)
        printf("║  \xe2\x9a\xa0\xef\xb8\x8f  THRASHING DETECTED (ratio > 20%%)          \xe2\x95\x91\n");
    else if (assess > MIGRATION_RATIO_WARN)
        printf("║  \xe2\x9a\xa1 Elevated migration (ratio > 5%%)             \xe2\x95\x91\n");
    else
        printf("║  \xe2\x9c\x93  Migration ratio healthy                     \xe2\x95\x91\n");

    double nand_writes_per_access = s->total_accesses > 0 ?
        (double)s->dirty_writebacks / s->total_accesses : 0;
    double writes_per_day = nand_writes_per_access * 100000 * 86400;
    double write_bytes_per_day = writes_per_day * cm->config.page_size;
    double dwpd = write_bytes_per_day / (1024.0 * 1024 * 1024 * 1024);
    printf("║  Est. NAND writes/day: %7.1f GB               ║\n",
           write_bytes_per_day / (1024.0 * 1024 * 1024));
    printf("║  Est. DWPD (1TB SSD):   %6.2f                  ║\n", dwpd);

    printf("║                                                  ║\n");
    printf("║  ── Write Amplification ──────────────────────  ║\n");
    printf("║  Host writes:        %12lu               ║\n", (unsigned long)s->host_writes);
    printf("║  NAND writes:        %12lu               ║\n", (unsigned long)s->nand_writes);
    double write_amp = (s->host_writes > 0) ?
        (double)s->nand_writes / s->host_writes : 0.0;
    printf("║  Write amplification:   %7.2fx               ║\n", write_amp);
    printf("║  Dirty evictions:    %12lu               ║\n", (unsigned long)s->dirty_evictions);
    printf("║  Clean evictions:    %12lu               ║\n", (unsigned long)s->clean_evictions);
    double dirty_pct = (s->evictions > 0) ?
        100.0 * s->dirty_evictions / s->evictions : 0.0;
    printf("║  Dirty evict ratio:     %7.2f%%               ║\n", dirty_pct);

    printf("╚══════════════════════════════════════════════════╝\n");
}

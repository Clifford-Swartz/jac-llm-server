/*
 * clockpro.c — CLOCK-Pro eviction policy implementation.
 *
 * Data structures:
 *   - Hash table (open-chaining) for O(1) page → node lookup
 *   - Three intrusive doubly-linked lists (hot, cold, test)
 *     Each list is ordered oldest→newest (head = oldest, tail = newest)
 *
 * Memory: ~50 bytes per tracked page.  For a 512MB / 4KB cache:
 *   131K resident + 131K test = 262K nodes × 50B ≈ 13 MB.
 */
#include "../include/clockpro.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ---- node flags ---------------------------------------------------------- */
#define CP_HOT       0x01   /* page is hot (proven reuse) */
#define CP_RESIDENT  0x02   /* page is in DRAM cache */
#define CP_REF       0x04   /* reference bit set since last hand pass */

typedef struct cp_node {
    page_id_t        id;
    uint8_t          flags;
    struct cp_node  *hash_next;   /* hash chain */
    struct cp_node  *prev;        /* list prev (older) */
    struct cp_node  *next;        /* list next (newer) */
} cp_node_t;

struct clockpro {
    /* Hash table */
    cp_node_t  **hash_table;
    uint32_t    hash_size;
    uint32_t    hash_mask;

    /* Three ordered lists (head = oldest, tail = newest) */
    cp_node_t  *hot_head,  *hot_tail;
    cp_node_t  *cold_head, *cold_tail;
    cp_node_t  *test_head, *test_tail;

    uint32_t    n_hot;
    uint32_t    n_cold;
    uint32_t    n_test;
    uint32_t    max_hot;       /* cap on hot pages */
    uint32_t    max_resident;  /* hot + cold cap */
    uint32_t    max_test;      /* test window size */
};

/* ---- hash table ---------------------------------------------------------- */

static uint32_t cp_hash(page_id_t id, uint32_t mask) {
    uint64_t h = id * 0x9e3779b97f4a7c15ULL;
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    return (uint32_t)h & mask;
}

static cp_node_t *cp_hash_lookup(clockpro_t *cp, page_id_t id) {
    uint32_t idx = cp_hash(id, cp->hash_mask);
    cp_node_t *n = cp->hash_table[idx];
    while (n) {
        if (n->id == id) return n;
        n = n->hash_next;
    }
    return NULL;
}

static void cp_hash_insert(clockpro_t *cp, cp_node_t *node) {
    uint32_t idx = cp_hash(node->id, cp->hash_mask);
    node->hash_next = cp->hash_table[idx];
    cp->hash_table[idx] = node;
}

static void cp_hash_remove(clockpro_t *cp, cp_node_t *node) {
    uint32_t idx = cp_hash(node->id, cp->hash_mask);
    cp_node_t **pp = &cp->hash_table[idx];
    while (*pp) {
        if (*pp == node) { *pp = node->hash_next; node->hash_next = NULL; return; }
        pp = &(*pp)->hash_next;
    }
}

/* ---- intrusive list helpers --------------------------------------------- */

static void list_push_tail(cp_node_t **head, cp_node_t **tail, cp_node_t *n) {
    n->prev = *tail;
    n->next = NULL;
    if (*tail) (*tail)->next = n;
    else       *head = n;
    *tail = n;
}

static void list_remove(cp_node_t **head, cp_node_t **tail, cp_node_t *n) {
    if (n->prev) n->prev->next = n->next;
    else         *head = n->next;
    if (n->next) n->next->prev = n->prev;
    else         *tail = n->prev;
    n->prev = n->next = NULL;
}

static cp_node_t *list_pop_head(cp_node_t **head, cp_node_t **tail) {
    cp_node_t *n = *head;
    if (!n) return NULL;
    *head = n->next;
    if (*head) (*head)->prev = NULL;
    else       *tail = NULL;
    n->prev = n->next = NULL;
    return n;
}

/* ---- hot balance --------------------------------------------------------- */

/* If n_hot exceeds max_hot, demote the oldest hot page to cold. */
static void cp_balance_hot(clockpro_t *cp) {
    while (cp->n_hot > cp->max_hot && cp->hot_head) {
        cp_node_t *oldest = list_pop_head(&cp->hot_head, &cp->hot_tail);
        oldest->flags &= (uint8_t)~(CP_HOT | CP_REF);  /* cold, ref=0 */
        list_push_tail(&cp->cold_head, &cp->cold_tail, oldest);
        cp->n_hot--;
        cp->n_cold++;
    }
}

/* Expire oldest test entry to keep test list bounded. */
static void cp_expire_test(clockpro_t *cp) {
    if (cp->n_test <= cp->max_test) return;
    cp_node_t *old = list_pop_head(&cp->test_head, &cp->test_tail);
    if (!old) return;
    cp_hash_remove(cp, old);
    free(old);
    cp->n_test--;
}

/* ---- public API ---------------------------------------------------------- */

clockpro_t *clockpro_create(uint64_t max_cached_pages, uint64_t max_test_pages,
                             double max_hot_ratio) {
    clockpro_t *cp = calloc(1, sizeof(*cp));
    if (!cp) return NULL;

    cp->max_resident = (uint32_t)max_cached_pages;
    cp->max_test     = (uint32_t)max_test_pages;
    cp->max_hot      = (uint32_t)(max_cached_pages * max_hot_ratio);
    if (cp->max_hot < 1) cp->max_hot = 1;

    /* Hash table: 4× resident+test for low load factor */
    uint64_t ht_capacity = (max_cached_pages + max_test_pages) * 4;
    cp->hash_size = 1;
    while ((uint64_t)cp->hash_size < ht_capacity)
        cp->hash_size <<= 1;
    cp->hash_mask  = cp->hash_size - 1;
    cp->hash_table = calloc(cp->hash_size, sizeof(cp_node_t *));
    if (!cp->hash_table) { free(cp); return NULL; }

    return cp;
}

void clockpro_destroy(clockpro_t *cp) {
    if (!cp) return;
    /* Free all nodes from all three lists */
    cp_node_t *lists[6][2] = {
        {cp->hot_head,  cp->hot_tail},
        {cp->cold_head, cp->cold_tail},
        {cp->test_head, cp->test_tail},
    };
    (void)lists; /* iterate directly */
    cp_node_t *n;
    n = cp->hot_head;  while (n) { cp_node_t *nx = n->next; free(n); n = nx; }
    n = cp->cold_head; while (n) { cp_node_t *nx = n->next; free(n); n = nx; }
    n = cp->test_head; while (n) { cp_node_t *nx = n->next; free(n); n = nx; }
    free(cp->hash_table);
    free(cp);
}

bool clockpro_access(clockpro_t *cp, page_id_t page, bool is_hit) {
    cp_node_t *node = cp_hash_lookup(cp, page);

    if (is_hit) {
        /* Resident page re-accessed: set reference bit */
        if (node && (node->flags & CP_RESIDENT))
            node->flags |= CP_REF;
        return true;
    }

    /* Miss */
    if (node && !(node->flags & CP_RESIDENT)) {
        /* Test hit: page was recently evicted and just proved reuse → hot */
        list_remove(&cp->test_head, &cp->test_tail, node);
        cp->n_test--;

        node->flags |= CP_RESIDENT | CP_HOT;
        node->flags &= (uint8_t)~CP_REF;
        list_push_tail(&cp->hot_head, &cp->hot_tail, node);
        cp->n_hot++;
        cp_balance_hot(cp);
    } else if (!node) {
        /* Completely new page: insert as cold resident */
        node = calloc(1, sizeof(cp_node_t));
        if (!node) return true;
        node->id    = page;
        node->flags = CP_RESIDENT;   /* cold, ref=0 */
        cp_hash_insert(cp, node);
        list_push_tail(&cp->cold_head, &cp->cold_tail, node);
        cp->n_cold++;
    }
    /* else: residency mismatch during cleanup — ignore */

    return true;  /* CLOCK-Pro always admits */
}

page_id_t clockpro_evict(clockpro_t *cp) {
    /* Advance the cold hand until we find an unreferenced cold page */
    while (cp->cold_head) {
        cp_node_t *cold = cp->cold_head;

        if (cold->flags & CP_REF) {
            /* Referenced cold page: earned hot status */
            list_pop_head(&cp->cold_head, &cp->cold_tail);
            cp->n_cold--;
            cold->flags |= CP_HOT;
            cold->flags &= (uint8_t)~CP_REF;
            list_push_tail(&cp->hot_head, &cp->hot_tail, cold);
            cp->n_hot++;
            cp_balance_hot(cp);
            /* Try next cold page */
        } else {
            /* Unreferenced cold page: evict it */
            page_id_t victim_id = cold->id;
            list_pop_head(&cp->cold_head, &cp->cold_tail);
            cp->n_cold--;

            /* Convert to test entry (non-resident metadata) */
            cold->flags &= (uint8_t)~(CP_RESIDENT | CP_REF | CP_HOT);
            list_push_tail(&cp->test_head, &cp->test_tail, cold);
            cp->n_test++;
            cp_expire_test(cp);   /* drop oldest test entry if window exceeded */

            return victim_id;
        }
    }

    /* No cold pages at all (degenerate: all hot). Demote oldest hot → cold
       and recurse once so the newly cold page gets evicted next call. */
    if (cp->hot_head) {
        cp_node_t *oldest_hot = list_pop_head(&cp->hot_head, &cp->hot_tail);
        cp->n_hot--;
        oldest_hot->flags &= (uint8_t)~(CP_HOT | CP_REF);
        list_push_tail(&cp->cold_head, &cp->cold_tail, oldest_hot);
        cp->n_cold++;
        return clockpro_evict(cp);  /* now cold_head exists */
    }

    return UINT64_MAX;  /* empty cache */
}

void clockpro_remove(clockpro_t *cp, page_id_t page) {
    cp_node_t *node = cp_hash_lookup(cp, page);
    if (!node) return;

    cp_hash_remove(cp, node);

    if (node->flags & CP_RESIDENT) {
        if (node->flags & CP_HOT) {
            list_remove(&cp->hot_head, &cp->hot_tail, node);
            cp->n_hot--;
        } else {
            list_remove(&cp->cold_head, &cp->cold_tail, node);
            cp->n_cold--;
        }
    } else {
        list_remove(&cp->test_head, &cp->test_tail, node);
        cp->n_test--;
    }
    free(node);
}

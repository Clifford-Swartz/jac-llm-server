/**
 * tq_backend.c — TurboQuant-compressed backend wrapper.
 *
 * Intercepts page reads and writes, adding transparent compression.
 * The inner backend stores compressed data; the cache manager sees
 * uncompressed pages.
 *
 * Write path: uncompressed page → TQ compress → inner.write_page(compressed)
 * Read path:  inner.read_page(compressed) → TQ decompress → uncompressed page
 *
 * Note: the compressed page may be smaller than page_size. We store the
 * compressed data at the same offset (1:1 mapping), padded to page_size.
 * This wastes some NAND space but keeps the addressing simple. For
 * production, a log-structured write path with variable-size entries
 * would be more efficient.
 */

#include "tq_backend.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

struct tq_backend {
    backend_ops_t   inner;      /* the real backend */
    tq_tier_t       tier;       /* compression context */
    int             page_size;  /* uncompressed page size */

    /* Scratch buffers for compress/decompress (avoid malloc in hot path) */
    void           *compress_buf;
    void           *decompress_buf;

    /* Stats */
    uint64_t        reads;
    uint64_t        writes;
    uint64_t        bytes_read_compressed;
    uint64_t        bytes_written_compressed;
};

/* ── Wrapped callbacks ────────────────────────────────────────────────── */

/**
 * Compressed read: read from inner backend, decompress, return full page.
 */
static int tq_read_page(void *ctx, uint64_t offset, void *buf, uint32_t len) {
    tq_backend_t *tqb = (tq_backend_t *)ctx;

    /* Read compressed data from inner backend */
    int rc = tqb->inner.read_page(tqb->inner.ctx, offset,
                                   tqb->compress_buf, len);
    if (rc != 0) return rc;

    /* Check if this page has a TQ header (first 4 bytes are n_vectors + bits) */
    uint16_t n_vectors = *(uint16_t *)tqb->compress_buf;
    uint8_t bits = ((uint8_t *)tqb->compress_buf)[2];

    if (n_vectors > 0 && n_vectors <= 256 && (bits == 3 || bits == 4)) {
        /* Looks like a compressed page — decompress */
        int decomp = tq_tier_decompress_page(&tqb->tier, tqb->compress_buf, len,
                                              buf, len, true, true);
        if (decomp > 0) {
            /* Pad remainder with zeros if decompressed is smaller than page */
            if ((uint32_t)decomp < len) {
                memset((uint8_t *)buf + decomp, 0, len - decomp);
            }
            tqb->reads++;
            tqb->bytes_read_compressed += len;
            return 0;
        }
        /* Decompress failed — fall through to raw copy */
    }

    /* Not compressed (model weight data, not KV cache) — pass through */
    memcpy(buf, tqb->compress_buf, len);
    tqb->reads++;
    return 0;
}

/**
 * Compressed write: compress page, write to inner backend.
 */
static int tq_write_page(void *ctx, uint64_t offset, const void *buf, uint32_t len) {
    tq_backend_t *tqb = (tq_backend_t *)ctx;

    /* Try to compress the page */
    int comp_size = tq_tier_compress_page(&tqb->tier, buf, len,
                                           tqb->compress_buf, len,
                                           true, true); /* FP16, NAND tier */

    if (comp_size > 0 && (uint32_t)comp_size < len) {
        /* Compression succeeded — pad to page_size and write */
        if ((uint32_t)comp_size < len) {
            memset((uint8_t *)tqb->compress_buf + comp_size, 0, len - comp_size);
        }
        int rc = tqb->inner.write_page(tqb->inner.ctx, offset,
                                        tqb->compress_buf, len);
        tqb->writes++;
        tqb->bytes_written_compressed += comp_size;
        return rc;
    }

    /* Compression didn't help (or failed) — write raw */
    tqb->writes++;
    tqb->bytes_written_compressed += len;
    return tqb->inner.write_page(tqb->inner.ctx, offset, buf, len);
}

/* ── Public API ───────────────────────────────────────────────────────── */

tq_backend_t *tq_backend_create(const backend_ops_t *inner,
                                 const tq_tier_config_t *config,
                                 int page_size) {
    tq_backend_t *tqb = (tq_backend_t *)calloc(1, sizeof(tq_backend_t));
    if (!tqb) return NULL;

    tqb->inner = *inner;
    tqb->page_size = page_size;

    if (tq_tier_init(&tqb->tier, config, page_size) != 0) {
        free(tqb);
        return NULL;
    }

    /* Allocate scratch buffers */
    tqb->compress_buf = malloc(page_size);
    tqb->decompress_buf = malloc(page_size);
    if (!tqb->compress_buf || !tqb->decompress_buf) {
        free(tqb->compress_buf);
        free(tqb->decompress_buf);
        free(tqb);
        return NULL;
    }

    fprintf(stderr, "[tq_backend] TurboQuant backend wrapper initialized "
            "(page=%d, DRAM=%d-bit, NAND=%d-bit)\n",
            page_size, config->dram_bits, config->nand_bits);

    return tqb;
}

backend_ops_t tq_backend_ops(tq_backend_t *tqb) {
    return (backend_ops_t){
        .ctx = tqb,
        .read_page = tq_read_page,
        .write_page = tq_write_page,
    };
}

void tq_backend_print_stats(const tq_backend_t *tqb) {
    fprintf(stderr, "[tq_backend] Stats:\n");
    fprintf(stderr, "  Reads:  %llu\n", (unsigned long long)tqb->reads);
    fprintf(stderr, "  Writes: %llu\n", (unsigned long long)tqb->writes);
    if (tqb->writes > 0) {
        double avg_compressed = (double)tqb->bytes_written_compressed / tqb->writes;
        fprintf(stderr, "  Avg compressed write: %.0f bytes (%.1fx reduction)\n",
                avg_compressed, tqb->page_size / avg_compressed);
    }
    tq_tier_print_stats(&tqb->tier);
}

void tq_backend_destroy(tq_backend_t *tqb) {
    if (!tqb) return;
    tq_tier_destroy(&tqb->tier);
    free(tqb->compress_buf);
    free(tqb->decompress_buf);
    free(tqb);
}

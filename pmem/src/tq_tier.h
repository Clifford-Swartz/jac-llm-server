/**
 * tq_tier.h — TurboQuant-aware page compression for pmem-tier.
 *
 * Sits between the cache engine and the backing store (file_backend).
 * Compresses KV cache pages before write, decompresses on read.
 *
 * Option A architecture: all pages stored compressed in both DRAM and NAND.
 * The inference engine sees uncompressed data; compression is transparent.
 *
 * Integration:
 *   1. Wrap file_backend_ops with tq_tier_ops
 *   2. Reads: backend_read → decompress → return to cache
 *   3. Writes: compress → backend_write
 *   4. DRAM cache stores compressed pages (5x more entries)
 */

#ifndef TQ_TIER_H
#define TQ_TIER_H

#include "turboquant.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Configuration ────────────────────────────────────────────────────── */

typedef struct {
    int      bits;          /* 3 or 4 (compression level) */
    int      head_dim;      /* vector dimension (typically 128) */
    uint64_t seed;          /* rotation matrix seed (for reproducibility) */
    bool     compress_dram; /* true = compress in DRAM tier too (Option A) */
    int      dram_bits;     /* if different from NAND bits (tiered: 4-bit DRAM, 3-bit NAND) */
    int      nand_bits;     /* NAND tier bit-width */
} tq_tier_config_t;

/* Default config: 4-bit everywhere */
#define TQ_TIER_CONFIG_DEFAULT { \
    .bits = 4, \
    .head_dim = 128, \
    .seed = 42, \
    .compress_dram = true, \
    .dram_bits = 4, \
    .nand_bits = 3, \
}

/* ── Page compression/decompression ───────────────────────────────────── */

typedef struct {
    tq_ctx_t ctx_dram;      /* context for DRAM tier (4-bit) */
    tq_ctx_t ctx_nand;      /* context for NAND tier (3-bit) */
    int      head_dim;
    int      page_size;     /* original page size (4KB) */
    int      vectors_per_page;  /* how many KV vectors fit in one page */

    /* Compression stats */
    uint64_t pages_compressed;
    uint64_t pages_decompressed;
    uint64_t bytes_saved;
} tq_tier_t;

/**
 * Initialize the TurboQuant tier.
 *
 * @param tier      Tier state to initialize
 * @param config    Configuration
 * @param page_size Page size in bytes (typically 4096 or 16384)
 * @return          0 on success
 */
int tq_tier_init(tq_tier_t *tier, const tq_tier_config_t *config, int page_size);

/**
 * Compress a page of KV cache vectors for storage.
 *
 * @param tier          Initialized tier
 * @param src           Uncompressed page (FP16 or FP32 KV vectors)
 * @param src_size      Size of source page in bytes
 * @param dst           Output buffer for compressed data
 * @param dst_capacity  Capacity of output buffer
 * @param is_fp16       true if source is FP16, false if FP32
 * @param for_nand      true = use NAND compression (3-bit), false = DRAM (4-bit)
 * @return              Compressed size in bytes, or -1 on error
 */
int tq_tier_compress_page(tq_tier_t *tier, const void *src, int src_size,
                          void *dst, int dst_capacity, bool is_fp16, bool for_nand);

/**
 * Decompress a page back to original format.
 *
 * @param tier          Initialized tier
 * @param src           Compressed page data
 * @param src_size      Size of compressed data
 * @param dst           Output buffer for decompressed vectors
 * @param dst_capacity  Capacity of output buffer
 * @param to_fp16       true = output FP16, false = FP32
 * @param from_nand     true = NAND compression (3-bit), false = DRAM (4-bit)
 * @return              Decompressed size in bytes, or -1 on error
 */
int tq_tier_decompress_page(tq_tier_t *tier, const void *src, int src_size,
                            void *dst, int dst_capacity, bool to_fp16, bool from_nand);

/**
 * Re-compress a page from DRAM format (4-bit) to NAND format (3-bit).
 * Called during eviction from DRAM to NAND when tiered bit-widths are used.
 *
 * @param tier      Initialized tier
 * @param src       4-bit compressed page (DRAM format)
 * @param src_size  Size of DRAM compressed page
 * @param dst       Output buffer for 3-bit compressed page
 * @param dst_cap   Capacity of output buffer
 * @return          NAND compressed size, or -1 on error
 */
int tq_tier_recompress(tq_tier_t *tier, const void *src, int src_size,
                       void *dst, int dst_cap);

/**
 * Get compression statistics.
 */
void tq_tier_print_stats(const tq_tier_t *tier);

/**
 * Cleanup.
 */
void tq_tier_destroy(tq_tier_t *tier);

#ifdef __cplusplus
}
#endif

#endif /* TQ_TIER_H */

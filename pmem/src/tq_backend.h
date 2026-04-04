/**
 * tq_backend.h — TurboQuant-compressed backend wrapper.
 *
 * Wraps any backend_ops_t and transparently compresses pages on write
 * and decompresses on read. The cache manager and signal handler see
 * normal uncompressed pages; the NAND stores compressed data.
 *
 * Usage:
 *   file_backend_t *fb = file_backend_create(path, size);
 *   backend_ops_t raw_ops = file_backend_ops(fb);
 *   tq_backend_t *tqb = tq_backend_create(&raw_ops, &tq_config);
 *   backend_ops_t ops = tq_backend_ops(tqb);
 *   // Use 'ops' in tier_config_t.backend — compression is transparent
 */

#ifndef TQ_BACKEND_H
#define TQ_BACKEND_H

#include "../types.h"
#include "tq_tier.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct tq_backend tq_backend_t;

/**
 * Create a TurboQuant backend wrapper around an existing backend.
 *
 * @param inner     The real backend ops (e.g., from file_backend_ops())
 * @param config    TurboQuant configuration
 * @param page_size Page size in bytes
 * @return          Opaque handle, or NULL on error
 */
tq_backend_t *tq_backend_create(const backend_ops_t *inner,
                                 const tq_tier_config_t *config,
                                 int page_size);

/**
 * Get backend_ops_t that transparently compress/decompress.
 * Pass this to the cache manager instead of the raw backend.
 */
backend_ops_t tq_backend_ops(tq_backend_t *tqb);

/**
 * Print compression statistics.
 */
void tq_backend_print_stats(const tq_backend_t *tqb);

/**
 * Destroy the wrapper (does NOT destroy the inner backend).
 */
void tq_backend_destroy(tq_backend_t *tqb);

#ifdef __cplusplus
}
#endif

#endif /* TQ_BACKEND_H */

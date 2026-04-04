/**
 * TurboQuant — Near-optimal KV cache compression for pmem-tier.
 *
 * Based on Zandieh et al., "TurboQuant: Online Vector Quantization with
 * Near-optimal Distortion Rate," ICLR 2026.
 *
 * Algorithm:
 *   1. Rotate vector v into uniform-coordinate basis: y = Π @ v
 *   2. Scalar quantize each coordinate using precomputed Lloyd-Max codebook
 *   3. Pack quantized indices into bit-packed storage
 *
 * Dequantize:
 *   1. Unpack indices, look up codebook centroids
 *   2. Rotate back: v̂ = Πᵀ @ y
 *
 * Storage: 3-bit → 48 bytes per 128-dim vector (vs 256 bytes FP16 = 5.3x)
 *          4-bit → 64 bytes per 128-dim vector (vs 256 bytes FP16 = 4.0x)
 */

#ifndef TURBOQUANT_H
#define TURBOQUANT_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Configuration ────────────────────────────────────────────────────── */

#define TQ_HEAD_DIM     128     /* typical head dimension for LLMs */
#define TQ_MAX_BITS     4       /* maximum quantization bit-width */
#define TQ_3BIT_LEVELS  8       /* 2^3 = 8 centroids for 3-bit */
#define TQ_4BIT_LEVELS  16      /* 2^4 = 16 centroids for 4-bit */

/* Packed sizes per vector */
#define TQ_3BIT_PACKED  48      /* ceil(128 * 3 / 8) = 48 bytes */
#define TQ_4BIT_PACKED  64      /* ceil(128 * 4 / 8) = 64 bytes */

/* ── Compressed entry layout ──────────────────────────────────────────── */

typedef struct {
    float    norm;                      /* L2 norm for rescaling */
    uint8_t  packed[TQ_3BIT_PACKED];    /* bit-packed 3-bit indices */
} tq3_entry_t;  /* 52 bytes total */

typedef struct {
    float    norm;
    uint8_t  packed[TQ_4BIT_PACKED];
} tq4_entry_t;  /* 68 bytes total */

/* ── Context (initialized once per model) ─────────────────────────────── */

typedef struct {
    int      dim;                       /* vector dimension (typically 128) */
    int      bits;                      /* quantization bit-width (3 or 4) */
    int      n_levels;                  /* 2^bits */
    float    rotation[TQ_HEAD_DIM * TQ_HEAD_DIM];  /* orthogonal rotation Π (row-major) */
    float    codebook[TQ_4BIT_LEVELS];  /* Lloyd-Max centroids (max 16) */
    float    boundaries[TQ_4BIT_LEVELS - 1]; /* decision boundaries */
} tq_ctx_t;

/* ── API ──────────────────────────────────────────────────────────────── */

/**
 * Initialize a TurboQuant context.
 *
 * Generates a random orthogonal rotation matrix (via QR decomposition)
 * and precomputes Lloyd-Max codebook for Beta(dim/2, dim/2) distribution.
 *
 * @param ctx       Context to initialize
 * @param dim       Vector dimension (must be <= TQ_HEAD_DIM)
 * @param bits      Quantization bit-width (3 or 4)
 * @param seed      Random seed for rotation matrix generation
 * @return          0 on success, -1 on error
 */
int tq_init(tq_ctx_t *ctx, int dim, int bits, uint64_t seed);

/**
 * Initialize with a pre-specified rotation matrix.
 * Useful for reproducibility or loading saved matrices.
 */
int tq_init_with_rotation(tq_ctx_t *ctx, int dim, int bits,
                          const float *rotation_matrix);

/**
 * Quantize a single FP16/FP32 vector.
 *
 * @param ctx       Initialized context
 * @param input     Input vector (float, length = ctx->dim)
 * @param output    Output packed indices (tq3_entry_t or tq4_entry_t)
 */
void tq_quantize_f32(const tq_ctx_t *ctx, const float *input, void *output);

/**
 * Dequantize back to FP32.
 *
 * @param ctx       Initialized context
 * @param input     Packed indices (tq3_entry_t or tq4_entry_t)
 * @param output    Output vector (float, length = ctx->dim)
 */
void tq_dequantize_f32(const tq_ctx_t *ctx, const void *input, float *output);

/**
 * Batch quantize multiple vectors.
 *
 * @param ctx       Initialized context
 * @param inputs    Input vectors (float, n × dim, row-major)
 * @param outputs   Output packed entries (n × entry_size)
 * @param n         Number of vectors
 */
void tq_quantize_batch(const tq_ctx_t *ctx, const float *inputs,
                       void *outputs, int n);

/**
 * Batch dequantize.
 */
void tq_dequantize_batch(const tq_ctx_t *ctx, const void *inputs,
                         float *outputs, int n);

/**
 * Get the size of a single compressed entry in bytes.
 */
static inline size_t tq_entry_size(const tq_ctx_t *ctx) {
    return ctx->bits == 3 ? sizeof(tq3_entry_t) : sizeof(tq4_entry_t);
}

/**
 * Compute cosine similarity between original and dequantized vector.
 * For validation — measures reconstruction quality.
 */
float tq_cosine_similarity(const float *a, const float *b, int dim);

/**
 * Compute MSE between original and dequantized vector.
 */
float tq_mse(const float *a, const float *b, int dim);

/**
 * Free any resources allocated by tq_init.
 */
void tq_destroy(tq_ctx_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* TURBOQUANT_H */

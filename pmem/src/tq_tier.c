/**
 * tq_tier.c — TurboQuant page compression for pmem-tier.
 *
 * Compresses/decompresses pages of KV cache vectors as they move
 * between DRAM and NAND tiers.
 */

#include "tq_tier.h"
#include "turboquant.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

/* ── FP16 conversion ──────────────────────────────────────────────────── */

static float fp16_to_fp32(uint16_t h) {
    uint32_t sign = (h >> 15) & 1;
    uint32_t exp  = (h >> 10) & 0x1F;
    uint32_t mant = h & 0x3FF;

    if (exp == 0) {
        if (mant == 0) {
            uint32_t f = sign << 31;
            float result;
            memcpy(&result, &f, 4);
            return result;
        }
        /* Denormalized */
        float val = ldexpf((float)mant, -24);
        return sign ? -val : val;
    }
    if (exp == 31) {
        uint32_t f = (sign << 31) | 0x7F800000 | (mant << 13);
        float result;
        memcpy(&result, &f, 4);
        return result;
    }
    uint32_t f = (sign << 31) | ((exp + 112) << 23) | (mant << 13);
    float result;
    memcpy(&result, &f, 4);
    return result;
}

static uint16_t fp32_to_fp16(float f) {
    uint32_t bits;
    memcpy(&bits, &f, 4);
    uint32_t sign = (bits >> 16) & 0x8000;
    int32_t  exp  = ((bits >> 23) & 0xFF) - 127 + 15;
    uint32_t mant = (bits >> 13) & 0x3FF;

    if (exp <= 0) {
        return (uint16_t)sign; /* flush to zero */
    }
    if (exp >= 31) {
        return (uint16_t)(sign | 0x7C00); /* infinity */
    }
    return (uint16_t)(sign | (exp << 10) | mant);
}

/* ── Compressed page header ───────────────────────────────────────────── */

typedef struct {
    uint16_t n_vectors;     /* number of KV vectors in this page */
    uint8_t  bits;          /* quantization bit-width (3 or 4) */
    uint8_t  flags;         /* reserved */
    uint32_t original_size; /* original uncompressed size for validation */
} tq_page_header_t;  /* 8 bytes */

/* ── API Implementation ───────────────────────────────────────────────── */

int tq_tier_init(tq_tier_t *tier, const tq_tier_config_t *config, int page_size) {
    memset(tier, 0, sizeof(*tier));
    tier->head_dim = config->head_dim;
    tier->page_size = page_size;

    /* Vectors per page: each KV vector is 2 * head_dim (key + value) in FP16 */
    /* Actually, one vector = head_dim floats. A KV pair = 2 * head_dim * sizeof(fp16) */
    /* For a 4KB page with d=128 FP16: 4096 / (128*2) = 16 vectors */
    tier->vectors_per_page = page_size / (config->head_dim * sizeof(uint16_t));

    /* Initialize quantization contexts */
    int dram_bits = config->dram_bits ? config->dram_bits : config->bits;
    int nand_bits = config->nand_bits ? config->nand_bits : config->bits;

    if (tq_init(&tier->ctx_dram, config->head_dim, dram_bits, config->seed) != 0) {
        return -1;
    }
    if (dram_bits != nand_bits) {
        if (tq_init(&tier->ctx_nand, config->head_dim, nand_bits, config->seed) != 0) {
            return -1;
        }
    } else {
        tier->ctx_nand = tier->ctx_dram;  /* same context if same bit-width */
    }

    fprintf(stderr, "[tq_tier] Initialized: DRAM=%d-bit, NAND=%d-bit, d=%d, "
            "vectors/page=%d, page_size=%d\n",
            dram_bits, nand_bits, config->head_dim,
            tier->vectors_per_page, page_size);

    return 0;
}

int tq_tier_compress_page(tq_tier_t *tier, const void *src, int src_size,
                          void *dst, int dst_capacity, bool is_fp16, bool for_nand) {
    const tq_ctx_t *ctx = for_nand ? &tier->ctx_nand : &tier->ctx_dram;
    int d = tier->head_dim;
    size_t entry_sz = tq_entry_size(ctx);

    /* Determine number of vectors in this page */
    int vec_bytes = is_fp16 ? (d * 2) : (d * 4);
    int n_vectors = src_size / vec_bytes;
    if (n_vectors <= 0) return -1;

    /* Check output capacity */
    int needed = (int)(sizeof(tq_page_header_t) + n_vectors * entry_sz);
    if (needed > dst_capacity) return -1;

    /* Write header */
    tq_page_header_t *hdr = (tq_page_header_t *)dst;
    hdr->n_vectors = (uint16_t)n_vectors;
    hdr->bits = (uint8_t)ctx->bits;
    hdr->flags = 0;
    hdr->original_size = (uint32_t)src_size;

    uint8_t *out_ptr = (uint8_t *)dst + sizeof(tq_page_header_t);

    /* Compress each vector */
    float vec_f32[TQ_HEAD_DIM];
    for (int v = 0; v < n_vectors; v++) {
        /* Convert to FP32 if needed */
        if (is_fp16) {
            const uint16_t *fp16_src = (const uint16_t *)src + v * d;
            for (int i = 0; i < d; i++) {
                vec_f32[i] = fp16_to_fp32(fp16_src[i]);
            }
        } else {
            memcpy(vec_f32, (const float *)src + v * d, d * sizeof(float));
        }

        /* Quantize */
        tq_quantize_f32(ctx, vec_f32, out_ptr);
        out_ptr += entry_sz;
    }

    int compressed_size = (int)(out_ptr - (uint8_t *)dst);
    tier->pages_compressed++;
    tier->bytes_saved += src_size - compressed_size;

    return compressed_size;
}

int tq_tier_decompress_page(tq_tier_t *tier, const void *src, int src_size,
                            void *dst, int dst_capacity, bool to_fp16, bool from_nand) {
    const tq_ctx_t *ctx = from_nand ? &tier->ctx_nand : &tier->ctx_dram;
    int d = tier->head_dim;
    size_t entry_sz = tq_entry_size(ctx);

    /* Read header */
    if (src_size < (int)sizeof(tq_page_header_t)) return -1;
    const tq_page_header_t *hdr = (const tq_page_header_t *)src;
    int n_vectors = hdr->n_vectors;

    /* Check output capacity */
    int vec_bytes = to_fp16 ? (d * 2) : (d * 4);
    int needed = n_vectors * vec_bytes;
    if (needed > dst_capacity) return -1;

    const uint8_t *in_ptr = (const uint8_t *)src + sizeof(tq_page_header_t);

    /* Decompress each vector */
    float vec_f32[TQ_HEAD_DIM];
    for (int v = 0; v < n_vectors; v++) {
        tq_dequantize_f32(ctx, in_ptr, vec_f32);
        in_ptr += entry_sz;

        /* Convert to output format */
        if (to_fp16) {
            uint16_t *fp16_dst = (uint16_t *)dst + v * d;
            for (int i = 0; i < d; i++) {
                fp16_dst[i] = fp32_to_fp16(vec_f32[i]);
            }
        } else {
            memcpy((float *)dst + v * d, vec_f32, d * sizeof(float));
        }
    }

    tier->pages_decompressed++;
    return needed;
}

int tq_tier_recompress(tq_tier_t *tier, const void *src, int src_size,
                       void *dst, int dst_cap) {
    /* Decompress from DRAM format (4-bit) to FP32, then compress to NAND format (3-bit) */
    int d = tier->head_dim;
    float page_f32[TQ_HEAD_DIM * 256]; /* max vectors per page */

    int decompressed = tq_tier_decompress_page(tier, src, src_size,
                                                page_f32, sizeof(page_f32),
                                                false, false); /* DRAM, FP32 */
    if (decompressed < 0) return -1;

    return tq_tier_compress_page(tier, page_f32, decompressed,
                                 dst, dst_cap, false, true); /* NAND, FP32 */
}

void tq_tier_print_stats(const tq_tier_t *tier) {
    fprintf(stderr, "[tq_tier] Stats:\n");
    fprintf(stderr, "  Pages compressed:   %llu\n", (unsigned long long)tier->pages_compressed);
    fprintf(stderr, "  Pages decompressed: %llu\n", (unsigned long long)tier->pages_decompressed);
    fprintf(stderr, "  Bytes saved:        %llu (%.1f MB)\n",
            (unsigned long long)tier->bytes_saved, tier->bytes_saved / (1024.0 * 1024.0));
    if (tier->pages_compressed > 0) {
        fprintf(stderr, "  Avg compression:    %.1fx\n",
                (double)(tier->bytes_saved + tier->pages_compressed * tier->page_size) /
                (tier->pages_compressed * tier->page_size));
    }
}

void tq_tier_destroy(tq_tier_t *tier) {
    tq_destroy(&tier->ctx_dram);
    tq_destroy(&tier->ctx_nand);
}

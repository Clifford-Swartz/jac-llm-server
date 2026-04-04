/*
 * pmem_mmap.h — Bridge between llama.cpp's mmap and pmem-tier cache engine.
 *
 * Replaces CreateFileMapping + MapViewOfFile with:
 *   file_backend → cache_manager → SEH region (VirtualAlloc MEM_RESERVE)
 *
 * The returned pointer behaves like a normal mmap'd region — access to any
 * offset triggers a VEH fault that loads the page through the cache engine.
 */
#ifndef PMEM_MMAP_H
#define PMEM_MMAP_H

#if defined(_WIN32) || defined(__APPLE__)

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * pmem_mmap_create — open GGUF file and return a cache-backed virtual region.
 *
 * @path       Path to the GGUF model file.
 * @file_size  Size of the file in bytes.
 * @cache_mb   DRAM cache size in MB (0 = use PMEM_CACHE_MB env var or 512).
 *
 * Returns pointer to reserved region on success, NULL on error.
 */
void *pmem_mmap_create(const char *path, uint64_t file_size, uint32_t cache_mb);

/*
 * pmem_mmap_destroy — tear down cache engine and release virtual region.
 * Prints cache stats before cleanup.
 */
void pmem_mmap_destroy(void);

/*
 * pmem_mmap_print_stats — print cache hit rate and fault statistics.
 */
void pmem_mmap_print_stats(void);

/*
 * pmem_mmap_prefetch — bulk-populate pages from the backing file.
 *
 * Reads a range of the mapped region sequentially in large blocks,
 * bypassing the signal handler entirely. Much faster than faulting
 * pages one at a time. Call after pmem_mmap_create() to pre-warm
 * hot tensor data (attention weights, embeddings, etc.).
 *
 * @region  Base pointer returned by pmem_mmap_create().
 * @offset  Byte offset into the region to start prefetching.
 * @length  Number of bytes to prefetch.
 */
void pmem_mmap_prefetch(void *region, uint64_t offset, uint64_t length);

/*
 * pmem_mmap_native_range — create a native file-backed mmap for GPU tensors.
 *
 * Returns a Metal/IOMMU-compatible pointer to a byte range of the model file.
 * Use for GPU-offloaded tensors that need newBufferWithBytesNoCopy.
 * The main pmem region uses signal-based demand paging (not Metal-compatible),
 * so GPU tensors need this separate native mapping.
 *
 * @region_idx  Index of the pmem instance (file) to map from.
 * @offset      Byte offset into the file.
 * @length      Number of bytes to map.
 * Returns pointer on success, NULL on failure. Caller must NOT free (managed internally).
 */
void *pmem_mmap_native_range(int region_idx, uint64_t offset, uint64_t length);

#ifdef __cplusplus
}
#endif

#endif /* _WIN32 || __APPLE__ */
#endif /* PMEM_MMAP_H */

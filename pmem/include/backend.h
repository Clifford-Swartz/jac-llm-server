/*
 * backend.h — file-backed I/O backend for the pmem-tier prototype.
 *
 * Implements the backend_ops_t interface from types.h using a regular
 * file + pread/pwrite.  On Linux with an NVMe device formatted as a raw
 * file, this exercises exactly the same cache policy paths as the SPDK
 * backend without needing SPDK installed.
 *
 * Drop-in replacement path:  spdk_backend_init() → file_backend_create()
 *                             spdk_backend_cleanup() → file_backend_destroy()
 */
#ifndef PMEM_BACKEND_H
#define PMEM_BACKEND_H

#include <stdint.h>
#include "../types.h"   /* backend_ops_t */

/* Opaque handle returned by file_backend_create() */
typedef struct file_backend file_backend_t;

/*
 * file_backend_create — open (or create) a backing file.
 *
 * @path        Path to the file.  Will be created if it does not exist.
 * @total_bytes Total capacity to present.  The file is ftruncate'd to this
 *              size on creation so every page offset is always valid.
 *
 * Returns a heap-allocated file_backend_t on success, NULL on error.
 */
file_backend_t *file_backend_create(const char *path, uint64_t total_bytes);

/*
 * file_backend_destroy — flush and close the backing file.
 */
void file_backend_destroy(file_backend_t *fb);

/*
 * file_backend_ops — fills in a backend_ops_t pointing at the file backend
 * read/write functions.  Pass the returned struct to tier_config_t.backend.
 */
backend_ops_t file_backend_ops(file_backend_t *fb);

/*
 * Capacity of the backing store in bytes.
 */
uint64_t file_backend_capacity(const file_backend_t *fb);

/*
 * file_backend_fd — return the raw file descriptor (POSIX) for direct I/O.
 * Used by the macOS signal handler for async-signal-safe pread().
 */
int file_backend_fd(const file_backend_t *fb);

#ifdef _WIN32
/* Windows: returns the raw HANDLE for direct ReadFile use in prefetch. */
void *file_backend_handle(const file_backend_t *fb);
#endif

#endif /* PMEM_BACKEND_H */

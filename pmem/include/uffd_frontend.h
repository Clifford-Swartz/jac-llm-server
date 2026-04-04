/*
 * uffd_frontend.h — userfaultfd frontend for pmem-tier.
 *
 * Creates a shared memory region backed by the tiered cache.  Client
 * applications mmap the region via /dev/shm/pmem-tier and get transparent
 * page-fault resolution: reads load from NVMe into DRAM, writes are tracked
 * for dirty eviction.
 *
 * Supports:
 *   - 4KB or 2MB (huge page) page sizes
 *   - Multi-threaded fault handling (multiple threads read from uffd)
 *   - Aggressive prefetch window (pre-resolve upcoming pages on each fault)
 *
 * Requires Linux 4.11+ with CONFIG_USERFAULTFD=y.
 */
#ifndef PMEM_UFFD_FRONTEND_H
#define PMEM_UFFD_FRONTEND_H

#include "../cache.h"

/*
 * uffd_run — create a shared memory region and serve page faults.
 *
 * @cm             Fully initialised, thread-safe cache manager.
 * @shm_name       Name for the shared memory object (e.g. "/pmem-tier").
 *                 Ignored when using huge pages (MAP_ANONYMOUS instead).
 * @region_size    Size of the shared region in bytes.
 * @num_threads    Number of fault handler threads (1 = single-threaded).
 * @prefetch_pages Number of pages to pre-resolve after each fault (0 = off).
 *
 * Blocks until uffd_shutdown() is called.
 * Returns 0 on clean exit, -1 on error.
 */
int uffd_run(cache_manager_t *cm, const char *shm_name, uint64_t region_size,
             uint32_t num_threads, uint32_t prefetch_pages);

/*
 * uffd_shutdown — signal a running uffd_run() to exit.
 * Safe to call from a signal handler or another thread.
 */
void uffd_shutdown(void);

#endif /* PMEM_UFFD_FRONTEND_H */

/*
 * mach_frontend.h — macOS Mach exception frontend for pmem-tier
 *
 * Intercepts EXC_BAD_ACCESS on a reserved virtual region, resolves faults
 * through the pmem cache engine, and resumes the faulting thread.
 *
 * Pattern: vm_allocate(PROT_NONE) → fault → Mach exc port → cache_access()
 *          → mprotect(PROT_READ|PROT_WRITE) + memcpy → reply → resume
 */

#ifndef MACH_FRONTEND_H
#define MACH_FRONTEND_H

#include "../types.h"

#ifdef __APPLE__

#include <stdint.h>

/*
 * Create a Mach-exception-backed virtual region.
 *
 * @param cm         Initialized cache manager (cache_create() already called)
 * @param region_size Total virtual region size in bytes
 * @return           Pointer to the start of the virtual region, or NULL on failure
 *
 * The region is allocated with vm_allocate() and protected PROT_NONE.
 * A background thread is spawned to handle EXC_BAD_ACCESS exceptions.
 * On cache eviction, pages are re-protected to PROT_NONE (lazy decommit).
 */
/*
 * @param backing_fd  File descriptor for the backing store (model file),
 *                    used for async-signal-safe pread in the fault handler.
 *                    Pass -1 to skip direct I/O (zero-fills on fault).
 */
void *mach_create(cache_manager_t *cm, uint64_t region_size, int backing_fd);

/*
 * Tear down the Mach frontend: stop handler thread, deallocate region.
 */
void mach_destroy(void);

/*
 * Return count of page faults handled since mach_create().
 */
uint64_t mach_faults_handled(void);

/*
 * Bulk-prefetch a range of the mapped region by reading sequentially
 * from the backing file. Much faster than individual page faults.
 */
void mach_prefetch(void *region, uint64_t offset, uint64_t length);

/*
 * Create a native file-backed mmap for a byte range — Metal/IOMMU compatible.
 * Use for GPU tensor data. Caller must munmap when done.
 */
void *mach_native_range(int backing_fd, uint64_t offset, uint64_t length);

#endif /* __APPLE__ */
#endif /* MACH_FRONTEND_H */

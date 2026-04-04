/*
 * mach_frontend.c — macOS signal-based frontend for pmem-tier
 *
 * Uses SIGBUS/SIGSEGV signal handlers to intercept page faults on a
 * PROT_NONE virtual region. On fault:
 *   1. Signal handler extracts faulting address from siginfo_t
 *   2. cache_access() loads the page from SSD into DRAM cache
 *   3. memcpy from cache buffer to the virtual page
 *   4. mprotect() the page to PROT_READ
 *   5. Signal handler returns — faulting instruction retries and succeeds
 *
 * On eviction: mprotect(PROT_NONE) so next access re-faults.
 *
 * This is simpler and more reliable than Mach exception ports on Apple
 * Silicon, where PROT_NONE faults are delivered as signals, not exceptions.
 */

#ifdef __APPLE__

#include <signal.h>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <unistd.h>
#include <inttypes.h>

#include "../types.h"
#include "../cache.h"
#include "../include/mach_frontend.h"
#include "../include/backend.h"

/* ── Internal state ──────────────────────────────────────────────────────── */

static struct {
    cache_manager_t     *cm;
    void                *region_base;
    uint64_t             region_size;
    uint32_t             page_size;
    int                  backing_fd;     /* direct fd to model file for signal-safe reads */

    struct sigaction     old_sigbus;
    struct sigaction     old_sigsegv;

    _Atomic uint64_t     faults_handled;
    _Atomic uint64_t     faults_forwarded;
} g_mach;

/* ── Eviction callback ───────────────────────────────────────────────────
 *
 * Called by the cache engine when a page is evicted from DRAM.
 * Re-protect the page to PROT_NONE so the next access faults again.
 */

static void mach_evict_callback(void *ctx, page_id_t page_id)
{
    (void)ctx;
    void *page_addr = (char *)g_mach.region_base + (uint64_t)page_id * g_mach.page_size;
    mprotect(page_addr, g_mach.page_size, PROT_NONE);
}

/* ── Signal handler ──────────────────────────────────────────────────────
 *
 * Handles SIGBUS and SIGSEGV. If the fault is within our region,
 * load the page through the cache and make it readable. Otherwise,
 * forward to the previous signal handler (or crash).
 *
 * IMPORTANT: This runs in the context of the faulting thread.
 * We must only call async-signal-safe functions, BUT mprotect and
 * memcpy are safe, and cache_access uses spinlocks which are safe
 * in practice (no malloc, no stdio inside the critical path).
 */

static void fault_handler(int sig, siginfo_t *info, void *ucontext)
{
    (void)ucontext;

    uint64_t fault_addr = (uint64_t)info->si_addr;
    uint64_t region_start = (uint64_t)g_mach.region_base;
    uint64_t region_end = region_start + g_mach.region_size;

    /* Check if the fault is within our region */
    if (fault_addr < region_start || fault_addr >= region_end) {
        /* Not our fault — forward to previous handler */
        struct sigaction *old = (sig == SIGBUS) ? &g_mach.old_sigbus : &g_mach.old_sigsegv;
        atomic_fetch_add_explicit(&g_mach.faults_forwarded, 1, memory_order_relaxed);

        if (old->sa_flags & SA_SIGINFO) {
            old->sa_sigaction(sig, info, ucontext);
        } else if (old->sa_handler == SIG_DFL) {
            /* Re-raise with default handler */
            signal(sig, SIG_DFL);
            raise(sig);
        } else if (old->sa_handler != SIG_IGN) {
            old->sa_handler(sig);
        }
        return;
    }

    /* Page-align the faulting address */
    uint64_t page_offset = fault_addr - region_start;
    uint64_t page_id = page_offset / g_mach.page_size;
    void *page_addr = (char *)g_mach.region_base + page_id * g_mach.page_size;
    uint64_t file_offset = page_id * g_mach.page_size;

    /* Read-ahead: prefault up to READAHEAD_PAGES pages in one batch.
     * Metal's newBufferWithBytes memcpy and model loading access pages
     * sequentially. By reading ahead, we turn 64 individual signal
     * handler invocations + 64 pread(16KB) calls into 1 signal + 1 pread(1MB).
     * This cuts initial load time from minutes to seconds. */
    #define READAHEAD_PAGES 64  /* 64 * 16KB = 1 MB read-ahead */

    uint64_t max_page_id = g_mach.region_size / g_mach.page_size;
    uint64_t end_page = page_id + READAHEAD_PAGES;
    if (end_page > max_page_id)
        end_page = max_page_id;
    uint64_t batch_pages = end_page - page_id;
    uint64_t batch_bytes = batch_pages * g_mach.page_size;

    /* Make the entire batch writable in one mprotect call */
    mprotect(page_addr, batch_bytes, PROT_READ | PROT_WRITE);

    /* Read the entire batch from the backing file in one pread.
     * pread is async-signal-safe. One large sequential read is much
     * faster than many small random reads on NVMe. */
    ssize_t nread = pread(g_mach.backing_fd, page_addr, batch_bytes, (off_t)file_offset);
    if (nread < (ssize_t)batch_bytes) {
        /* Short read or error — zero-fill the remainder */
        if (nread > 0) {
            memset((char *)page_addr + nread, 0, batch_bytes - (size_t)nread);
        } else {
            memset(page_addr, 0, batch_bytes);
        }
    }

    /* All pages in the batch are now PROT_READ|PROT_WRITE and populated.
     * The next 63 accesses won't fault at all. For models that exceed
     * physical RAM, the kernel's VM pressure system pages out cold pages
     * and we'll fault again naturally. */

    atomic_fetch_add_explicit(&g_mach.faults_handled, 1, memory_order_relaxed);

    /* Return — the faulting instruction will retry and succeed */
}

/* ── Public API ──────────────────────────────────────────────────────────── */

void *mach_create(cache_manager_t *cm, uint64_t region_size, int backing_fd)
{
    g_mach.cm = cm;
    g_mach.page_size = (uint32_t)sysconf(_SC_PAGESIZE);
    g_mach.region_size = region_size;
    g_mach.backing_fd = backing_fd;
    atomic_store(&g_mach.faults_handled, 0);
    atomic_store(&g_mach.faults_forwarded, 0);

    /* Round up to page boundary */
    region_size = (region_size + g_mach.page_size - 1) & ~((uint64_t)g_mach.page_size - 1);
    g_mach.region_size = region_size;

    /* Use MAP_ANON + PROT_NONE + signal handler for demand paging.
     * Pages are faulted in from SSD only when accessed, with 1MB read-ahead.
     * This avoids touching all data at init — critical for models exceeding RAM.
     * GPU tensors get a separate native mmap via mach_native_range(). */
    void *mapped = mmap(NULL, region_size, PROT_NONE,
                        MAP_ANON | MAP_PRIVATE, -1, 0);
    if (mapped == MAP_FAILED) {
        fprintf(stderr, "[pmem-mach] mmap(MAP_ANON) failed for %llu bytes\n",
                (unsigned long long)region_size);
        return NULL;
    }
    g_mach.region_base = mapped;

    /* Install signal handlers for SIGBUS and SIGSEGV */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGBUS, &sa, &g_mach.old_sigbus) != 0) {
        fprintf(stderr, "[pmem-mach] sigaction(SIGBUS) failed\n");
        munmap(g_mach.region_base, region_size);
        return NULL;
    }
    if (sigaction(SIGSEGV, &sa, &g_mach.old_sigsegv) != 0) {
        fprintf(stderr, "[pmem-mach] sigaction(SIGSEGV) failed\n");
        sigaction(SIGBUS, &g_mach.old_sigbus, NULL);
        munmap(g_mach.region_base, region_size);
        return NULL;
    }

    fprintf(stderr, "[pmem-mach] created %.1f MB region at %p (page_size=%u, signal-based)\n",
            region_size / (1024.0 * 1024.0), g_mach.region_base, g_mach.page_size);

    return g_mach.region_base;
}

void mach_destroy(void)
{
    /* Restore previous signal handlers */
    sigaction(SIGBUS, &g_mach.old_sigbus, NULL);
    sigaction(SIGSEGV, &g_mach.old_sigsegv, NULL);

    /* Deallocate the virtual region */
    if (g_mach.region_base) {
        munmap(g_mach.region_base, g_mach.region_size);
        g_mach.region_base = NULL;
    }

    fprintf(stderr, "[pmem-mach] destroyed, handled %" PRIu64 " faults, forwarded %" PRIu64 "\n",
            atomic_load(&g_mach.faults_handled),
            atomic_load(&g_mach.faults_forwarded));
}

uint64_t mach_faults_handled(void)
{
    return atomic_load(&g_mach.faults_handled);
}

void mach_prefetch(void *addr, uint64_t offset, uint64_t length)
{
    if (!addr || !g_mach.backing_fd) return;

    void *target = (char *)addr + offset;
    uint64_t page_size = g_mach.page_size;

    /* Figure out the file offset from the region base */
    uint64_t region_offset = (uint64_t)((char *)target - (char *)g_mach.region_base);
    if (region_offset >= g_mach.region_size) return; /* not in our region */

    /* Align to page boundaries */
    uint64_t aligned_start = (region_offset / page_size) * page_size;
    uint64_t aligned_end = ((region_offset + length + page_size - 1) / page_size) * page_size;
    if (aligned_end > g_mach.region_size) aligned_end = g_mach.region_size;

    uint64_t total = aligned_end - aligned_start;
    void *base = (char *)g_mach.region_base + aligned_start;

    /* Make writable and read sequentially from backing file */
    mprotect(base, total, PROT_READ | PROT_WRITE);
    uint64_t chunk = 4 * 1024 * 1024;
    uint64_t done = 0;
    while (done < total) {
        uint64_t n = (total - done > chunk) ? chunk : (total - done);
        pread(g_mach.backing_fd, (char *)base + done, n, (off_t)(aligned_start + done));
        done += n;
    }

    fprintf(stderr, "[pmem-mach] prefetched %.1f MB at offset %.1f MB\n",
            total / (1024.0 * 1024.0), aligned_start / (1024.0 * 1024.0));
}

/* ── Native mmap range for GPU tensors ─────────────────────────────────────
 *
 * Creates a native file-backed mmap for a small byte range of the model file.
 * Unlike the signal-handler region, this mmap is IOMMU-compatible — Metal's
 * newBufferWithBytesNoCopy can map it directly to the GPU.
 *
 * Use this for GPU-offloaded tensor data. The small range (a few GB of
 * attention weights) fits in GPU memory without triggering OOM on the
 * full 17+ GB file.
 *
 * The returned pointer must be munmap'd by the caller when done.
 */
void *mach_native_range(int backing_fd, uint64_t offset, uint64_t length)
{
    uint32_t page_size = (uint32_t)sysconf(_SC_PAGESIZE);
    uint64_t aligned_offset = (offset / page_size) * page_size;
    uint64_t extra = offset - aligned_offset;
    uint64_t aligned_length = ((length + extra + page_size - 1) / page_size) * page_size;

    void *mapped = mmap(NULL, aligned_length, PROT_READ,
                        MAP_PRIVATE, backing_fd, (off_t)aligned_offset);
    if (mapped == MAP_FAILED) {
        fprintf(stderr, "[pmem-mach] native_range mmap failed: offset=%.1f MB, length=%.1f MB\n",
                offset / (1024.0 * 1024.0), length / (1024.0 * 1024.0));
        return NULL;
    }

    fprintf(stderr, "[pmem-mach] native range: %.1f MB at file offset %.1f MB (Metal-compatible)\n",
            aligned_length / (1024.0 * 1024.0), aligned_offset / (1024.0 * 1024.0));

    /* Return pointer adjusted for the original offset */
    return (char *)mapped + extra;
}

#endif /* __APPLE__ */

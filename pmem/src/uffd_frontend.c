/*
 * uffd_frontend.c — userfaultfd frontend for pmem-tier.
 *
 * How it works:
 *   1. Create a memory region (shm or anonymous for huge pages)
 *   2. Create a userfaultfd via syscall(__NR_userfaultfd)
 *   3. Register the mmap'd region with UFFDIO_REGISTER (MISSING mode)
 *   4. Spawn N fault handler threads that read from the uffd fd
 *   5. On fault: compute page_id, call cache_access() to load into DRAM,
 *      then resolve with UFFDIO_COPY.  Optionally pre-resolve ahead pages.
 *
 * Optimizations:
 *   - 2MB huge pages:  512x fewer faults vs 4KB
 *   - Multi-threaded:  N threads read() from uffd concurrently (kernel-safe)
 *   - Prefetch window: pre-resolve N+1..N+P pages on each fault
 *
 * Build:
 *   gcc -O2 -DPMEM_THREAD_SAFE -I. \
 *       src/uffd_frontend.c cache.c tinylfu.c src/clockpro.c src/file_backend.c \
 *       -lpthread -lrt -lm -o bin/test-uffd
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <linux/userfaultfd.h>

#include "../cache.h"
#include "../include/uffd_frontend.h"

/* MAP_HUGE_2MB may not be defined on older headers */
#ifndef MAP_HUGE_2MB
#define MAP_HUGE_2MB (21 << MAP_HUGE_SHIFT)
#endif

/* ---- Module state -------------------------------------------------------- */

static volatile int  g_shutdown    = 0;
static int           g_uffd        = -1;   /* userfaultfd file descriptor */
static void         *g_region      = NULL; /* mmap'd shared memory region */
static uint64_t      g_region_size = 0;
static int           g_shm_fd      = -1;
static const char   *g_shm_name   = NULL;
static cache_manager_t *g_cm      = NULL;
static uint32_t      g_prefetch_pages = 0;
static int           g_use_hugepages = 0;

/* Fault handler threads */
static pthread_t    *g_threads     = NULL;
static uint32_t      g_num_threads = 1;

/* Stats (atomic) */
static volatile uint64_t g_faults_handled = 0;
static volatile uint64_t g_prefetch_done  = 0;

/* ---- Helpers ------------------------------------------------------------- */

/*
 * Allocate a page-aligned temporary buffer for UFFDIO_COPY source data.
 * One per-thread via __thread.
 */
static __thread void *t_page_buf = NULL;
static __thread uint32_t t_page_buf_size = 0;

static void *get_page_buf(uint32_t page_size) {
    if (!t_page_buf || t_page_buf_size < page_size) {
        free(t_page_buf);
        t_page_buf = aligned_alloc(page_size, page_size);
        t_page_buf_size = page_size;
    }
    return t_page_buf;
}

/*
 * Resolve a page fault by loading data from the cache engine and
 * copying it into the faulted page via UFFDIO_COPY.
 */
static int resolve_fault(uint64_t fault_addr, int write_fault) {
    uint32_t page_size = g_cm->config.page_size;

    /* Page-align the faulting address */
    uint64_t page_addr = fault_addr & ~((uint64_t)page_size - 1);

    /* Compute offset within the shared region → page_id */
    if (page_addr < (uint64_t)g_region ||
        page_addr >= (uint64_t)g_region + g_region_size) {
        fprintf(stderr, "[uffd] fault at 0x%lx outside region\n",
                (unsigned long)fault_addr);
        return -1;
    }
    uint64_t offset = page_addr - (uint64_t)g_region;
    uint64_t page_id = offset / page_size;

    /* Drive the cache engine — load from NVMe if not in DRAM */
    access_type_t type = write_fault ? ACCESS_WRITE : ACCESS_READ;
    cache_access(g_cm, page_id, type);

    /* Get the DRAM-cached page data */
    void *src = cache_get_page_ptr(g_cm, page_id);
    void *page_buf = get_page_buf(page_size);
    if (!page_buf) return -1;

    if (src)
        memcpy(page_buf, src, page_size);
    else
        memset(page_buf, 0, page_size);  /* sim mode — zero-fill */

    /* Resolve the fault: copy data into the faulted virtual page */
    struct uffdio_copy copy = {
        .dst  = page_addr,
        .src  = (uint64_t)page_buf,
        .len  = page_size,
        .mode = 0,
    };

    if (ioctl(g_uffd, UFFDIO_COPY, &copy) < 0) {
        /* EEXIST means the page was already resolved (race with another thread) */
        if (errno != EEXIST) {
            perror("[uffd] UFFDIO_COPY");
            return -1;
        }
    }

    __atomic_add_fetch(&g_faults_handled, 1, __ATOMIC_RELAXED);

    /* ---- Prefetch window: pre-resolve upcoming pages ---- */
    if (g_prefetch_pages > 0) {
        uint64_t total_pages = g_region_size / page_size;
        for (uint32_t i = 1; i <= g_prefetch_pages; i++) {
            uint64_t pf_page = page_id + i;
            if (pf_page >= total_pages) break;

            /* Load into cache */
            cache_access(g_cm, pf_page, ACCESS_READ);

            void *pf_src = cache_get_page_ptr(g_cm, pf_page);
            if (!pf_src) continue;

            void *pf_buf = get_page_buf(page_size);
            if (!pf_buf) break;
            memcpy(pf_buf, pf_src, page_size);

            uint64_t pf_addr = (uint64_t)g_region + pf_page * page_size;
            struct uffdio_copy pf_copy = {
                .dst  = pf_addr,
                .src  = (uint64_t)pf_buf,
                .len  = page_size,
                .mode = 0,
            };

            /* Pre-populate — EEXIST is fine (already resolved) */
            if (ioctl(g_uffd, UFFDIO_COPY, &pf_copy) < 0) {
                if (errno != EEXIST) break;  /* unexpected error, stop prefetching */
            } else {
                __atomic_add_fetch(&g_prefetch_done, 1, __ATOMIC_RELAXED);
            }
        }
    }

    return 0;
}

/* ---- Fault handler thread ------------------------------------------------ */

/*
 * Each worker thread reads fault events directly from the uffd fd.
 * The kernel serialises concurrent read() calls safely.
 * Shutdown is signalled by closing g_uffd, which makes read() return -1.
 */
static void *fault_worker(void *arg) {
    int thread_id = *(int *)arg;
    free(arg);

    printf("[uffd] Fault handler thread %d started\n", thread_id);

    while (!g_shutdown) {
        /* Use poll with timeout so we can check g_shutdown periodically */
        struct pollfd pfd = {
            .fd     = g_uffd,
            .events = POLLIN,
        };
        int ret = poll(&pfd, 1, 500 /* 500ms timeout */);
        if (ret < 0) {
            if (errno == EINTR) continue;
            if (g_shutdown) break;
            perror("[uffd] poll");
            break;
        }
        if (ret == 0) continue;  /* timeout — check g_shutdown */

        if (pfd.revents & (POLLERR | POLLHUP)) {
            if (g_shutdown) break;
            fprintf(stderr, "[uffd] poll error/hangup on thread %d\n", thread_id);
            break;
        }

        /* Read fault event */
        struct uffd_msg msg;
        ssize_t n = read(g_uffd, &msg, sizeof(msg));
        if (n < 0) {
            if (errno == EAGAIN) continue;
            if (g_shutdown) break;
            perror("[uffd] read");
            break;
        }
        if (n != sizeof(msg)) {
            if (g_shutdown) break;
            fprintf(stderr, "[uffd] short read: %zd\n", n);
            break;
        }

        if (msg.event != UFFD_EVENT_PAGEFAULT) {
            fprintf(stderr, "[uffd] unexpected event type %d\n", msg.event);
            continue;
        }

        uint64_t addr = msg.arg.pagefault.address;
        int is_write = (msg.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_WRITE) != 0;

        if (resolve_fault(addr, is_write) < 0) {
            fprintf(stderr, "[uffd] failed to resolve fault at 0x%lx\n",
                    (unsigned long)addr);
        }
    }

    printf("[uffd] Fault handler thread %d exiting\n", thread_id);
    return NULL;
}

/* ---- Hugepage availability check ----------------------------------------- */

static int check_hugepages(uint64_t needed_pages) {
    FILE *f = fopen("/sys/kernel/mm/hugepages/hugepages-2048kB/nr_hugepages", "r");
    if (!f) {
        fprintf(stderr, "[uffd] Cannot read hugepage info. "
                "Ensure huge pages are configured:\n"
                "  sudo sh -c 'echo %lu > /proc/sys/vm/nr_hugepages'\n",
                (unsigned long)needed_pages);
        return -1;
    }
    unsigned long nr = 0;
    if (fscanf(f, "%lu", &nr) != 1) nr = 0;
    fclose(f);

    if (nr < needed_pages) {
        fprintf(stderr, "[uffd] WARNING: only %lu huge pages available, "
                "need %lu for cache.\n"
                "  Run: sudo sh -c 'echo %lu > /proc/sys/vm/nr_hugepages'\n"
                "  Proceeding with MAP_NORESERVE (overcommit)...\n",
                nr, (unsigned long)needed_pages, (unsigned long)needed_pages);
        /* Don't fail — MAP_NORESERVE will let us overcommit.
         * We only materialize cache_size pages at a time. */
    }
    return 0;
}

/* ---- Public API ---------------------------------------------------------- */

void uffd_shutdown(void) {
    g_shutdown = 1;
    /* Close uffd to unblock any threads in read()/poll() */
    if (g_uffd >= 0) {
        int fd = g_uffd;
        g_uffd = -1;
        close(fd);
    }
}

int uffd_run(cache_manager_t *cm, const char *shm_name, uint64_t region_size,
             uint32_t num_threads, uint32_t prefetch_pages) {
    g_cm              = cm;
    g_shm_name        = shm_name;
    g_region_size     = region_size;
    g_shutdown        = 0;
    g_prefetch_pages  = prefetch_pages;
    g_num_threads     = num_threads > 0 ? num_threads : 1;
    g_faults_handled  = 0;
    g_prefetch_done   = 0;

    uint32_t page_size = cm->config.page_size;
    g_use_hugepages = (page_size >= (2 * 1024 * 1024));

    /* Round region_size up to page boundary */
    g_region_size = (g_region_size + page_size - 1) & ~((uint64_t)page_size - 1);

    /* --- Hugepage availability check --- */
    if (g_use_hugepages) {
        uint64_t cache_hp = cm->config.cache_size_bytes / page_size;
        check_hugepages(cache_hp);
    }

    /* --- Create memory region --- */
    if (g_use_hugepages) {
        /* Huge pages: use MAP_ANONYMOUS (no shm cross-process sharing) */
        int mmap_flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE
                       | MAP_HUGETLB | MAP_HUGE_2MB;
        g_region = mmap(NULL, g_region_size,
                        PROT_READ | PROT_WRITE, mmap_flags, -1, 0);
        if (g_region == MAP_FAILED) {
            /* Fall back to anonymous without huge pages */
            fprintf(stderr, "[uffd] MAP_HUGETLB failed (%s), falling back to regular pages\n",
                    strerror(errno));
            g_region = mmap(NULL, g_region_size,
                            PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                            -1, 0);
            if (g_region == MAP_FAILED) {
                perror("[uffd] mmap anonymous");
                g_region = NULL;
                return -1;
            }
            g_use_hugepages = 0;
        }
        g_shm_fd = -1;  /* no shm fd in huge page mode */
    } else {
        /* Standard 4KB: use shm_open for cross-process sharing */
        g_shm_fd = shm_open(shm_name, O_CREAT | O_RDWR, 0666);
        if (g_shm_fd < 0) {
            perror("[uffd] shm_open");
            return -1;
        }
        if (ftruncate(g_shm_fd, (off_t)g_region_size) < 0) {
            perror("[uffd] ftruncate shm");
            goto fail_shm;
        }
        g_region = mmap(NULL, g_region_size,
                        PROT_READ | PROT_WRITE,
                        MAP_SHARED, g_shm_fd, 0);
        if (g_region == MAP_FAILED) {
            perror("[uffd] mmap");
            g_region = NULL;
            goto fail_shm;
        }
    }

    /* --- Create userfaultfd --- */
    g_uffd = (int)syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK);
    if (g_uffd < 0) {
        perror("[uffd] userfaultfd syscall");
        goto fail_mmap;
    }

    /* --- Enable API --- */
    struct uffdio_api api = {
        .api      = UFFD_API,
        .features = 0,
    };
    if (ioctl(g_uffd, UFFDIO_API, &api) < 0) {
        perror("[uffd] UFFDIO_API");
        goto fail_uffd;
    }

    /* --- Register the region for MISSING page faults --- */
    struct uffdio_register reg = {
        .range = {
            .start = (uint64_t)g_region,
            .len   = g_region_size,
        },
        .mode = UFFDIO_REGISTER_MODE_MISSING,
    };
    if (ioctl(g_uffd, UFFDIO_REGISTER, &reg) < 0) {
        perror("[uffd] UFFDIO_REGISTER");
        goto fail_uffd;
    }

    printf("[uffd] Registered region at %p (%.1f GB)\n",
           g_region, g_region_size / (1024.0 * 1024 * 1024));
    if (g_use_hugepages)
        printf("[uffd] Mode: 2MB huge pages (MAP_ANONYMOUS)\n");
    else
        printf("[uffd] Shared memory: shm_open(\"%s\", O_RDWR, 0)\n", shm_name);
    printf("[uffd] Threads: %u | Prefetch: %u pages | Page size: %u\n",
           g_num_threads, g_prefetch_pages, page_size);
    printf("[uffd] Serving page faults...\n");

    /* --- Spawn fault handler threads --- */
    g_threads = calloc(g_num_threads, sizeof(pthread_t));
    if (!g_threads) {
        perror("[uffd] calloc threads");
        goto fail_uffd;
    }

    for (uint32_t i = 0; i < g_num_threads; i++) {
        int *tid = malloc(sizeof(int));
        *tid = (int)i;
        if (pthread_create(&g_threads[i], NULL, fault_worker, tid) != 0) {
            perror("[uffd] pthread_create");
            g_num_threads = i;
            goto fail_threads;
        }
    }

    /* --- Wait for all threads to finish (blocks until shutdown) --- */
    for (uint32_t i = 0; i < g_num_threads; i++) {
        pthread_join(g_threads[i], NULL);
    }

    /* --- Teardown --- */
    printf("[uffd] Shutting down... (faults=%lu, prefetched=%lu)\n",
           (unsigned long)g_faults_handled, (unsigned long)g_prefetch_done);

    free(g_threads);
    g_threads = NULL;

    /* Unregister (uffd may already be closed by uffd_shutdown) */
    if (g_uffd >= 0) {
        struct uffdio_range unreg_range = {
            .start = (uint64_t)g_region,
            .len   = g_region_size,
        };
        ioctl(g_uffd, UFFDIO_UNREGISTER, &unreg_range);
        close(g_uffd);
        g_uffd = -1;
    }

    munmap(g_region, g_region_size);
    g_region = NULL;

    if (g_shm_fd >= 0) {
        close(g_shm_fd);
        shm_unlink(shm_name);
        g_shm_fd = -1;
    }

    printf("[uffd] Shutdown complete\n");
    return 0;

fail_threads:
    g_shutdown = 1;
    for (uint32_t i = 0; i < g_num_threads; i++)
        pthread_join(g_threads[i], NULL);
    free(g_threads);
    g_threads = NULL;
fail_uffd:
    if (g_uffd >= 0) { close(g_uffd); g_uffd = -1; }
fail_mmap:
    munmap(g_region, g_region_size);
    g_region = NULL;
fail_shm:
    if (g_shm_fd >= 0) {
        close(g_shm_fd);
        shm_unlink(shm_name);
        g_shm_fd = -1;
    }
    return -1;
}

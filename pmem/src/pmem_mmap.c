/*
 * pmem_mmap.c — Bridge between llama.cpp mmap and pmem-tier cache engine.
 *
 * Wires together: file_backend → cache_manager → SEH VEH fault handler.
 * The returned pointer looks like a regular mmap to llama.cpp — tensor
 * pointer arithmetic works identically because it's just offsets into
 * the VirtualAlloc'd region.
 */
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../cache.h"
#include "../include/backend.h"
#include "../include/seh_frontend.h"
#include "pmem_mmap.h"
#include "tq_backend.h"

#define PMEM_DEFAULT_CACHE_MB  512
#define PMEM_MAX_REGIONS       16

/* Per-region instance */
typedef struct {
    file_backend_t  *fb;
    cache_manager_t *cm;
    tq_backend_t    *tqb;
    void            *region;
    void            *dram_buffer;
    uint64_t         file_size;
    uint32_t         cache_mb;
} pmem_instance_t;

/* Module state — supports multiple regions for split GGUFs */
static struct {
    pmem_instance_t  instances[PMEM_MAX_REGIONS];
    int              n_instances;
} g_pmem_mmap;

void *pmem_mmap_create(const char *path, uint64_t file_size, uint32_t cache_mb) {
    if (g_pmem_mmap.n_instances >= PMEM_MAX_REGIONS) {
        fprintf(stderr, "[pmem_mmap] Max regions (%d) reached\n", PMEM_MAX_REGIONS);
        return NULL;
    }

    /* Determine cache size: argument > env var > default */
    if (cache_mb == 0) {
        const char *env = getenv("PMEM_CACHE_MB");
        if (env) cache_mb = (uint32_t)atoi(env);
        if (cache_mb == 0) cache_mb = PMEM_DEFAULT_CACHE_MB;
    }

    /* For split GGUFs, each region gets an equal share of the cache budget.
     * We don't know the split count upfront, so use a simple heuristic:
     * after the first region, cap per-region cache at cache_mb / n_instances
     * retroactively (first region is oversized but that's fine — it just
     * means split 1 gets more cache, which is where the embedding layer is). */
    uint32_t per_region_cache_mb = cache_mb;
    if (g_pmem_mmap.n_instances > 0) {
        /* Cap subsequent regions: assume ~10 splits max */
        per_region_cache_mb = cache_mb / 10;
        if (per_region_cache_mb < 32) per_region_cache_mb = 32;
    }

    printf("[pmem_mmap] Opening %s (%.1f MB model, %u MB cache) [region %d]\n",
           path, file_size / (1024.0 * 1024.0), per_region_cache_mb,
           g_pmem_mmap.n_instances + 1);

    /* 1. Open file backend (read-only model, but backend needs RDWR for API) */
    file_backend_t *fb = file_backend_create(path, file_size);
    if (!fb) {
        fprintf(stderr, "[pmem_mmap] Failed to open file backend: %s\n", path);
        return NULL;
    }

    /* 2. Allocate DRAM cache buffer */
    uint64_t cache_bytes = (uint64_t)per_region_cache_mb * 1024 * 1024;
    /* Cap cache at file size — no point caching more than the model */
    if (cache_bytes > file_size)
        cache_bytes = file_size;

    void *dram_buffer = _aligned_malloc((size_t)cache_bytes, 4096);
    if (!dram_buffer) {
        fprintf(stderr, "[pmem_mmap] Failed to allocate %u MB DRAM buffer\n", per_region_cache_mb);
        file_backend_destroy(fb);
        return NULL;
    }
    memset(dram_buffer, 0, (size_t)cache_bytes);

    /* 3. Configure cache engine */
    tier_config_t cfg;
    tier_config_defaults(&cfg);
    cfg.cache_size_bytes = cache_bytes;
    cfg.total_size_bytes = file_size;
    cfg.page_size        = 4096;
    cfg.page_shift       = 12;
    cfg.dram_buffer      = dram_buffer;
    cfg.enable_prefetch  = true;
    cfg.enable_tinylfu   = true;

    /* TurboQuant KV cache compression — set PMEM_TURBOQUANT=1 to enable. */
    tq_backend_t *tqb = NULL;
    {
        const char *tq_env = getenv("PMEM_TURBOQUANT");
        if (tq_env && atoi(tq_env) > 0) {
            tq_tier_config_t tq_cfg = {
                .bits = 4, .head_dim = 128, .seed = 42,
                .compress_dram = 1, .dram_bits = 4,
                .nand_bits = (atoi(tq_env) == 3) ? 3 : 4,
            };
            backend_ops_t raw_ops = file_backend_ops(fb);
            tqb = tq_backend_create(&raw_ops, &tq_cfg, cfg.page_size);
            if (tqb) {
                cfg.backend = tq_backend_ops(tqb);
                fprintf(stderr, "[pmem_mmap] TurboQuant ON (DRAM=%d-bit, NAND=%d-bit)\n",
                        tq_cfg.dram_bits, tq_cfg.nand_bits);
            } else {
                cfg.backend = file_backend_ops(fb);
            }
        } else {
            cfg.backend = file_backend_ops(fb);
        }
    }

    cache_manager_t *cm = cache_create(&cfg);
    if (!cm) {
        fprintf(stderr, "[pmem_mmap] Failed to create cache manager\n");
        _aligned_free(dram_buffer);
        file_backend_destroy(fb);
        return NULL;
    }

    /* 4. Create SEH region — installs VEH + wires on_evict callback */
    void *region = seh_create(cm, file_size, 0);
    if (!region) {
        fprintf(stderr, "[pmem_mmap] Failed to create SEH region\n");
        cache_destroy(cm);
        _aligned_free(dram_buffer);
        file_backend_destroy(fb);
        return NULL;
    }

    /* Store state */
    pmem_instance_t *inst = &g_pmem_mmap.instances[g_pmem_mmap.n_instances];
    inst->fb          = fb;
    inst->cm          = cm;
    inst->tqb         = tqb;
    inst->region      = region;
    inst->dram_buffer = dram_buffer;
    inst->file_size   = file_size;
    inst->cache_mb    = per_region_cache_mb;
    g_pmem_mmap.n_instances++;

    printf("[pmem_mmap] Ready: region=%p, cache=%u MB / %.1f MB model (%.0f%%)\n",
           region, per_region_cache_mb, file_size / (1024.0 * 1024.0),
           100.0 * cache_bytes / file_size);

    return region;
}

void pmem_mmap_print_stats(void) {
    if (g_pmem_mmap.n_instances == 0) return;

    uint64_t total_accesses = 0, total_hits = 0, total_misses = 0;
    uint64_t total_evictions = 0, total_rejected = 0;
    uint64_t faults = seh_faults_handled();

    printf("\n[pmem_mmap] === Cache Statistics (%d region%s) ===\n",
           g_pmem_mmap.n_instances, g_pmem_mmap.n_instances > 1 ? "s" : "");

    for (int i = 0; i < g_pmem_mmap.n_instances; i++) {
        pmem_instance_t *inst = &g_pmem_mmap.instances[i];
        if (!inst->cm) continue;
        tier_stats_t *s = &inst->cm->stats;
        total_accesses += s->total_accesses;
        total_hits     += s->dram_hits;
        total_misses   += s->nand_misses;
        total_evictions += s->evictions;
        total_rejected += s->admissions_rejected;
    }

    double hit_rate = total_accesses > 0 ? 100.0 * total_hits / total_accesses : 0.0;
    printf("  Total accesses:   %llu\n", (unsigned long long)total_accesses);
    printf("  DRAM hits:        %llu (%.1f%%)\n", (unsigned long long)total_hits, hit_rate);
    printf("  NAND misses:      %llu\n", (unsigned long long)total_misses);
    printf("  Evictions:        %llu\n", (unsigned long long)total_evictions);
    printf("  TinyLFU rejected: %llu\n", (unsigned long long)total_rejected);
    printf("  SEH faults:       %llu\n", (unsigned long long)faults);
    printf("[pmem_mmap] ========================\n\n");
}

void pmem_mmap_destroy(void) {
    if (g_pmem_mmap.n_instances == 0) return;

    pmem_mmap_print_stats();
    seh_destroy();

    for (int i = 0; i < g_pmem_mmap.n_instances; i++) {
        pmem_instance_t *inst = &g_pmem_mmap.instances[i];
        if (inst->cm)
            cache_destroy(inst->cm);
        if (inst->dram_buffer)
            _aligned_free(inst->dram_buffer);
        if (inst->fb)
            file_backend_destroy(inst->fb);
    }

    memset(&g_pmem_mmap, 0, sizeof(g_pmem_mmap));
    printf("[pmem_mmap] Cleanup complete\n");
}

/* jac-llm: bulk prefetch on Windows.
 * Mirrors the Apple pread-loop strategy: find the region, page-align the
 * range, commit those pages (changing them from MEM_RESERVE | NOACCESS to
 * MEM_COMMIT | READWRITE), then bulk ReadFile directly into them in 4 MB
 * chunks. Subsequent access doesn't fault. Caller is responsible for
 * passing only ranges that fit in physical RAM (e.g., shared tensors).
 *
 * Note: pages stay committed for the rest of the run. They bypass the
 * cache_manager entirely, so cache stats won't reflect prefetched data.
 * That matches the Apple behavior. */
void pmem_mmap_prefetch(void *addr, uint64_t offset, uint64_t length) {
    void *target = (char *)addr + offset;
    for (int i = 0; i < g_pmem_mmap.n_instances; i++) {
        pmem_instance_t *inst = &g_pmem_mmap.instances[i];
        uint64_t start = (uint64_t)inst->region;
        uint64_t end   = start + inst->file_size;
        if ((uint64_t)target < start || (uint64_t)target >= end) continue;

        const uint64_t page_size = 4096;
        uint64_t region_off    = (uint64_t)target - start;
        uint64_t aligned_start = (region_off / page_size) * page_size;
        uint64_t aligned_end   = ((region_off + length + page_size - 1) / page_size) * page_size;
        if (aligned_end > inst->file_size) aligned_end = inst->file_size;
        uint64_t total = aligned_end - aligned_start;
        if (total == 0) return;

        void *base = (char *)inst->region + aligned_start;

        /* Commit + make writable. If the commit charge limit is hit, fall
         * back silently — demand-paging will still serve future accesses. */
        void *committed = VirtualAlloc(base, (SIZE_T)total, MEM_COMMIT, PAGE_READWRITE);
        if (!committed) {
            fprintf(stderr, "[pmem_mmap] prefetch commit failed at %p (%llu MB): err=%lu — falling back\n",
                    base, (unsigned long long)(total / (1024 * 1024)),
                    (unsigned long)GetLastError());
            return;
        }

        HANDLE hFile = (HANDLE)file_backend_handle(inst->fb);
        if (!hFile || hFile == INVALID_HANDLE_VALUE) {
            fprintf(stderr, "[pmem_mmap] prefetch: bad file handle\n");
            return;
        }

        const uint64_t chunk = 4ULL * 1024 * 1024;
        uint64_t done = 0;
        while (done < total) {
            uint64_t n = (total - done > chunk) ? chunk : (total - done);
            OVERLAPPED ov = {0};
            uint64_t off = aligned_start + done;
            ov.Offset     = (DWORD)(off & 0xFFFFFFFF);
            ov.OffsetHigh = (DWORD)(off >> 32);
            DWORD bytes_read = 0;
            if (!ReadFile(hFile, (char *)base + done, (DWORD)n, &bytes_read, &ov)) {
                fprintf(stderr, "[pmem_mmap] prefetch ReadFile off=%llu len=%llu err=%lu\n",
                        (unsigned long long)off, (unsigned long long)n,
                        (unsigned long)GetLastError());
                break;
            }
            done += bytes_read;
            if (bytes_read < n) break;
        }
        fprintf(stderr, "[pmem_mmap] prefetch region=%d off=%llu len=%llu MB done=%llu MB\n",
                i, (unsigned long long)aligned_start,
                (unsigned long long)(total / (1024 * 1024)),
                (unsigned long long)(done / (1024 * 1024)));
        return;
    }
}

#endif /* _WIN32 */

#ifdef __APPLE__
/*
 * macOS path: file_backend → cache_manager → Mach exception handler.
 * Mirrors the Windows path but uses mach_create() instead of seh_create(),
 * and posix_memalign instead of _aligned_malloc.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

#include "../cache.h"
#include "../include/backend.h"
#include "../include/mach_frontend.h"
#include "pmem_mmap.h"
#include "tq_backend.h"

#define PMEM_DEFAULT_CACHE_MB  512
#define PMEM_MAX_REGIONS       16

typedef struct {
    file_backend_t  *fb;
    cache_manager_t *cm;
    tq_backend_t    *tqb;
    void            *region;
    void            *dram_buffer;
    uint64_t         file_size;
    uint32_t         cache_mb;
} pmem_instance_t;

static struct {
    pmem_instance_t  instances[PMEM_MAX_REGIONS];
    int              n_instances;
} g_pmem_mmap;

void *pmem_mmap_create(const char *path, uint64_t file_size, uint32_t cache_mb) {
    if (g_pmem_mmap.n_instances >= PMEM_MAX_REGIONS) {
        fprintf(stderr, "[pmem_mmap] Max regions (%d) reached\n", PMEM_MAX_REGIONS);
        return NULL;
    }

    if (cache_mb == 0) {
        const char *env = getenv("PMEM_CACHE_MB");
        if (env) cache_mb = (uint32_t)atoi(env);
        if (cache_mb == 0) cache_mb = PMEM_DEFAULT_CACHE_MB;
    }

    uint32_t per_region_cache_mb = cache_mb;
    if (g_pmem_mmap.n_instances > 0) {
        per_region_cache_mb = cache_mb / 10;
        if (per_region_cache_mb < 32) per_region_cache_mb = 32;
    }

    printf("[pmem_mmap] Opening %s (%.1f MB model, %u MB cache) [region %d]\n",
           path, file_size / (1024.0 * 1024.0), per_region_cache_mb,
           g_pmem_mmap.n_instances + 1);

    /* 1. Open file backend */
    file_backend_t *fb = file_backend_create(path, file_size);
    if (!fb) {
        fprintf(stderr, "[pmem_mmap] Failed to open file backend: %s\n", path);
        return NULL;
    }

    /* 2. Allocate DRAM cache buffer (page-aligned) */
    uint64_t cache_bytes = (uint64_t)per_region_cache_mb * 1024 * 1024;
    if (cache_bytes > file_size)
        cache_bytes = file_size;

    void *dram_buffer = NULL;
    if (posix_memalign(&dram_buffer, 4096, (size_t)cache_bytes) != 0 || !dram_buffer) {
        fprintf(stderr, "[pmem_mmap] Failed to allocate %u MB DRAM buffer\n", per_region_cache_mb);
        file_backend_destroy(fb);
        return NULL;
    }
    memset(dram_buffer, 0, (size_t)cache_bytes);

    /* 3. Configure cache engine */
    tier_config_t cfg;
    tier_config_defaults(&cfg);
    cfg.cache_size_bytes = cache_bytes;
    cfg.total_size_bytes = file_size;
    cfg.page_size        = 4096;
    cfg.page_shift       = 12;
    cfg.backend          = file_backend_ops(fb);
    cfg.dram_buffer      = dram_buffer;
    cfg.enable_prefetch  = true;
    cfg.enable_tinylfu   = true;

    cache_manager_t *cm = cache_create(&cfg);
    if (!cm) {
        fprintf(stderr, "[pmem_mmap] Failed to create cache manager\n");
        free(dram_buffer);
        file_backend_destroy(fb);
        return NULL;
    }

    /* 4. Create signal-based fault region.
     * Pass the file backend's fd for direct pread in the signal handler. */

    /* TurboQuant KV cache compression — set PMEM_TURBOQUANT=1 to enable.
     * Wraps file backend with transparent 4-bit/3-bit quantization.
     * ~5x compression, 0.996 cosine similarity, <1μs overhead per page. */
    tq_backend_t *tqb = NULL;
    {
        const char *tq_env = getenv("PMEM_TURBOQUANT");
        if (tq_env && atoi(tq_env) > 0) {
            tq_tier_config_t tq_cfg = {
                .bits = 4, .head_dim = 128, .seed = 42,
                .compress_dram = 1, .dram_bits = 4,
                .nand_bits = (atoi(tq_env) == 3) ? 3 : 4,
            };
            backend_ops_t raw_ops = file_backend_ops(fb);
            tqb = tq_backend_create(&raw_ops, &tq_cfg, cfg.page_size);
            if (tqb) {
                cfg.backend = tq_backend_ops(tqb);
                fprintf(stderr, "[pmem_mmap] TurboQuant ON (DRAM=%d-bit, NAND=%d-bit)\n",
                        tq_cfg.dram_bits, tq_cfg.nand_bits);
            }
        }
    }

    int backing_fd = file_backend_fd(fb);
    void *region = mach_create(cm, file_size, backing_fd);
    if (!region) {
        fprintf(stderr, "[pmem_mmap] Failed to create Mach exception region\n");
        cache_destroy(cm);
        free(dram_buffer);
        file_backend_destroy(fb);
        return NULL;
    }

    pmem_instance_t *inst = &g_pmem_mmap.instances[g_pmem_mmap.n_instances];
    inst->fb          = fb;
    inst->cm          = cm;
    inst->tqb         = tqb;
    inst->region      = region;
    inst->dram_buffer = dram_buffer;
    inst->file_size   = file_size;
    inst->cache_mb    = per_region_cache_mb;
    g_pmem_mmap.n_instances++;

    printf("[pmem_mmap] Ready: region=%p, cache=%u MB / %.1f MB model (%.0f%%)\n",
           region, per_region_cache_mb, file_size / (1024.0 * 1024.0),
           100.0 * cache_bytes / file_size);

    return region;
}

void pmem_mmap_print_stats(void) {
    if (g_pmem_mmap.n_instances == 0) return;

    uint64_t total_accesses = 0, total_hits = 0, total_misses = 0;
    uint64_t total_evictions = 0, total_rejected = 0;
    uint64_t faults = mach_faults_handled();

    printf("\n[pmem_mmap] === Cache Statistics (%d region%s) ===\n",
           g_pmem_mmap.n_instances, g_pmem_mmap.n_instances > 1 ? "s" : "");

    for (int i = 0; i < g_pmem_mmap.n_instances; i++) {
        pmem_instance_t *inst = &g_pmem_mmap.instances[i];
        if (!inst->cm) continue;
        tier_stats_t *s = &inst->cm->stats;
        total_accesses += s->total_accesses;
        total_hits     += s->dram_hits;
        total_misses   += s->nand_misses;
        total_evictions += s->evictions;
        total_rejected += s->admissions_rejected;
    }

    double hit_rate = total_accesses > 0 ? 100.0 * total_hits / total_accesses : 0.0;
    printf("  Total accesses:   %llu\n", (unsigned long long)total_accesses);
    printf("  DRAM hits:        %llu (%.1f%%)\n", (unsigned long long)total_hits, hit_rate);
    printf("  NAND misses:      %llu\n", (unsigned long long)total_misses);
    printf("  Evictions:        %llu\n", (unsigned long long)total_evictions);
    printf("  TinyLFU rejected: %llu\n", (unsigned long long)total_rejected);
    printf("  Mach faults:      %llu\n", (unsigned long long)faults);
    printf("[pmem_mmap] ========================\n\n");
}

void pmem_mmap_destroy(void) {
    if (g_pmem_mmap.n_instances == 0) return;

    pmem_mmap_print_stats();
    mach_destroy();

    for (int i = 0; i < g_pmem_mmap.n_instances; i++) {
        pmem_instance_t *inst = &g_pmem_mmap.instances[i];
        if (inst->cm)
            cache_destroy(inst->cm);
        if (inst->dram_buffer)
            free(inst->dram_buffer);
        if (inst->fb)
            file_backend_destroy(inst->fb);
    }

    memset(&g_pmem_mmap, 0, sizeof(g_pmem_mmap));
    printf("[pmem_mmap] Cleanup complete\n");
}

void pmem_mmap_prefetch(void *addr, uint64_t offset, uint64_t length) {
    /* Find which instance this address belongs to and use its backing fd */
    void *target = (char *)addr + offset;
    for (int i = 0; i < g_pmem_mmap.n_instances; i++) {
        pmem_instance_t *inst = &g_pmem_mmap.instances[i];
        uint64_t start = (uint64_t)inst->region;
        uint64_t end = start + inst->file_size;
        if ((uint64_t)target >= start && (uint64_t)target < end) {
            /* Found the region — read sequentially from backing file */
            uint64_t region_off = (uint64_t)target - start;
            uint64_t page_size = (uint64_t)sysconf(_SC_PAGESIZE);
            uint64_t aligned_start = (region_off / page_size) * page_size;
            uint64_t aligned_end = ((region_off + length + page_size - 1) / page_size) * page_size;
            if (aligned_end > inst->file_size) aligned_end = inst->file_size;
            uint64_t total = aligned_end - aligned_start;
            void *base = (char *)inst->region + aligned_start;
            int fd = file_backend_fd(inst->fb);

            mprotect(base, total, PROT_READ | PROT_WRITE);

            uint64_t chunk = 4 * 1024 * 1024;
            uint64_t done = 0;
            while (done < total) {
                uint64_t n = (total - done > chunk) ? chunk : (total - done);
                pread(fd, (char *)base + done, n, (off_t)(aligned_start + done));
                done += n;
            }
            return;
        }
    }
}

void *pmem_mmap_native_range(int region_idx, uint64_t offset, uint64_t length) {
    if (region_idx < 0 || region_idx >= g_pmem_mmap.n_instances) return NULL;
    pmem_instance_t *inst = &g_pmem_mmap.instances[region_idx];
    int fd = file_backend_fd(inst->fb);
    if (fd < 0) return NULL;
    return mach_native_range(fd, offset, length);
}

#endif /* __APPLE__ */

/* ── Linux / generic stubs ───────────────────────────────────��────────────── */
#if !defined(__APPLE__) && !defined(_WIN32)

#include <sys/mman.h>
#include <stdint.h>
#include <stddef.h>

void pmem_mmap_prefetch(void *addr, uint64_t offset, uint64_t length) {
    /* On Linux with userfaultfd, just hint the kernel to prefault pages */
    void *target = (char *)addr + offset;
    madvise(target, (size_t)length, MADV_WILLNEED);
}

void *pmem_mmap_native_range(int region_idx, uint64_t offset, uint64_t length) {
    (void)region_idx; (void)offset; (void)length;
    return NULL; /* Not supported on Linux — Metal-only feature */
}

#endif /* !__APPLE__ && !_WIN32 */

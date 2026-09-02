/*
 * file_backend.c — file-backed I/O backend (prototype stand-in for SPDK).
 *
 * Provides synchronous offset-based I/O to a regular file.  Identical
 * interface to what spdk_backend.c will expose so the rest of the prototype
 * (cache.c, fuse_frontend.c) does not change when swapping backends.
 *
 * Compiles on both Linux (pread/pwrite) and Windows (ReadFile/WriteFile
 * with OVERLAPPED offsets).
 */
#include "../include/backend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <fcntl.h>
#  include <unistd.h>
#  include <errno.h>
#  include <sys/types.h>
#  include <sys/stat.h>
#endif

struct file_backend {
#ifdef _WIN32
    HANDLE   hFile;
#else
    int      fd;
#endif
    uint64_t total_bytes;
    char     path[4096];
};

/* ---- backend_ops_t callbacks -------------------------------------------- */

#ifdef _WIN32

static int fb_read_page(void *ctx, uint64_t offset, void *buf, uint32_t len) {
    file_backend_t *fb = (file_backend_t *)ctx;
    OVERLAPPED ov = {0};
    ov.Offset     = (DWORD)(offset & 0xFFFFFFFF);
    ov.OffsetHigh = (DWORD)(offset >> 32);
    DWORD bytes_read = 0;
    if (!ReadFile(fb->hFile, buf, len, &bytes_read, &ov) || bytes_read != len) {
        fprintf(stderr, "[file_backend] ReadFile(%s, off=%llu, len=%u) read %lu: err=%lu\n",
                fb->path, (unsigned long long)offset, len,
                (unsigned long)bytes_read, (unsigned long)GetLastError());
        if (bytes_read < len)
            memset((uint8_t *)buf + bytes_read, 0, len - bytes_read);
        return -1;
    }
    return 0;
}

static int fb_write_page(void *ctx, uint64_t offset, const void *buf, uint32_t len) {
    file_backend_t *fb = (file_backend_t *)ctx;
    OVERLAPPED ov = {0};
    ov.Offset     = (DWORD)(offset & 0xFFFFFFFF);
    ov.OffsetHigh = (DWORD)(offset >> 32);
    DWORD bytes_written = 0;
    if (!WriteFile(fb->hFile, buf, len, &bytes_written, &ov) || bytes_written != len) {
        fprintf(stderr, "[file_backend] WriteFile(%s, off=%llu, len=%u) wrote %lu: err=%lu\n",
                fb->path, (unsigned long long)offset, len,
                (unsigned long)bytes_written, (unsigned long)GetLastError());
        return -1;
    }
    return 0;
}

#else /* Linux */

static int fb_read_page(void *ctx, uint64_t offset, void *buf, uint32_t len) {
    file_backend_t *fb = (file_backend_t *)ctx;
    ssize_t r = pread(fb->fd, buf, len, (off_t)offset);
    if (r != (ssize_t)len) {
        fprintf(stderr, "[file_backend] pread(%s, off=%lu, len=%u) returned %zd: %s\n",
                fb->path, (unsigned long)offset, len, r, strerror(errno));
        /* Zero-fill on short read (unwritten region) */
        if (r >= 0)
            memset((uint8_t *)buf + r, 0, len - (size_t)r);
        return -1;
    }
    return 0;
}

static int fb_write_page(void *ctx, uint64_t offset, const void *buf, uint32_t len) {
    file_backend_t *fb = (file_backend_t *)ctx;
    ssize_t w = pwrite(fb->fd, buf, len, (off_t)offset);
    if (w != (ssize_t)len) {
        fprintf(stderr, "[file_backend] pwrite(%s, off=%lu, len=%u) returned %zd: %s\n",
                fb->path, (unsigned long)offset, len, w, strerror(errno));
        return -1;
    }
    return 0;
}

#endif /* _WIN32 */

/* ---- lifecycle ----------------------------------------------------------- */

file_backend_t *file_backend_create(const char *path, uint64_t total_bytes) {
    file_backend_t *fb = calloc(1, sizeof(*fb));
    if (!fb) return NULL;

    snprintf(fb->path, sizeof(fb->path), "%s", path);

#ifdef _WIN32
    /* Open or create the backing file.
     * jac-llm: read-only access + permissive sharing so we can open a model
     * file that llama_file already holds. Sharing both READ and WRITE prevents
     * ERROR_SHARING_VIOLATION (32) when reopening an in-use GGUF.
     * For a writable scratch (NAND tier) backend, restore RDWR + OPEN_ALWAYS. */
    fb->hFile = CreateFileA(path,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
    if (fb->hFile == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "[file_backend] CreateFile(%s): err=%lu\n",
                path, (unsigned long)GetLastError());
        free(fb);
        return NULL;
    }

    /* Check existing file size */
    LARGE_INTEGER file_size;
    if (GetFileSizeEx(fb->hFile, &file_size) && file_size.QuadPart > 0) {
        if (total_bytes == 0)
            total_bytes = (uint64_t)file_size.QuadPart;
        if ((uint64_t)file_size.QuadPart != total_bytes) {
            fprintf(stderr, "[file_backend] WARNING: file %s is %llu bytes, "
                    "requested %llu — using file size\n",
                    path, (unsigned long long)file_size.QuadPart,
                    (unsigned long long)total_bytes);
            total_bytes = (uint64_t)file_size.QuadPart;
        }
        printf("[file_backend] Using existing file: %llu bytes (%.1f GB)\n",
               (unsigned long long)total_bytes, total_bytes / (1024.0 * 1024 * 1024));
    } else if (total_bytes > 0) {
        /* New/empty file — pre-size it */
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)total_bytes;
        if (!SetFilePointerEx(fb->hFile, li, NULL, FILE_BEGIN) ||
            !SetEndOfFile(fb->hFile)) {
            fprintf(stderr, "[file_backend] SetEndOfFile(%s, %llu): err=%lu\n",
                    path, (unsigned long long)total_bytes, (unsigned long)GetLastError());
            CloseHandle(fb->hFile);
            free(fb);
            return NULL;
        }
    } else {
        fprintf(stderr, "[file_backend] Cannot determine size for %s\n", path);
        CloseHandle(fb->hFile);
        free(fb);
        return NULL;
    }

#else /* Linux */

    /* O_CREAT|O_RDWR — create if absent, open for read+write */
    fb->fd = open(path, O_CREAT | O_RDWR, 0644);
    if (fb->fd < 0) {
        fprintf(stderr, "[file_backend] open(%s): %s\n", path, strerror(errno));
        free(fb);
        return NULL;
    }

    /* Check existing file size before any truncation */
    struct stat st;
    if (fstat(fb->fd, &st) == 0 && st.st_size > 0) {
        /* Existing file with data — use its size, never truncate */
        if (total_bytes == 0)
            total_bytes = (uint64_t)st.st_size;
        if ((uint64_t)st.st_size != total_bytes) {
            fprintf(stderr, "[file_backend] WARNING: file %s is %lu bytes, "
                    "requested %lu — using file size\n",
                    path, (unsigned long)st.st_size, (unsigned long)total_bytes);
            total_bytes = (uint64_t)st.st_size;
        }
        printf("[file_backend] Using existing file: %lu bytes (%.1f GB)\n",
               (unsigned long)total_bytes, total_bytes / (1024.0 * 1024 * 1024));
    } else if (total_bytes > 0) {
        /* New/empty file — pre-size it */
        if (ftruncate(fb->fd, (off_t)total_bytes) < 0) {
            fprintf(stderr, "[file_backend] ftruncate(%s, %lu): %s\n",
                    path, (unsigned long)total_bytes, strerror(errno));
            close(fb->fd);
            free(fb);
            return NULL;
        }
    } else {
        fprintf(stderr, "[file_backend] Cannot determine size for %s\n", path);
        close(fb->fd);
        free(fb);
        return NULL;
    }

#endif /* _WIN32 */

    fb->total_bytes = total_bytes;
    printf("[file_backend] Opened %s (%.1f GB)\n",
           path, total_bytes / (1024.0 * 1024 * 1024));
    return fb;
}

void file_backend_destroy(file_backend_t *fb) {
    if (!fb) return;
#ifdef _WIN32
    FlushFileBuffers(fb->hFile);
    CloseHandle(fb->hFile);
#else
    fsync(fb->fd);
    close(fb->fd);
#endif
    free(fb);
}

backend_ops_t file_backend_ops(file_backend_t *fb) {
    backend_ops_t ops;
    ops.ctx        = fb;
    ops.read_page  = fb_read_page;
    ops.write_page = fb_write_page;
    return ops;
}

uint64_t file_backend_capacity(const file_backend_t *fb) {
    return fb ? fb->total_bytes : 0;
}

int file_backend_fd(const file_backend_t *fb) {
#ifdef _WIN32
    return -1; /* Windows uses HANDLE, not fd */
#else
    return fb ? fb->fd : -1;
#endif
}

#ifdef _WIN32
/* jac-llm: expose the raw HANDLE so pmem_mmap_prefetch can do bulk
 * ReadFile directly into the SEH region without going page-by-page
 * through cache_manager. Mirrors the role of file_backend_fd on POSIX. */
void *file_backend_handle(const file_backend_t *fb) {
    return fb ? (void *)fb->hFile : NULL;
}
#endif

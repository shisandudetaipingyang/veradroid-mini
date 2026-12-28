/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vdprefetch — One-shot page-cache preloader for VeraDroid Mini (vmtouch-style).
 * Uses mmap() + mincore() to detect non-resident pages and prefetches only
 * missing contiguous ranges via safe pread() (zero SIGBUS risk if truncated,
 * zero background mlock resident daemon), honoring a strict RAM budget.
 */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define CHUNK_SIZE   (256UL * 1024UL)
#define MINCORE_WIN  (8UL * 1024UL * 1024UL)

static long mem_available_kb(void) {
    FILE *fp = fopen("/proc/meminfo", "r");
    if (!fp) return -1;
    char line[256];
    long avail = -1, memfree = 0, cached = 0, buffers = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "MemAvailable:", 13) == 0) {
            avail = strtol(line + 13, NULL, 10);
            break;
        } else if (strncmp(line, "MemFree:", 8) == 0) {
            memfree = strtol(line + 8, NULL, 10);
        } else if (strncmp(line, "Cached:", 7) == 0) {
            cached = strtol(line + 7, NULL, 10);
        } else if (strncmp(line, "Buffers:", 8) == 0) {
            buffers = strtol(line + 8, NULL, 10);
        }
    }
    fclose(fp);
    if (avail >= 0) return avail;
    return memfree + cached + buffers;
}

static size_t pread_range(int fd, uint64_t off, size_t len, char *buf) {
    size_t done = 0;
    while (done < len) {
        size_t want = len - done;
        if (want > CHUNK_SIZE) want = CHUNK_SIZE;
        ssize_t n;
        do {
            n = pread(fd, buf, want, (off_t)(off + done));
        } while (n < 0 && errno == EINTR);
        if (n <= 0) break;
        done += (size_t)n;
    }
    return done;
}

static size_t prefetch_file(const char *path, size_t remaining, long page_sz,
                            char *buf, unsigned char *vec, size_t vec_cap,
                            size_t *resident_out) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 0;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        close(fd);
        return 0;
    }

    uint64_t fsz = (uint64_t)st.st_size;
    size_t target = (fsz > (uint64_t)remaining) ? remaining : (size_t)fsz;
    if (target == 0) {
        close(fd);
        return 0;
    }

#ifdef POSIX_FADV_SEQUENTIAL
    (void)posix_fadvise(fd, 0, (off_t)target, POSIX_FADV_SEQUENTIAL);
#endif
#ifdef POSIX_FADV_WILLNEED
    (void)posix_fadvise(fd, 0, (off_t)target, POSIX_FADV_WILLNEED);
#endif

    size_t ps = (page_sz > 0) ? (size_t)page_sz : 4096UL;
    size_t read_total = 0;
    size_t res_total = 0;
    size_t win_max = vec_cap * ps;
    if (win_max == 0) win_max = CHUNK_SIZE;

    for (size_t off = 0; off < target; ) {
        size_t win_len = target - off;
        if (win_len > win_max) win_len = win_max;

        void *addr = mmap(NULL, win_len, PROT_READ, MAP_SHARED, fd, (off_t)off);
        if (addr == MAP_FAILED) {
            size_t got = pread_range(fd, (uint64_t)off, win_len, buf);
            read_total += got;
            if (got < win_len) break;
            off += win_len;
            continue;
        }

        size_t npages = (win_len + ps - 1UL) / ps;
        if (npages > vec_cap) npages = vec_cap;
        if (mincore(addr, win_len, vec) != 0) {
            munmap(addr, win_len);
            size_t got = pread_range(fd, (uint64_t)off, win_len, buf);
            read_total += got;
            if (got < win_len) break;
            off += win_len;
            continue;
        }
        munmap(addr, win_len);

        /* Fetch only contiguous runs of non-resident pages via safe pread(). */
        size_t p = 0;
        while (p < npages) {
            if (vec[p] & 1U) {
                size_t p_off = p * ps;
                size_t p_len = (p_off + ps <= win_len) ? ps : (win_len - p_off);
                res_total += p_len;
                p++;
                continue;
            }
            size_t start_p = p;
            while (p < npages && !(vec[p] & 1U)) p++;
            size_t run_off = start_p * ps;
            size_t run_end = p * ps;
            if (run_end > win_len) run_end = win_len;
            if (run_end > run_off) {
                size_t want = run_end - run_off;
                size_t got = pread_range(fd, (uint64_t)(off + run_off), want, buf);
                read_total += got;
                if (got < want) {
                    close(fd);
                    if (resident_out) *resident_out += res_total;
                    return read_total;
                }
            }
        }
        off += win_len;
    }

    close(fd);
    if (resident_out) *resident_out += res_total;
    return read_total;
}

int main(int argc, char **argv) {
    size_t budget_mb = 64;
    long min_avail_mb = 48;
    int i = 1;

    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            if (v > 0 && v <= 512) budget_mb = (size_t)v;
        } else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
            long v = strtol(argv[++i], NULL, 10);
            if (v >= 16 && v <= 512) min_avail_mb = v;
        } else if (strcmp(argv[i], "--mlock-mb") == 0 && i + 1 < argc) {
            i++;
            fprintf(stderr, "vdprefetch: --mlock-mb is deprecated and ignored (one-shot mode)\n");
        } else if (strcmp(argv[i], "--pidfile") == 0 && i + 1 < argc) {
            i++;
        } else {
            break;
        }
        i++;
    }

    if (i >= argc) return 0;

    long page_sz = sysconf(_SC_PAGESIZE);
    if (page_sz <= 0) page_sz = 4096L;
    size_t vec_cap = MINCORE_WIN / (size_t)page_sz;
    if (vec_cap == 0) vec_cap = 256;

    char *buf = (char *)malloc(CHUNK_SIZE);
    unsigned char *vec = (unsigned char *)malloc(vec_cap);
    if (!buf || !vec) {
        free(buf);
        free(vec);
        return 1;
    }

    size_t budget_bytes = budget_mb * 1024UL * 1024UL;
    size_t total_read = 0;
    size_t total_res = 0;
    int files_ok = 0;

    for (; i < argc && (total_read + total_res) < budget_bytes; i++) {
        long avail_kb = mem_available_kb();
        if (avail_kb >= 0 && avail_kb < min_avail_mb * 1024L) {
            break;
        }
        size_t res = 0;
        size_t got = prefetch_file(argv[i], budget_bytes - (total_read + total_res),
                                   page_sz, buf, vec, vec_cap, &res);
        if (got > 0 || res > 0) {
            total_read += got;
            total_res += res;
            files_ok++;
        }
    }

    free(vec);
    free(buf);
    printf("vdprefetch: %d files, %lu KB read (%lu KB already resident)\n",
           files_ok, (unsigned long)(total_read / 1024UL),
           (unsigned long)(total_res / 1024UL));
    fflush(stdout);
    return 0;
}

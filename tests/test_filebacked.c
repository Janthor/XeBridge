// src/unix/filebacked.h over an image loaded the way Wine loads a DLL with 512-byte file alignment (header mapped from the
// file, sections read into anonymous memory). Run by test_filebacked.py.
//   test_filebacked DIR            made-up DLL in DIR: what is replaced, what is kept, and each failure
//   test_filebacked DIR FILE.dll   how much of a real DLL is backed by the side file (relocations applied), and how long
//                                  making and reusing it takes
#define _GNU_SOURCE
#include <assert.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <time.h>
#include "../src/unix/filebacked.h"

#define P ((int)FB_PAGE)
enum { IMAGE = 12 * P, FILE_SIZE = 0x400 + 10 * P };
// .text: all equal. .rdata: one page "relocated". .data: writable
static const struct { uint32_t va, vsize, raw, rsize; int prot; } SEC[] = {
    {1 * P, 3 * P, 0x400, 3 * P, PROT_READ | PROT_EXEC},
    {4 * P, 5 * P - 0x100, 0x400 + 3 * P, 5 * P, PROT_READ},
    {10 * P, 2 * P, 0x400 + 8 * P, 2 * P, PROT_READ | PROT_WRITE}};

static char g_dll[PATH_MAX], g_pages[PATH_MAX + 64], g_cache[PATH_MAX], g_msg[PATH_MAX + 160];

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

static void write_file(const char *path, const void *d, size_t n) {
    unlink(path);
    FILE *f = fopen(path, "w");
    assert(f && fwrite(d, 1, n, f) == n && !fclose(f));
}

static void make_dll(unsigned seed) {
    static uint8_t d[FILE_SIZE];
    srand(seed);
    for (int i = 0; i < FILE_SIZE; i++) d[i] = rand();
    memset(d, 0, 0x400);
    uint8_t *pe = d + 0x80, *o = pe + 24, *s = o + 240;
    memcpy(d, "MZ", 2);
    put32(d + 0x3c, 0x80);
    put32(pe, 0x4550);
    put16(pe + 6, 3);
    put16(pe + 20, 240);
    put16(o, 0x20b);
    put32(o + 56, IMAGE);
    for (int i = 0; i < 3; i++, s += 40)
        put32(s + 8, SEC[i].vsize), put32(s + 12, SEC[i].va), put32(s + 16, SEC[i].rsize), put32(s + 20, SEC[i].raw);
    write_file(g_dll, d, sizeof d);
}

static uint8_t *load(void) {
    int fd = open(g_dll, O_RDONLY);
    uint8_t *m = mmap(NULL, IMAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(fd >= 0 && m != MAP_FAILED);
    assert(mmap(m, P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 0) == m);
    memset(m + 0x400, 0, P - 0x400);
    for (int i = 0; i < 3; i++) {
        uint32_t n = SEC[i].rsize < SEC[i].vsize ? SEC[i].rsize : (SEC[i].vsize + P - 1) / P * P;
        assert(pread(fd, m + SEC[i].va, n, SEC[i].raw) == (ssize_t)n);
    }
    close(fd);
    m[6 * P + 24] ^= 0x5a; // a relocation
    assert(!mprotect(m, P, PROT_READ));
    for (int i = 0; i < 3; i++) assert(!mprotect(m + SEC[i].va, (SEC[i].vsize + P - 1) / P * P, SEC[i].prot));
    return m;
}

static struct fb_map at(const void *a) {
    struct fb_map m;
    FILE *f = fopen("/proc/self/maps", "r");
    assert(f);
    while (fb_next(f, &m))
        if ((uint64_t)a >= m.lo && (uint64_t)a < m.hi) {
            fclose(f);
            return m;
        }
    assert(!"not mapped");
    return m;
}

static int ends(const char *s, const char *end) {
    size_t a = strlen(s), b = strlen(end);
    return a >= b && !strcmp(s + a - b, end);
}

// Loads, backs, and checks that the content and every protection are as before; pages in `file` (a bit per page) must
// now come from the side file, the others must be as load() left them
static void check(unsigned file, const char *what) {
    static uint8_t before[IMAGE];
    static char perm[IMAGE / P][5];
    uint8_t *m = load();
    memcpy(before, m, IMAGE);
    for (int i = 1; i < IMAGE / P; i++) memcpy(perm[i], at(m + i * P).perm, 5);
    file_back((uint64_t)m, g_msg, sizeof g_msg);
    printf("%s: %s\n", what, g_msg);
    assert(!memcmp(before, m, IMAGE));
    assert(ends(at(m).path, "/libfake.dll"));
    for (int i = 1; i < IMAGE / P; i++) {
        struct fb_map now = at(m + i * P);
        assert(!strcmp(now.perm, perm[i]));
        if (file >> i & 1)
            assert(ends(now.path, "/libfake.dll.pages") && now.off + ((uint64_t)(m + i * P) - now.lo) == (uint64_t)i * P);
        else
            assert(!now.inode);
    }
    munmap(m, IMAGE);
}

// the real DLL at g_dll, as Wine would have it after relocating it
static uint8_t *load_real(const uint8_t *d, uint32_t image) {
    uint8_t *m = mmap(NULL, image, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int fd = open(g_dll, O_RDONLY);
    assert(m != MAP_FAILED && mmap(m, P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 0) == m);
    close(fd);
    const uint8_t *pe = d + fb_u32(d + 0x3c), *s0 = pe + 24 + fb_u16(pe + 20);
    for (int i = 0; i < fb_u16(pe + 6); i++) {
        const uint8_t *s = s0 + 40 * i;
        uint32_t vsize = fb_u32(s + 8), va = fb_u32(s + 12), n = fb_u32(s + 16), raw = fb_u32(s + 20);
        if (vsize && n > (vsize + P - 1) / P * P) n = (vsize + P - 1) / P * P;
        if (raw) memcpy(m + va, d + raw, n);
    }
    // any delta: what counts is that relocated pointers differ from the file's
    uint32_t rva = fb_u32(pe + 24 + 112 + 40), left = fb_u32(pe + 24 + 112 + 44);
    for (uint8_t *b = m + rva; left >= 8 && fb_u32(b + 4) >= 8 && fb_u32(b + 4) <= left;) {
        uint32_t page = fb_u32(b), len = fb_u32(b + 4);
        for (uint32_t k = 8; k + 2 <= len; k += 2) {
            uint16_t e = fb_u16(b + k);
            if (e >> 12 == 10) {
                uint64_t v;
                memcpy(&v, m + page + (e & 0xfff), 8);
                v += 0x10000000;
                memcpy(m + page + (e & 0xfff), &v, 8);
            }
        }
        b += len, left -= len;
    }
    for (int i = 0; i < fb_u16(pe + 6); i++) {
        const uint8_t *s = s0 + 40 * i;
        uint32_t vsize = fb_u32(s + 8), va = fb_u32(s + 12), n = fb_u32(s + 16), flags = fb_u32(s + 36);
        int prot = PROT_READ | (flags & 0x80000000 ? PROT_WRITE : 0) | (flags & 0x20000000 ? PROT_EXEC : 0);
        assert(!mprotect(m + va, ((vsize ? vsize : n) + P - 1) / P * (size_t)P, prot));
    }
    return m;
}

// Makes the side file, then reuses it, out of the page cache and in it
static void real(const char *path) {
    FILE *f = fopen(path, "r");
    assert(f && !fseek(f, 0, SEEK_END));
    long size = ftell(f);
    uint8_t *d = malloc(size);
    rewind(f);
    assert(d && fread(d, 1, size, f) == (size_t)size && !fclose(f));
    uint32_t image = fb_image_size(d, size);
    assert(image);
    write_file(g_dll, d, size);
    static const char *const run[] = {"made", "reused, not in the page cache", "reused, cached"};
    for (int r = 0; r < 3; r++) {
        uint8_t *m = load_real(d, image), *before = malloc(image);
        assert(before);
        memcpy(before, m, image);
        if (r == 1) {
            int fd = open(g_pages, O_RDONLY);
            assert(fd >= 0 && !posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) && !close(fd));
        }
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        file_back((uint64_t)m, g_msg, sizeof g_msg);
        clock_gettime(CLOCK_MONOTONIC, &t1);
        assert(!memcmp(before, m, image));
        unsigned backed = 0, differ = 0, writable = 0;
        for (uint32_t a = 0; a < image; a += P) {
            struct fb_map now = at(m + a);
            if (ends(now.path, ".dll.pages")) backed++;
            else if (!now.inode && now.perm[1] == 'w') writable++;
            else if (!now.inode) differ++;
        }
        printf("%s, %.1f ms: %s\n  pages of %u: %u backed, %u differ, %u writable, %u the header's\n", run[r],
               (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6, g_msg, image / P, backed, differ,
               writable, image / P - backed - differ - writable);
        free(before);
        munmap(m, image);
    }
    free(d);
}

int main(int argc, char **argv) {
    assert(argc >= 2);
    char rt[PATH_MAX];
    snprintf(rt, sizeof rt, "%s/rt", argv[1]);
    snprintf(g_cache, sizeof g_cache, "%s/cache", argv[1]);
    snprintf(g_dll, sizeof g_dll, "%s/libfake.dll", rt);
    snprintf(g_pages, sizeof g_pages, "%s/pages/libfake.dll.pages", g_cache);
    assert(!mkdir(rt, 0755));
    if (argc > 2) {
        snprintf(g_dll, sizeof g_dll, "%s/%s", rt, strrchr(argv[2], '/') ? strrchr(argv[2], '/') + 1 : argv[2]);
        snprintf(g_pages, sizeof g_pages, "%s/pages/%s.pages", g_cache, strrchr(g_dll, '/') + 1);
        real(argv[2]);
        return 0;
    }
    // pages 1-3 are .text, 4-8 .rdata (6 relocated), 9 in no section (left writable), 10-11 .data
    const unsigned all = 1u << 1 | 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 7 | 1u << 8;
    make_dll(1);
    check(all, "first load");
    struct stat st, again;
    assert(!stat(g_pages, &st) && st.st_size == IMAGE);
    check(all, "second load");
    assert(!stat(g_pages, &again) && again.st_ino == st.st_ino); // not made again

    // already backed: nothing more to do; and a write (VirtualProtect by Wine) stays private to the process
    uint8_t *m = load();
    file_back((uint64_t)m, g_msg, sizeof g_msg);
    file_back((uint64_t)m, g_msg, sizeof g_msg);
    assert(strstr(g_msg, ": 0.00 MiB now backed"));
    uint8_t was = m[4 * P];
    assert(!mprotect(m + 4 * P, P, PROT_READ | PROT_WRITE));
    m[4 * P] = was ^ 1;
    munmap(m, IMAGE);
    check(all, "after a write by another load");

    // a byte of page 5 changed in the side file, its date put back: that page is not taken from it
    struct timespec t[2] = {{.tv_nsec = UTIME_OMIT}, st.st_mtim};
    uint8_t byte;
    assert(!chmod(g_pages, 0600));
    int fd = open(g_pages, O_RDWR);
    assert(fd >= 0 && pread(fd, &byte, 1, 5 * P + 7) == 1);
    byte ^= 0xff;
    assert(pwrite(fd, &byte, 1, 5 * P + 7) == 1 && !futimens(fd, t) && !close(fd));
    check(all & ~(1u << 5), "tampered side file");

    assert(!truncate(g_pages, 3 * P));
    check(all, "incomplete side file");
    assert(!stat(g_pages, &again) && again.st_size == IMAGE);

    make_dll(2);
    check(all, "the DLL changed");

    // no room to write it (as with a full disk)
    signal(SIGXFSZ, SIG_IGN);
    struct rlimit old, small = {P, RLIM_INFINITY};
    assert(!getrlimit(RLIMIT_FSIZE, &old));
    small.rlim_max = old.rlim_max;
    make_dll(3);
    assert(!unlink(g_pages) && !setrlimit(RLIMIT_FSIZE, &small));
    fflush(stdout);
    check(0, "no room");
    assert(!setrlimit(RLIMIT_FSIZE, &old));
    char dir[PATH_MAX + 16];
    snprintf(dir, sizeof dir, "%s/pages", g_cache);
    assert(!rmdir(dir)); // no file and no part of one left

    // the folder cannot be made (a file is in its place; works as root too)
    assert(!rmdir(g_cache));
    write_file(g_cache, "", 0);
    check(0, "no folder");
    puts("test_filebacked: OK");
    return 0;
}

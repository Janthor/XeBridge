// Wine maps a section of a DLL from its file only when the section's file offset is page-aligned. Intel's DLLs align to
// 512 bytes, so Wine read()s them whole (~96 MiB) into anonymous memory, which cannot leave RAM. file_back() writes a side
// file <package>/cache/pages/<dll>.pages with the same bytes at file offset == RVA, and replaces each page of the loaded
// image that is identical to it by a private mapping of it: the kernel then loads it on use and may drop it again.
// Nothing Intel wrote changes: the DLL is only read, a page is replaced only by an equal one and keeps its protection.
// Pages that differ (relocations, imports) and writable pages (another thread may be writing) stay as they are.
// On any failure the memory stays as Wine left it.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define FB_PAGE 4096u // x86_64 only

static uint32_t fb_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t fb_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

// one line of /proc/self/maps; path is "" for anonymous memory
struct fb_map { uint64_t lo, hi, off, inode; char perm[5], path[PATH_MAX]; };
static int fb_next(FILE *f, struct fb_map *m) {
    char line[PATH_MAX + 128];
    int at = 0;
    if (!fgets(line, sizeof line, f)) return 0;
    line[strcspn(line, "\n")] = 0;
    if (sscanf(line, "%lx-%lx %4s %lx %*s %lu %n", &m->lo, &m->hi, m->perm, &m->off, &m->inode, &at) < 5) return 0;
    snprintf(m->path, sizeof m->path, "%s", line + at);
    return 1;
}

// SizeOfImage of the PE file, 0 if its headers do not fit in it
static uint32_t fb_image_size(const uint8_t *d, uint64_t size) {
    if (size < 0x40 || d[0] != 'M' || d[1] != 'Z') return 0;
    uint64_t pe = fb_u32(d + 0x3c);
    if (pe + 24 + 60 > size || fb_u32(d + pe) != 0x4550) return 0;
    if (pe + 24 + fb_u16(d + pe + 20) + 40ull * fb_u16(d + pe + 6) > size) return 0;
    uint32_t image = fb_u32(d + pe + 24 + 56);
    return image % FB_PAGE || image > 1u << 30 ? 0 : image;
}

// Written whole under a temporary name, then renamed, and never changed in place: a process that has an older one mapped
// keeps it. The DLL's mtime goes on it, to tell it is of this DLL.
static int fb_write(const char *out, const uint8_t *d, const struct stat *dll, uint32_t image) {
    char tmp[PATH_MAX + 32];
    snprintf(tmp, sizeof tmp, "%s.%d", out, (int)getpid());
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0400);
    if (fd < 0) return 0;
    int ok = !ftruncate(fd, image);
    const uint8_t *pe = d + fb_u32(d + 0x3c), *s = pe + 24 + fb_u16(pe + 20);
    for (int i = 0; ok && i < fb_u16(pe + 6); i++, s += 40) {
        uint64_t vsize = fb_u32(s + 8), va = fb_u32(s + 12), n = fb_u32(s + 16), raw = fb_u32(s + 20);
        uint64_t most = (vsize + FB_PAGE - 1) / FB_PAGE * FB_PAGE; // what Wine reads of a section
        if (vsize && n > most) n = most;
        if (!raw || raw >= (uint64_t)dll->st_size) continue;
        if (n > dll->st_size - raw) n = dll->st_size - raw;
        ok = va + n <= image && pwrite(fd, d + raw, n, va) == (ssize_t)n;
    }
    struct timespec t[2] = {{.tv_nsec = UTIME_OMIT}, dll->st_mtim};
    // (fsync: after a power cut, a file of the right size and date but full of zeros would stay, and match nothing)
    ok = ok && !futimens(fd, t) && !fsync(fd);
    ok = !close(fd) && ok && !rename(tmp, out);
    if (!ok) { int e = errno; unlink(tmp); errno = e; }
    return ok;
}

// the side file, if it is a whole one made from this DLL
static int fb_open(const char *out, const struct stat *dll, uint32_t image) {
    int fd = open(out, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == image && st.st_mtim.tv_sec == dll->st_mtim.tv_sec &&
        st.st_mtim.tv_nsec == dll->st_mtim.tv_nsec)
        return fd;
    if (fd >= 0) close(fd);
    return -1;
}

// base: a module Wine has loaded. Writes one line about what was done into msg
static void file_back(uint64_t base, char *msg, size_t len) {
    struct fb_map m;
    char dll[PATH_MAX] = "", dir[PATH_MAX], out[PATH_MAX];
    FILE *f = fopen("/proc/self/maps", "re");
    while (f && !*dll && fb_next(f, &m))
        if (m.lo == base && !m.off && m.path[0] == '/') snprintf(dll, sizeof dll, "%s", m.path);
    if (f) fclose(f);
    const char *name = strrchr(dll, '/');
    name = name ? name + 1 : "?";
    if (!*dll) { snprintf(msg, len, "pages: no file is mapped at %#lx, left in memory", base); return; }

    // <package>/rt/<dll> -> <package>/cache/pages
    snprintf(dir, sizeof dir, "%s", dll);
    for (int i = 0; i < 2; i++) { char *s = strrchr(dir, '/'); if (s) *s = 0; }
    size_t n = strlen(dir);
    snprintf(dir + n, sizeof dir - n, "/cache");
    mkdir(dir, 0755);
    n = strlen(dir);
    snprintf(dir + n, sizeof dir - n, "/pages");
    mkdir(dir, 0755);
    if (snprintf(out, sizeof out, "%s/%s.pages", dir, name) >= (int)sizeof out) {
        snprintf(msg, len, "pages: %s: path too long, left in memory", name);
        return;
    }

    struct stat st;
    int src = open(dll, O_RDONLY | O_CLOEXEC), fd = -1;
    uint8_t *d = MAP_FAILED, *view = MAP_FAILED;
    uint32_t image = 0;
    if (src >= 0 && !fstat(src, &st) && st.st_size > 0) d = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, src, 0);
    if (src >= 0) close(src);
    if (d != MAP_FAILED) image = fb_image_size(d, st.st_size);
    if (image && (fd = fb_open(out, &st, image)) < 0 && fb_write(out, d, &st, image)) fd = fb_open(out, &st, image);
    if (fd < 0) snprintf(msg, len, "pages: %s: cannot make %s (%s), left in memory", name, out, strerror(errno));
    if (d != MAP_FAILED) munmap(d, st.st_size);
    if (fd < 0) return;

    // PROT_EXEC: a noexec file system must fail here, not over the image
    view = mmap(NULL, image, PROT_READ, MAP_PRIVATE, fd, 0);
    void *probe = mmap(NULL, FB_PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0);
    if (view == MAP_FAILED || probe == MAP_FAILED) {
        snprintf(msg, len, "pages: %s: cannot map %s (%s), left in memory", name, out, strerror(errno));
        goto done;
    }

    // listed first: replacing pages changes the maps. A freshly loaded image has a few such ranges, one per protection
    struct { uint64_t lo, hi; int prot; } r[64];
    int nr = 0;
    f = fopen("/proc/self/maps", "re");
    while (f && nr < 64 && fb_next(f, &m)) {
        if (m.inode || m.perm[0] != 'r' || m.perm[1] == 'w' || m.perm[3] != 'p') continue;
        uint64_t lo = m.lo > base ? m.lo : base, hi = m.hi < base + image ? m.hi : base + image;
        if (lo >= hi) continue;
        r[nr].lo = lo, r[nr].hi = hi, r[nr++].prot = PROT_READ | (m.perm[2] == 'x' ? PROT_EXEC : 0);
    }
    if (f) fclose(f);

    uint64_t mapped = 0, kept = 0, failed = 0;
    for (int i = 0; i < nr; i++)
        for (uint64_t a = r[i].lo, e; a < r[i].hi; a = e) {
            int same = !memcmp((void *)a, view + (a - base), FB_PAGE);
            for (e = a + FB_PAGE; e < r[i].hi && same == !memcmp((void *)e, view + (e - base), FB_PAGE); e += FB_PAGE) {}
            if (!same) kept += e - a;
            // atomic for the other threads. The kernel refuses (map count, memory) before it unmaps anything
            else if (mmap((void *)a, e - a, r[i].prot, MAP_PRIVATE | MAP_FIXED, fd, a - base) == MAP_FAILED) failed += e - a;
            else mapped += e - a;
        }
    snprintf(msg, len, "pages: %s: %.2f MiB now backed by %s, %.2f MiB differ and stay, %.2f MiB failed", name,
             mapped / 1048576.0, out, kept / 1048576.0, failed / 1048576.0);
done:
    if (view != MAP_FAILED) munmap(view, image);
    if (probe != MAP_FAILED) munmap(probe, FB_PAGE);
    close(fd);
}

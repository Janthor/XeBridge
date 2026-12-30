#define _GNU_SOURCE
// xessb_unix.so: the Wine unixlib of xessb_unix.dll. Wine's PE side reaches it through __wine_unix_call, which is what makes
// native code legal there: Wine runs PE threads with syscall user dispatch on, and a native call from PE code that did a
// syscall of its own (a futex, a close, an ioctl of the GPU driver) would be taken for an NT syscall. Everything that
// runs native code on a Wine thread goes through entry 0.
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <dlfcn.h>
#include <link.h>
#include <elf.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "filebacked.h"
typedef int32_t (*unixlib_entry_t)(void *);
typedef struct req req;
typedef struct tbl { req *(*wait_req)(void); void (*complete)(req *); void (*log)(const char *); void *gipa; } tbl;
static tbl *T(void) { static tbl *t; if (!t) t = (tbl *)(uintptr_t)strtoull(getenv("XESSB_TBL"), NULL, 16); return t; }

struct ncall { void *fn; uint64_t a[16]; float f[8]; uint64_t ret; };
typedef uint64_t (*fn16)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                         uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, float, float, float, float, float, float, float, float);
// ints take rdi..r9 then the stack in order, floats xmm0..7, whatever the order of the C parameters: one signature fits any callee
static int32_t e_call(void *p) {
    struct ncall *c = p;
    c->ret = ((fn16)c->fn)(c->a[0], c->a[1], c->a[2], c->a[3], c->a[4], c->a[5], c->a[6], c->a[7], c->a[8], c->a[9], c->a[10], c->a[11],
                           c->a[12], c->a[13], c->a[14], c->a[15], c->f[0], c->f[1], c->f[2], c->f[3], c->f[4], c->f[5], c->f[6], c->f[7]);
    return 0;
}
static int32_t e_wait(void *p) { *(req **)p = T()->wait_req(); return 0; }
static int32_t e_done(void *p) { T()->complete(*(req **)p); return 0; }
static int32_t e_log(void *p) { T()->log((const char *)p); return 0; }
// NT handle -> unix fd (a Wine handle exported by vkd3d/winevulkan becomes an fd the game's own device can import)
struct h2fd { uint64_t handle; int32_t fd; int32_t status; };
static int32_t e_h2fd(void *p) {
    struct h2fd *a = p; static int32_t (*f)(void *, unsigned, int *, unsigned *);
    if (!f) f = dlsym(RTLD_DEFAULT, "wine_server_handle_to_fd");
    a->fd = -1; if (!f) { a->status = -2; return 0; }
    a->status = f((void *)(uintptr_t)a->handle, 0x80000000u /* GENERIC_READ-ish */, &a->fd, NULL); return 0;
}
// D3DKMT local handle (from NtGdiDdDDIOpenResourceFromNtHandle) -> fd: win32u's own static d3dkmt_object_get_fd, found through the .so's symbol table
struct kmtfd { uint32_t handle; int32_t fd; int64_t size; char name[96]; };
static int phdr_cb(struct dl_phdr_info *i, size_t n, void *d) { (void)n; if (i->dlpi_name && strstr(i->dlpi_name, "win32u.so")) { void **o = d; o[0] = (void *)i->dlpi_addr; o[1] = (void *)i->dlpi_name; return 1; } return 0; }
static void *find_static(const char *sym) {
    void *o[2] = { 0, 0 }; if (!dl_iterate_phdr(phdr_cb, o)) return NULL;
    int f = open((const char *)o[1], O_RDONLY); if (f < 0) return NULL; struct stat st; fstat(f, &st);
    uint8_t *m = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, f, 0); close(f); if (m == MAP_FAILED) return NULL;
    Elf64_Ehdr *eh = (Elf64_Ehdr *)m; Elf64_Shdr *sh = (Elf64_Shdr *)(m + eh->e_shoff); void *r = NULL;
    for (int i = 0; i < eh->e_shnum && !r; i++) if (sh[i].sh_type == SHT_SYMTAB) {
        Elf64_Sym *sy = (Elf64_Sym *)(m + sh[i].sh_offset); const char *str = (const char *)(m + sh[sh[i].sh_link].sh_offset);
        for (size_t k = 0; k < sh[i].sh_size / sizeof *sy; k++) if (sy[k].st_name && !strcmp(str + sy[k].st_name, sym)) { r = (char *)o[0] + sy[k].st_value; break; }
    }
    munmap(m, st.st_size); return r;
}
static int32_t e_kmtfd(void *p) { struct kmtfd *a = p; static int (*f)(uint32_t); if (!f) f = find_static("d3dkmt_object_get_fd"); a->fd = f ? f(a->handle) : -2; a->name[0] = 0; a->size = -1;
    if (a->fd >= 0) { char l[64]; snprintf(l, sizeof l, "/proc/self/fd/%d", a->fd); ssize_t n = readlink(l, a->name, sizeof a->name - 1); if (n > 0) a->name[n] = 0; a->size = lseek(a->fd, 0, SEEK_END); lseek(a->fd, 0, SEEK_SET); }
    return 0; }
// a loaded DLL's pages backed by a file again, to leave RAM (filebacked.h)
struct backed { uint64_t base; char msg[PATH_MAX + 160]; };
static int32_t e_backed(void *p) { struct backed *a = p; file_back(a->base, a->msg, sizeof a->msg); return 0; }
__attribute__((visibility("default"))) const unixlib_entry_t __wine_unix_call_funcs[] = { e_call, e_wait, e_done, e_log, e_h2fd, e_kmtfd, e_backed };

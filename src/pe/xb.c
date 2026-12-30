#include <stdio.h>
// xessb_unix.dll (a Wine builtin-marked PE: its .so is xessb_unix.so): the PE-side doors to native code
#include <windows.h>
#include <stdint.h>
typedef UINT64 unixlib_handle_t;
typedef LONG(NTAPI *PFN_qvm)(HANDLE, const void *, ULONG, void *, SIZE_T, SIZE_T *);
typedef LONG(NTAPI *PFN_ucall)(unixlib_handle_t, unsigned int, void *);
static unixlib_handle_t g_h;
static PFN_ucall g_call;
struct ncall {
    void *fn;
    uint64_t a[16];
    float f[8];
    uint64_t ret;
};
static HMODULE g_mod;
static int
ensure(void) { // the unixlib is mapped once the module has initialized: ask for it on first use, not in DllMain
    if (g_call)
        return 1;
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    PFN_qvm q = (PFN_qvm)GetProcAddress(nt, "NtQueryVirtualMemory");
    PFN_ucall c = (PFN_ucall)GetProcAddress(nt, "__wine_unix_call");
    LONG st = q ? q(GetCurrentProcess(), g_mod, 1000, &g_h, 8, NULL) : -1;
    if (!q || !c || st)
        return 0;
    g_call = c;
    return 1;
}
__declspec(dllexport) uint64_t xb_call(struct ncall *c) {
    if (!ensure())
        return 0;
    g_call(g_h, 0, c);
    return c->ret;
}
__declspec(dllexport) void *xb_wait(void) {
    void *r = 0;
    if (ensure())
        g_call(g_h, 1, &r);
    return r;
}
__declspec(dllexport) void xb_complete(void *r) {
    if (ensure())
        g_call(g_h, 2, &r);
}
__declspec(dllexport) void xb_log(const char *s) {
    if (ensure())
        g_call(g_h, 3, (void *)s);
}
struct h2fd {
    uint64_t handle;
    int32_t fd;
    int32_t status;
};
__declspec(dllexport) int xb_handle_to_fd(HANDLE h, int *status) {
    struct h2fd a = {(uint64_t)(uintptr_t)h, -1, -9};
    if (ensure())
        g_call(g_h, 4, &a);
    *status = a.status;
    return a.fd;
}
struct kmtfd {
    uint32_t handle;
    int32_t fd;
    int64_t size;
    char name[96];
};
__declspec(dllexport) int xb_kmt_fd(uint32_t local, struct kmtfd *o) {
    struct kmtfd a = {local, -9};
    if (ensure())
        g_call(g_h, 5, &a);
    if (o)
        *o = a;
    return a.fd;
}
struct backed {
    uint64_t base;
    char msg[4096 + 160]; // the unix side's PATH_MAX
};
// a DLL just loaded: its pages equal to the file's are taken from disk again instead of kept in RAM (unix/filebacked.h)
__declspec(dllexport) void xb_file_backed(HMODULE m) {
    struct backed a = {(uint64_t)(uintptr_t)m, ""};
    if (ensure()) {
        g_call(g_h, 6, &a);
        xb_log(a.msg);
    }
}
BOOL WINAPI DllMain(HINSTANCE i, DWORD r, LPVOID x) {
    if (r == DLL_PROCESS_ATTACH)
        g_mod = i;
    return TRUE;
}

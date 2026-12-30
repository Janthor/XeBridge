#include "common.h"

static int g_log = -1;
void LOG(const char *f, ...) {
    if (g_log < 0)
        g_log = getenv("XESSB_LOG") != NULL;
    if (!g_log)
        return;
    va_list a;
    va_start(a, f);
    fprintf(stderr, "xessb: ");
    vfprintf(stderr, f, a);
    fputc('\n', stderr);
    va_end(a);
}

void map_put(Map *m, uint64_t k, void *v) {
    pthread_mutex_lock(&m->mu);
    if ((m->n + 1) * 2 > m->cap) {
        size_t nc = m->cap ? m->cap * 2 : 256;
        Ent *ne = calloc(nc, sizeof *ne);
        for (size_t i = 0; i < m->cap; i++)
            if (m->e[i].k) {
                size_t j = (m->e[i].k * 0x9E3779B97F4A7C15ull >> 20) & (nc - 1);
                while (ne[j].k)
                    j = (j + 1) & (nc - 1);
                ne[j] = m->e[i];
            }
        free(m->e);
        m->e = ne;
        m->cap = nc;
    }
    size_t j = (k * 0x9E3779B97F4A7C15ull >> 20) & (m->cap - 1);
    while (m->e[j].k && m->e[j].k != k)
        j = (j + 1) & (m->cap - 1);
    if (!m->e[j].k)
        m->n++;
    m->e[j].k = k;
    m->e[j].v = v;
    pthread_mutex_unlock(&m->mu);
}
void *map_get(Map *m, uint64_t k) {
    void *r = NULL;
    pthread_mutex_lock(&m->mu);
    if (m->cap) {
        size_t j = (k * 0x9E3779B97F4A7C15ull >> 20) & (m->cap - 1);
        while (m->e[j].k) {
            if (m->e[j].k == k) {
                r = m->e[j].v;
                break;
            }
            j = (j + 1) & (m->cap - 1);
        }
    }
    pthread_mutex_unlock(&m->mu);
    return r;
}

void *key(void *h) { return *(void **)h; }
const char *home(void) {
    static char b[512];
    const char *e = getenv("XESSB_HOME");
    if (e)
        return e;
    snprintf(b, sizeof b, "%s/.local/share/xessb", getenv("HOME") ? getenv("HOME") : "");
    return b;
}
int env_on(const char *n, int def) {
    const char *v = getenv(n);
    if (!v || !*v)
        return def;
    return strcmp(v, "0") && strcasecmp(v, "off") && strcasecmp(v, "false");
}

double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

#include "common.h"
#include "frametime.h"
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/syscall.h>

volatile double g_gts[TS_N], g_sts[TS_N], g_pts[TS_N];
/* the HUD's window: when the game presented / an image was presented / the pacing clock ticked (ms) */
volatile unsigned g_gn, g_sn, g_pn;
FILE *g_tr;
double tr_ov; /* XESSB_TRACE=file: one line per game present (G) and per presented image (S), for frame-time analysis */
double st_thr, st_cap;
unsigned st_n;
double st_t0;

// ---- the report's samples: every one since the report before, not only the HUD's window ----
#define FT_CAP 16384 /* shortcut: 3200 samples a second between reports; past that the report says how many it lost */
typedef struct {
    double t, v; // when (CLOCK_MONOTONIC ms) and the interval or latency (ms)
} Sample;
static struct {
    Sample s[FT_CAP];
    unsigned n, read; // written, reported
    double last;      // an interval stream's previous mark; 0: the next one starts a new chain
} g_s[FT_STREAMS];
static struct {
    uint64_t id;
    double in, paced;
} g_org[64]; // the frames sent to XeFG, by id
// leaf lock: the game's present thread and the presenter both write
static pthread_mutex_t g_tmu = PTHREAD_MUTEX_INITIALIZER;

static void push(int k, double t, double v) { g_s[k].s[g_s[k].n++ % FT_CAP] = (Sample){t, v}; }
static void mark(int k, double t) {
    if (g_s[k].last > 0)
        push(k, t, t - g_s[k].last);
    g_s[k].last = t;
}
void ft_game(double in) {
    pthread_mutex_lock(&g_tmu);
    mark(FT_GAME, in);
    pthread_mutex_unlock(&g_tmu);
}
double ft_presented(double in, double paced) {
    pthread_mutex_lock(&g_tmu);
    double t = now_ms(); // under the lock: two threads write, and the marks must not go back in time
    mark(FT_PRESENTED, t);
    if (in > 0) {
        push(FT_LAT_IN, t, t - in);
        push(FT_LAT_PACED, t, t - paced);
    }
    pthread_mutex_unlock(&g_tmu);
    return t;
}
void ft_clock(double t) {
    pthread_mutex_lock(&g_tmu);
    if (t > 0)
        mark(FT_CLOCK, t);
    else
        g_s[FT_CLOCK].last = 0;
    pthread_mutex_unlock(&g_tmu);
}
void ft_cap_wait(double in, double after) {
    pthread_mutex_lock(&g_tmu);
    double t = now_ms();
    push(FT_WAIT_IN, t, in);
    push(FT_WAIT_AFTER, t, after);
    pthread_mutex_unlock(&g_tmu);
}
void ft_xell_sleep(double ms) {
    pthread_mutex_lock(&g_tmu);
    push(FT_XELL, now_ms(), ms);
    pthread_mutex_unlock(&g_tmu);
}
unsigned ft_count(int stream) {
    pthread_mutex_lock(&g_tmu);
    unsigned n = g_s[stream].n;
    pthread_mutex_unlock(&g_tmu);
    return n;
}
void ft_origin(uint64_t id, double in, double paced) {
    pthread_mutex_lock(&g_tmu);
    g_org[id % 64].id = id;
    g_org[id % 64].in = in;
    g_org[id % 64].paced = paced;
    pthread_mutex_unlock(&g_tmu);
}
void ft_origin_of(uint64_t id, double *in, double *paced) {
    pthread_mutex_lock(&g_tmu);
    int ok = g_org[id % 64].id == id;
    *in = ok ? g_org[id % 64].in : 0;
    *paced = ok ? g_org[id % 64].paced : 0;
    pthread_mutex_unlock(&g_tmu);
}

// ---- frame pacing report (log only): sd is the standard deviation, p99 the 99th percentile ----
static int cmpd(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
static void pace_one(const char *nm, int k) {
    static double v[FT_CAP]; // one report at a time (pace_report), and not on the game's stack
    int interval = k < FT_LAT_IN;
    pthread_mutex_lock(&g_tmu);
    unsigned n = g_s[k].n, i = g_s[k].read, lost = n - i > FT_CAP ? n - i - FT_CAP : 0, c = 0;
    double from = 0, to = 0;
    for (i += lost; i != n; i++) {
        Sample x = g_s[k].s[i % FT_CAP];
        if (!c)
            from = interval ? x.t - x.v : x.t;
        to = x.t;
        v[c++] = x.v;
    }
    g_s[k].read = n;
    pthread_mutex_unlock(&g_tmu);
    if (!c)
        return;
    double mean = 0, var = 0;
    for (i = 0; i < c; i++)
        mean += v[i];
    mean /= c;
    for (i = 0; i < c; i++)
        var += (v[i] - mean) * (v[i] - mean);
    double sd = sqrt(var / c);
    qsort(v, c, sizeof *v, cmpd);
    char tail[96], lostm[32] = "";
    if (lost)
        snprintf(lostm, sizeof lostm, ", lost %u", lost);
    snprintf(tail, sizeof tail, "span %.3f %.3f%s", from, to, lostm);
    if (!interval) {
        LOG("pacing %s: n %u, mean %.2f ms, sd %.3f ms, min %.2f, p1 %.2f, p99 %.2f, max %.2f, %s", nm, c, mean, sd,
            v[0], v[c / 100], v[c - 1 - c / 100], v[c - 1], tail);
        return;
    }
    double med = v[c / 2];
    unsigned spikes = 0; // as tests/bench.py counts them in a trace
    for (i = 0; i < c; i++)
        spikes += v[i] > 1.3 * med && v[i] > med + 3.0;
    LOG("pacing %s: n %u, %.1f fps, mean %.2f ms, sd %.3f ms (%.1f%%), min %.2f, p1 %.2f, p99 %.2f, max %.2f, "
        "spikes %u, %s",
        nm, c, 1000.0 / mean, mean, sd, 100.0 * sd / mean, v[0], v[c / 100], v[c - 1 - c / 100], v[c - 1], spikes, tail);
}
void pace_report(void) {
    static double last;
    static int on = -1;
    if (on < 0)
        on = getenv("XESSB_LOG") != NULL;
    if (!on)
        return;
    double t = now_ms();
    pthread_mutex_lock(&g_tmu);
    int due = t - last >= 5000;
    if (due)
        last = t;
    pthread_mutex_unlock(&g_tmu);
    if (!due)
        return;
    pace_one("game", FT_GAME);
    pace_one("presented", FT_PRESENTED);
    pace_one("clock", FT_CLOCK);
    pace_one("bridge latency (from present entry)", FT_LAT_IN);
    pace_one("bridge latency (after cap and XeLL)", FT_LAT_PACED);
    pace_one("cap wait at present entry", FT_WAIT_IN);
    pace_one("cap wait after present", FT_WAIT_AFTER);
    pace_one("XeLL sleep", FT_XELL);
}

// ---- the stall recorder (frametime.h) ----
#define REC_CUT 5.0           // ms: shorter stretches are not kept
#define REC_STALL 50.0        // ms between two presents, and twice their median
#define REC_RING 4096         // stretches kept in memory, a few seconds of them
#define REC_LINE 64           // of them, at most, in a stall's line
#define REC_MAX 2000          // stalls written per process
#define REC_ROTATE (4 << 20)  // a larger file is moved to .1 when a process opens it
#define REC_AFTER 150.0       // ms after a stall: the other threads' stretches that overlap it have ended

static const char *const sp_name[SP_N] = {
    "",          "submit",      "acquire",    "fence",     "semaphore",  "idle",     "present",    "hud",
    "cap",       "aftercap",    "held",       "record",    "capsubmit",  "xefg",     "drain",      "remake",
    "swapchain", "waitpresent", "waitframe",  "p-output",  "p-acquire",  "p-copydone", "p-record", "p-submit",
    "p-copy",    "p-pace",      "p-present"};
volatile int g_test_stall;
volatile int g_stall_rec = 1;
typedef struct {
    atomic_uint seq; // 0 while being written
    int kind, tid;
    double t0, t1, lock, between, cpu;
    // a wait for a lock (waited: its name, NULL in a stretch): who held it for most of it, where, for how long while it
    // was waited for, in how many holds, the longest of them, and how often the lock was taken during the wait
    const char *waited, *at;
    int holder;
    unsigned holds, taken;
    double held, longest;
} Kept;
static Kept g_kept[REC_RING];
static atomic_uint g_nkept;

int rec_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *d = getenv("XESSB_STALLS");
        on = d && *d == '/';
    }
    return on;
}
static int rec_tid(void) {
    static __thread int tid;
    if (!tid)
        tid = (int)syscall(SYS_gettid);
    return tid;
}
static double rec_cpu(void) {
    struct timespec t;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
static void rec_plant(int key) {
    static double last[2 * SP_N];
    if (g_test_stall != key)
        return;
    int i = key % 100 + (key >= 100 ? SP_N : 0);
    double t = now_ms();
    if (t - last[i] < 2000)
        return;
    last[i] = t;
    usleep(80000);
}
void sp_begin(Span *s, int kind) {
    s->kind = kind && rec_on() && g_stall_rec ? kind : SP_NONE;
    if (!s->kind)
        return;
    s->lock = s->between = 0;
    s->t0 = now_ms();
    s->cpu0 = rec_cpu();
    rec_plant(s->kind);
}
// ---- who holds the two locks ----
#define LK_RUNS 64 // runs of holds by one thread at one point, kept while somebody waits
#define LK_BACK 8  // (a hold joins a run this recent: several threads taking turns stay a few runs)
typedef struct {
    int tid;
    const char *at;
    unsigned n;
    double first, last, ms, longest; // ms: held while somebody waited
} Run;
static struct Lock {
    _Atomic(pthread_mutex_t *) m;
    // the hold in progress, and the runs: touched only by whoever holds m
    int tid;
    const char *at;
    double t0;
    Run run[LK_RUNS];
    unsigned runs;
    // and what the waiters write, or read before they have it
    atomic_int waiters;
    _Atomic double since, arrived; // when the first and the last of the present waiters began
    atomic_uint taken;
} g_lock[2];
static struct Lock *lk_of(pthread_mutex_t *m) {
    for (int i = 0; i < 2; i++) {
        pthread_mutex_t *is = NULL;
        if (atomic_compare_exchange_strong(&g_lock[i].m, &is, m) || is == m)
            return &g_lock[i];
    }
    return NULL;
}
static Kept *keep_begin(unsigned *i) {
    *i = atomic_fetch_add(&g_nkept, 1);
    Kept *k = &g_kept[*i % REC_RING];
    atomic_store(&k->seq, 0);
    return k;
}
// m is held: who had it while this thread waited, since w0
static void lk_waited(struct Lock *l, const char *lock, double w0, double t, unsigned taken) {
    Run sum[8];
    int n = 0;
    for (unsigned i = l->runs > LK_RUNS ? l->runs - LK_RUNS : 0; i < l->runs; i++) {
        Run *r = &l->run[i % LK_RUNS];
        if (r->last <= w0)
            continue;
        int j = 0;
        while (j < n && (sum[j].tid != r->tid || sum[j].at != r->at))
            j++;
        if (j == n) {
            if (n == 8)
                continue;
            sum[n++] = *r;
            continue;
        }
        sum[j].n += r->n;
        sum[j].ms += r->ms;
        sum[j].longest = r->longest > sum[j].longest ? r->longest : sum[j].longest;
    }
    Run top = {0, "-", 0, 0, 0, 0, 0};
    for (int j = 0; j < n; j++)
        if (sum[j].ms > top.ms)
            top = sum[j];
    unsigned i;
    Kept *k = keep_begin(&i);
    k->kind = SP_NONE;
    k->tid = rec_tid();
    k->t0 = w0;
    k->t1 = t;
    k->lock = k->between = k->cpu = 0;
    k->waited = lock + (*lock == '&');
    k->holder = top.tid;
    k->at = top.at;
    k->held = top.ms < t - w0 ? top.ms : t - w0; // (a run begun for an earlier waiter counts from before w0)
    k->longest = top.longest;
    k->holds = top.n;
    k->taken = taken;
    atomic_store(&k->seq, i + 1);
}
void lk_lock(pthread_mutex_t *m, const char *lock, const char *at) {
    struct Lock *l = rec_on() && g_stall_rec ? lk_of(m) : NULL;
    if (!l) {
        pthread_mutex_lock(m);
        return;
    }
    double w0 = 0;
    unsigned before = 0;
    if (pthread_mutex_trylock(m)) {
        w0 = now_ms();
        before = atomic_load(&l->taken);
        atomic_store(&l->arrived, w0);
        if (!atomic_fetch_add(&l->waiters, 1))
            atomic_store(&l->since, w0);
        pthread_mutex_lock(m);
        atomic_fetch_sub(&l->waiters, 1);
    }
    double t = now_ms();
    if (w0 > 0 && t - w0 > REC_CUT)
        lk_waited(l, lock, w0, t, atomic_load(&l->taken) - before);
    atomic_store(&l->taken, atomic_load(&l->taken) + 1); // (only the holder writes it)
    l->tid = rec_tid();
    l->at = at;
    l->t0 = t;
}
void lk_unlock(pthread_mutex_t *m) {
    struct Lock *l = rec_on() ? lk_of(m) : NULL;
    if (l && l->t0 > 0) {
        if (atomic_load(&l->waiters)) {
            double t = now_ms(), since = atomic_load(&l->since), arrived = atomic_load(&l->arrived);
            Run *r = NULL;
            for (unsigned i = l->runs; i > 0 && i + LK_BACK > l->runs && !r; i--) {
                Run *x = &l->run[(i - 1) % LK_RUNS];
                if (x->tid == l->tid && x->at == l->at && x->first >= arrived) // (a new waiter counts from here)
                    r = x;
            }
            if (!r) {
                r = &l->run[l->runs++ % LK_RUNS];
                *r = (Run){l->tid, l->at, 0, t, 0, 0, 0};
            }
            r->n++;
            r->last = t;
            r->ms += t - (l->t0 > since ? l->t0 : since);
            r->longest = t - l->t0 > r->longest ? t - l->t0 : r->longest;
        }
        l->t0 = 0;
    }
    pthread_mutex_unlock(m);
}
void sp_lock_at(Span *s, pthread_mutex_t *m, const char *lock, const char *at) {
    if (!s->kind) {
        lk_lock(m, lock, at);
        return;
    }
    double t = now_ms();
    rec_plant(100 + s->kind);
    lk_lock(m, lock, at);
    s->lock += now_ms() - t;
}
void sp_sleep(Span *s, long ns) {
    double t = s->kind ? now_ms() : 0;
    nanosleep(&(struct timespec){0, ns}, NULL);
    if (s->kind)
        s->between += now_ms() - t;
}
void sp_end(Span *s) {
    if (!s->kind)
        return;
    double t = now_ms();
    if (t - s->t0 <= REC_CUT)
        return;
    double cpu = rec_cpu() - s->cpu0;
    unsigned i;
    Kept *k = keep_begin(&i);
    k->waited = NULL;
    k->kind = s->kind;
    k->tid = rec_tid();
    k->t0 = s->t0;
    k->t1 = t;
    k->lock = s->lock;
    k->between = s->between;
    k->cpu = cpu;
    atomic_store(&k->seq, i + 1);
}

// all of the below belongs to the game's present thread
static struct {
    int fd, written;
    double last, iv[128]; // the last present's entry, and the intervals before it
    unsigned n;
    struct rusage ru; // the thread's, at the last present
    double cap;       // st_cap as the last present returned
    struct {
        int on, mult, tid;
        double t0, t1, med, usr, sys, capwait;
        long minflt, majflt;
    } stall; // one waiting to be written
} REC = {.fd = -1};

static void rec_open(void) {
    static int once;
    if (once++)
        return;
    const char *d = getenv("XESSB_STALLS");
    char p[512], old[520], line[128];
    mkdir(d, 0755);
    snprintf(p, sizeof p, "%s/layer.txt", d);
    struct stat st;
    if (!stat(p, &st) && st.st_size > REC_ROTATE) {
        snprintf(old, sizeof old, "%s.1", p);
        rename(p, old);
    }
    REC.fd = open(p, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    int n = snprintf(line, sizeof line, "H %d %d\n", (int)getpid(), rec_tid());
    if (REC.fd < 0 || write(REC.fd, line, n) != n)
        LOG("stall recorder: cannot write %s", p);
}
static int rec_cmp(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}
// one line: the stall, then the stretches that overlap it as name:tid:start:length:lock:between:cpu (start from t0), and
// the lock waits as @lock:tid:start:length:holder:at:held:holds:longest:taken
static void rec_write(void) {
    REC.stall.on = 0;
    if (REC.fd < 0 || REC.written++ >= REC_MAX)
        return;
    Kept found[REC_LINE];
    int n = 0;
    for (int i = 0; i < REC_RING; i++) {
        Kept *k = &g_kept[i], c;
        unsigned seq = atomic_load(&k->seq);
        c.kind = k->kind, c.tid = k->tid, c.t0 = k->t0, c.t1 = k->t1;
        c.lock = k->lock, c.between = k->between, c.cpu = k->cpu;
        c.waited = k->waited, c.at = k->at, c.holder = k->holder, c.holds = k->holds, c.taken = k->taken;
        c.held = k->held, c.longest = k->longest;
        if (!seq || atomic_load(&k->seq) != seq || c.t1 <= REC.stall.t0 || c.t0 >= REC.stall.t1)
            continue;
        int j = n;
        if (n == REC_LINE) { // full: the shortest one makes room
            j = 0;
            for (int m = 1; m < n; m++)
                if (found[m].t1 - found[m].t0 < found[j].t1 - found[j].t0)
                    j = m;
            if (found[j].t1 - found[j].t0 >= c.t1 - c.t0)
                continue;
        } else
            n++;
        found[j] = c;
    }
    struct timespec w;
    clock_gettime(CLOCK_REALTIME, &w);
    char line[8192];
    int len = snprintf(line, sizeof line, "S %d %.3f %.3f %.3f %.3f %d %.1f %.1f %ld %ld %d %.1f", (int)getpid(),
                       REC.stall.t0, REC.stall.t1,
                       w.tv_sec + w.tv_nsec / 1e9 - (now_ms() - REC.stall.t1) / 1e3, REC.stall.med, REC.stall.tid,
                       REC.stall.usr, REC.stall.sys, REC.stall.minflt, REC.stall.majflt, REC.stall.mult,
                       REC.stall.capwait);
    for (int i = 0; i < n && len < (int)sizeof line - 160; i++) {
        const Kept *k = &found[i];
        if (k->waited)
            len += snprintf(line + len, sizeof line - len, " @%s:%d:%.1f:%.1f:%d:%s:%.1f:%u:%.1f:%u", k->waited, k->tid,
                            k->t0 - REC.stall.t0, k->t1 - k->t0, k->holder, k->at, k->held, k->holds, k->longest,
                            k->taken);
        else
            len += snprintf(line + len, sizeof line - len, " %s:%d:%.1f:%.1f:%.1f:%.1f:%.1f", sp_name[k->kind], k->tid,
                            k->t0 - REC.stall.t0, k->t1 - k->t0, k->lock, k->between, k->cpu);
    }
    line[len++] = '\n';
    if (write(REC.fd, line, len) != len)
        LOG("stall recorder: a stall was lost");
}
static double rec_ms(struct timeval t) { return t.tv_sec * 1e3 + t.tv_usec / 1e3; }
void rec_frame(double t, int mult) {
    if (!rec_on())
        return;
    rec_open();
    if (!g_stall_rec) {
        REC.last = 0; // no interval across the pause
        return;
    }
    struct rusage ru;
    getrusage(RUSAGE_THREAD, &ru);
    if (REC.stall.on && t - REC.stall.t1 > REC_AFTER)
        rec_write();
    double dt = REC.last > 0 ? t - REC.last : 0;
    unsigned have = REC.n < 128 ? REC.n : 128;
    if (dt > REC_STALL && have >= 32) {
        double v[128];
        memcpy(v, REC.iv, have * sizeof *v);
        qsort(v, have, sizeof *v, rec_cmp);
        if (dt > 2 * v[have / 2]) {
            if (REC.stall.on)
                rec_write();
            REC.stall.on = 1;
            REC.stall.mult = mult;
            REC.stall.tid = rec_tid();
            REC.stall.t0 = REC.last;
            REC.stall.t1 = t;
            REC.stall.med = v[have / 2];
            REC.stall.usr = rec_ms(ru.ru_utime) - rec_ms(REC.ru.ru_utime);
            REC.stall.sys = rec_ms(ru.ru_stime) - rec_ms(REC.ru.ru_stime);
            REC.stall.minflt = ru.ru_minflt - REC.ru.ru_minflt;
            REC.stall.majflt = ru.ru_majflt - REC.ru.ru_majflt;
            // the captures' waits of the game's frame, taken where it records it (fg.c)
            REC.stall.capwait = st_cap > REC.cap ? st_cap - REC.cap : 0;
        }
    }
    if (dt > 0)
        REC.iv[REC.n++ % 128] = dt;
    REC.last = t;
    REC.ru = ru;
}
void rec_frame_done(void) {
    if (rec_on())
        REC.cap = st_cap;
}

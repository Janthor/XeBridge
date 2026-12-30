#include "common.h"
#include "swapchain.h"
#include "input_sdl.h"
#include "menu.h"
#include "overlay.h"
#include <link.h>
#include <sys/auxv.h>

volatile int g_refresh_max;
static void *(*p_winid)(uint32_t);
static int (*p_wsize)(void *, int *, int *);
// ---- the game's SDL ----
// Where to look its functions up, and whether it is SDL3; NULL when there is none
static void *sdl_find(int *s3) {
    void *h = dlopen(NULL, RTLD_LAZY), *f = dlsym(h, "SDL_SetEventFilter");
    const ElfW(Sym) *s = NULL;
    Dl_info di, exe;
    // an SDL built into the executable comes first: a shared one loaded beside it is not the one the game calls
    if (!(f && dladdr1(f, &di, (void **)&s, RTLD_DL_SYMENT) && s && s->st_shndx != SHN_UNDEF &&
          dladdr((void *)getauxval(AT_PHDR), &exe) && di.dli_fbase == exe.dli_fbase)) {
        void *so = dlopen("libSDL3.so.0", RTLD_NOLOAD | RTLD_LAZY);
        if (!so)
            so = dlopen("libSDL2-2.0.so.0", RTLD_NOLOAD | RTLD_LAZY);
        if (so)
            h = so;
        else if (!f) // (else: built into another of the game's libraries)
            return NULL;
    }
    *s3 = dlsym(h, "SDL_GetPrimaryDisplay") != NULL;
    return h;
}
// the game loses its input only to a menu that can be seen
int ov_shows(void) { return OV.ok && OV.hudok && SW.w >= OV_PW + 24; }
// ---- the queries ----
// Games also ask SDL for the state outright. Every public function of SDL jumps through a pointer in a table of its
// own: those of the queries are pointed here, to answer "at rest" while the menu is open. SDL's internal calls do not
// go through the table, so the events keep coming. Asked from any thread, every frame: no lock.
// What is still held when the menu closes stays hidden until it is let go. 1: the game must not see this control
static int unseen(uint64_t *latch, uint64_t bit, int down) {
    if (OV.open) {
        *latch |= bit;
        return 1;
    }
    if (!down)
        *latch &= ~bit;
    return (*latch & bit) != 0;
}
static struct Held {
    const void *dev;
    uint64_t button, hat;
} g_held[16];
// a controller's latches, made only while the menu is open
static struct Held *held_of(const void *dev) {
    struct Held *free_slot = NULL;
    for (struct Held *h = g_held; h < g_held + 16; h++) {
        if (h->dev == dev)
            return h;
        if (!free_slot && !(h->button | h->hat))
            free_slot = h;
    }
    if (!OV.open || !free_slot)
        return NULL;
    free_slot->dev = dev;
    return free_slot;
}
static uint8_t button_seen(const void *dev, int b, uint8_t v) {
    struct Held *h = held_of(dev);
    if (h && b >= 0 && b < 64 && unseen(&h->button, 1ull << b, v))
        return 0;
    return OV.open ? 0 : v;
}
static uint8_t (*r_button)(void *, int), (*r_jbutton)(void *, int), (*r_hat)(void *, int);
static int16_t (*r_axis)(void *, int), (*r_jaxis)(void *, int);
static uint8_t (*p_rest)(void *, int, int16_t *); // SDL_GetJoystickAxisInitialState
static int (*r_finger)(void *, int, int, uint8_t *, float *, float *, float *);
static int (*r_sensor)(void *, int, float *, int), (*r_sensor_ts)(void *, int, uint64_t *, float *, int);
static int (*r_ball)(void *, int, int *, int *);
static const uint8_t *(*r_keys)(int *);
static int (*r_mod)(void);
// (x and y are floats in SDL3 and ints in SDL2: only moved around here, as their four bytes)
static uint32_t (*r_mouse)(uint32_t *, uint32_t *), (*r_global)(uint32_t *, uint32_t *);
static uint32_t (*r_rel)(uint32_t *, uint32_t *);

static uint8_t q_button(void *dev, int b) { return button_seen(dev, b, r_button(dev, b)); }
static uint8_t q_jbutton(void *dev, int b) { return button_seen(dev, b, r_jbutton(dev, b)); }
static uint8_t q_hat(void *dev, int n) {
    uint8_t v = r_hat(dev, n);
    struct Held *h = held_of(dev);
    if (h && n >= 0 && n < 64 && unseen(&h->hat, 1ull << n, v))
        return 0;
    return OV.open ? 0 : v;
}
static int16_t q_axis(void *dev, int a) {
    int16_t v = r_axis(dev, a);
    return OV.open ? 0 : v;
}
static int16_t q_jaxis(void *dev, int a) { // a raw axis does not always rest at 0 (triggers)
    int16_t v = r_jaxis(dev, a), rest = 0;
    if (!OV.open)
        return v;
    return p_rest && p_rest(dev, a, &rest) ? rest : 0;
}
static int q_finger(void *dev, int pad, int finger, uint8_t *down, float *x, float *y, float *pressure) {
    int r = r_finger(dev, pad, finger, down, x, y, pressure);
    if (OV.open) {
        if (down)
            *down = 0;
        float *const out[] = {x, y, pressure};
        for (int i = 0; i < 3; i++)
            if (out[i])
                *out[i] = 0;
    }
    return r;
}
static int q_sensor(void *dev, int type, float *data, int n) {
    int r = r_sensor(dev, type, data, n);
    if (OV.open && data && n > 0)
        memset(data, 0, (size_t)n * sizeof *data);
    return r;
}
static int q_sensor_ts(void *dev, int type, uint64_t *ts, float *data, int n) {
    int r = r_sensor_ts(dev, type, ts, data, n);
    if (OV.open && data && n > 0)
        memset(data, 0, (size_t)n * sizeof *data);
    return r;
}
static int q_ball(void *dev, int ball, int *dx, int *dy) {
    int r = r_ball(dev, ball, dx, dy); // (read even while open: consumed)
    if (OV.open) {
        if (dx)
            *dx = 0;
        if (dy)
            *dy = 0;
    }
    return r;
}
// shortcut: a game that keeps the pointer it got before the menu opened reads SDL's own array and sees the keys;
// changing that array would change SDL's state
static const uint8_t *q_keys(int *num) {
    static uint64_t latch[8];
    static uint8_t seen[512]; // SDL2's and SDL3's scancode count
    static volatile int hiding;
    int n = 0;
    const uint8_t *k = r_keys(&n);
    if (num)
        *num = n;
    if (!k || n > 512 || (!OV.open && !hiding))
        return k;
    int any = 0;
    for (int i = 0; i < n; i++) {
        int no = unseen(&latch[i / 64], 1ull << i % 64, k[i]);
        seen[i] = no ? 0 : k[i];
        any |= no;
    }
    hiding = any;
    return any ? seen : k;
}
static int q_mod(void) {
    static uint32_t latch;
    uint32_t m = (uint32_t)r_mod() & 0xffff, locks = 0xb000; // Num, Caps and Scroll Lock are states, not keys held
    if (OV.open) {
        latch = 0xffff & ~locks;
        return (int)(m & locks);
    }
    latch &= m;
    return (int)(m & ~latch);
}
struct Mouse {
    uint32_t x, y, latch;
};
// while the menu is open: no button, and the pointer where the game last saw it
static uint32_t mouse_seen(struct Mouse *s, uint32_t (*real)(uint32_t *, uint32_t *), uint32_t *x, uint32_t *y) {
    uint32_t px = 0, py = 0, b = real(&px, &py);
    if (OV.open) {
        s->latch = ~0u;
        b = 0;
    } else {
        s->x = px, s->y = py;
        s->latch &= b;
        b &= ~s->latch;
    }
    if (x)
        *x = s->x;
    if (y)
        *y = s->y;
    return b;
}
static uint32_t q_mouse(uint32_t *x, uint32_t *y) {
    static struct Mouse s;
    return mouse_seen(&s, r_mouse, x, y);
}
static uint32_t q_global(uint32_t *x, uint32_t *y) {
    static struct Mouse s;
    return mouse_seen(&s, r_global, x, y);
}
// relative motion adds up until read: read and dropped while the menu is open, and once more after it, or the camera
// jumps
static uint32_t q_rel(uint32_t *x, uint32_t *y) {
    static volatile int stale;
    static uint32_t latch;
    uint32_t px = 0, py = 0, b = r_rel(&px, &py);
    int open = OV.open;
    if (open || stale)
        px = py = 0;
    stale = open;
    if (open)
        latch = ~0u, b = 0;
    else
        latch &= b, b &= ~latch;
    if (x)
        *x = px;
    if (y)
        *y = py;
    return b;
}
static const struct Query {
    const char *sdl3, *sdl2; // NULL: that SDL has no such function
    void *mine, *real;       // real: where the function's own address goes
} k_queries[] = {
    {"SDL_GetGamepadButton", "SDL_GameControllerGetButton", q_button, &r_button},
    {"SDL_GetGamepadAxis", "SDL_GameControllerGetAxis", q_axis, &r_axis},
    {"SDL_GetGamepadTouchpadFinger", "SDL_GameControllerGetTouchpadFinger", q_finger, &r_finger},
    {"SDL_GetGamepadSensorData", "SDL_GameControllerGetSensorData", q_sensor, &r_sensor},
    {NULL, "SDL_GameControllerGetSensorDataWithTimestamp", q_sensor_ts, &r_sensor_ts},
    {"SDL_GetJoystickButton", "SDL_JoystickGetButton", q_jbutton, &r_jbutton},
    {"SDL_GetJoystickAxis", "SDL_JoystickGetAxis", q_jaxis, &r_jaxis},
    {"SDL_GetJoystickHat", "SDL_JoystickGetHat", q_hat, &r_hat},
    {"SDL_GetJoystickBall", "SDL_JoystickGetBall", q_ball, &r_ball},
    {"SDL_GetKeyboardState", "SDL_GetKeyboardState", q_keys, &r_keys},
    {"SDL_GetModState", "SDL_GetModState", q_mod, &r_mod},
    {"SDL_GetMouseState", "SDL_GetMouseState", q_mouse, &r_mouse},
    {"SDL_GetGlobalMouseState", "SDL_GetGlobalMouseState", q_global, &r_global},
    {"SDL_GetRelativeMouseState", "SDL_GetRelativeMouseState", q_rel, &r_rel},
};
// the table pointer a public function jumps through; NULL when its code is not one of the two forms SDL builds have
static void **slot_of(const uint8_t *f) {
    if (!memcmp(f, "\xf3\x0f\x1e\xfa", 4)) // endbr64
        f += 4;
    int32_t d;
    if (f[0] == 0xff && f[1] == 0x25) { // jmp *slot(%rip)
        memcpy(&d, f + 2, 4);
        return (void **)(f + 6 + d);
    }
    // mov slot(%rip),%rax; jmp *%rax
    if (f[0] == 0x48 && f[1] == 0x8b && f[2] == 0x05 && f[7] == 0xff && f[8] == 0xe0) {
        memcpy(&d, f + 3, 4);
        return (void **)(f + 7 + d);
    }
    return NULL;
}
static int writable(const void *p) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f)
        return 0;
    char l[512], perm[5];
    unsigned long a, b;
    int w = 0;
    while (fgets(l, sizeof l, f))
        if (sscanf(l, "%lx-%lx %4s", &a, &b, perm) == 3 && (uintptr_t)p >= a && (uintptr_t)p < b) {
            w = perm[1] == 'w';
            break;
        }
    fclose(f);
    return w;
}
// SDL fills its table at the first call of a public function: one has to have been made before this
static int hook_queries(void *h, int s3) {
    int done = 0;
    p_rest = (uint8_t (*)(void *, int, int16_t *))dlsym(h, s3 ? "SDL_GetJoystickAxisInitialState"
                                                              : "SDL_JoystickGetAxisInitialState");
    for (const struct Query *q = k_queries; q < k_queries + sizeof k_queries / sizeof *k_queries; q++) {
        const char *name = s3 ? q->sdl3 : q->sdl2;
        const uint8_t *f = name ? dlsym(h, name) : NULL;
        if (!f)
            continue;
        void **slot = slot_of(f);
        if (!slot || (uintptr_t)slot % sizeof *slot || !writable(slot)) {
            LOG("overlay: input: %s left to the game (%s)", name, slot ? "pointer not writable" : "unknown code");
            continue;
        }
        *(void **)q->real = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        __atomic_store_n(slot, q->mine, __ATOMIC_RELEASE);
        done++;
    }
    return done;
}
// ---- gamepad ----
// SDL makes its gamepad events from the joystick ones, in an event watch that runs only for what the filter lets
// through: the joystick events have to pass, only the gamepad ones can be held back.
enum { PAD_A, PAD_B, PAD_BACK = 4, PAD_START = 6, PAD_L1 = 9, PAD_R1, PAD_UP, PAD_DOWN, PAD_LEFT, PAD_RIGHT };
#define PAD_DELAY 400 /* ms a held direction waits before it repeats, and then between repeats */
#define PAD_EVERY 33
#define PAD_STICK 32    /* the left stick as what repeats, beside the buttons */
#define STICK_ON 16384  /* how far it tilts before it is a direction */
#define STICK_OFF 9830  /* and how far it comes back before it stops being one */
static struct Pad {
    uint32_t which, down, hidden, axes; // hidden: held buttons the game never saw; axes: off center as far as it knows
    uint32_t later, caught;             // later: act on release; caught: pressed during the capture
    int16_t stick[2];                   // the left one
    uint8_t dir, wait;                  // the direction it holds; wait: it has to come back to the center first
} g_pads[8];
static struct {
    struct Pad *pad; // NULL: nothing repeats
    int button, key;
    double next;
} g_rep;
// the repeat runs on the present thread, the events on the game's event thread
static pthread_mutex_t g_in_mu = PTHREAD_MUTEX_INITIALIZER;
// a slot with nothing held is free for any pad
static struct Pad *pad_of(uint32_t which) {
    struct Pad *free_slot = NULL;
    for (struct Pad *p = g_pads; p < g_pads + 8; p++) {
        if (p->down | p->hidden | p->axes | p->stick[0] | p->stick[1] | p->dir) {
            if (p->which == which)
                return p;
        } else if (!free_slot)
            free_slot = p;
    }
    if (free_slot && free_slot->which != which)
        *free_slot = (struct Pad){.which = which};
    return free_slot;
}
static int pad_key(int code) {
    static const int8_t key[] = {[PAD_A] = 40,         [PAD_B] = 41,         [PAD_L1] = PAD_PREV_TAB,
                                 [PAD_R1] = PAD_NEXT_TAB, [PAD_UP] = 82,     [PAD_DOWN] = 81,
                                 [PAD_LEFT] = 80,      [PAD_RIGHT] = 79};
    return code < (int)sizeof key ? key[code] : 0;
}
static void repeat_start(struct Pad *p, int button, int key) {
    g_rep.pad = p;
    g_rep.button = button;
    g_rep.key = key;
    g_rep.next = now_ms() + PAD_DELAY;
}
static void repeat_stop(const struct Pad *p, int button) {
    if (g_rep.pad == p && g_rep.button == button)
        g_rep.pad = NULL;
}
static int tilted(const struct Pad *p) { return abs(p->stick[0]) >= STICK_OFF || abs(p->stick[1]) >= STICK_OFF; }
// the left stick drives the menu as the d-pad does. Looked at once a present, with both axes in: the one tilted most
// counts, and holds until it comes back
static void stick_nav(struct Pad *p) {
    if (!OV.open || OV.padbind || p->wait) {
        if (p->dir)
            repeat_stop(p, PAD_STICK);
        p->dir = 0;
        p->wait = tilted(p);
        return;
    }
    if (p->dir) {
        int v = p->stick[p->dir == 82 || p->dir == 81];
        if ((p->dir == 82 || p->dir == 80 ? -v : v) >= STICK_OFF)
            return;
        p->dir = 0;
        repeat_stop(p, PAD_STICK);
    }
    int y = abs(p->stick[1]) > abs(p->stick[0]), v = p->stick[y];
    if (abs(v) < STICK_ON)
        return;
    p->dir = y ? (v < 0 ? 82 : 81) : v < 0 ? 80 : 79;
    ov_pad(p->dir);
    repeat_start(p, PAD_STICK, p->dir);
}
// returns 1 when the game must not get the event
static int pad_event(uint32_t type, uint8_t *e) {
    struct Pad *p = pad_of(*(const uint32_t *)(e + (OV.sdl3 ? 16 : 8)));
    if (!p) // more pads holding something than there are slots
        return 0;
    int code = e[OV.sdl3 ? 20 : 12];
    if (type == 0x654) { // removed
        if (g_rep.pad == p)
            g_rep.pad = NULL;
        *p = (struct Pad){0};
        return 0;
    }
    if (code >= 32)
        return 0;
    uint32_t bit = 1u << code;
    if (type == 0x650) {
        int16_t *v = (int16_t *)(e + (OV.sdl3 ? 24 : 16));
        if (code < 2) {
            p->stick[code] = *v;
            if (!OV.open)
                p->wait = tilted(p);
        }
        if (!OV.open) {
            p->axes = *v ? p->axes | bit : p->axes & ~bit;
            return 0;
        }
        if (!(p->axes & bit))
            return 1;
        p->axes &= ~bit;
        *v = 0; // the game saw it off center: it gets one release, not the movement
        return 0;
    }
    if (type == 0x652) {
        int drop = (p->hidden & bit) != 0;
        p->down &= ~bit;
        p->hidden &= ~bit;
        repeat_stop(p, code);
        if (OV.open && OV.padbind) {
            if (p->caught && !(p->down & p->caught)) { // all of it let go
                ov_pad_bound(p->caught);
                p->caught = 0;
            }
        } else {
            p->caught = 0;
            if (OV.open && (p->later & bit) && pad_key(code))
                ov_pad(pad_key(code));
        }
        p->later &= ~bit;
        return drop;
    }
    int was = OV.open;
    uint32_t combo = (uint32_t)OV.padkey;
    p->down |= bit;
    if (was && OV.padbind) { // nothing acts in the menu, and nothing reaches the game
        g_rep.pad = NULL;
        if (code < PAD_N && __builtin_popcount(p->caught) < 4)
            p->caught |= bit;
    } else if ((bit & combo) && (p->down & combo) == combo) {
        g_rep.pad = NULL;
        p->later = 0;
        ov_pad(PAD_TOGGLE);
    } else if (was && (bit & combo)) {
        // part of the buttons that close the menu: what it does alone waits for the release, or B with another button
        // would close it and then open it again
        p->later |= bit;
    } else if (was && pad_key(code)) {
        ov_pad(pad_key(code));
        if (code >= PAD_UP)
            repeat_start(p, code, pad_key(code));
    }
    if (!was && !OV.open) {
        p->hidden &= ~bit;
        return 0;
    }
    p->hidden |= bit;
    return 1;
}
// SDL sends nothing while a button or the stick stays put: called at every present of the game
void ov_pad_tick(void) {
    pthread_mutex_lock(&g_in_mu);
    double t;
    if (OV.open && !ov_shows()) // the window got too narrow for it
        OV.open = 0;
    if (!OV.open)
        OV.rebind = OV.padbind = 0;
    for (struct Pad *p = g_pads; p < g_pads + 8; p++)
        stick_nav(p);
    if (!OV.open || OV.padbind)
        g_rep.pad = NULL;
    else if (g_rep.pad && (t = now_ms()) >= g_rep.next) {
        g_rep.next = t + PAD_EVERY;
        ov_pad(g_rep.key);
    }
    pthread_mutex_unlock(&g_in_mu);
}
static int ov_filter(void *ud, void *ev) {
    uint32_t type = *(uint32_t *)ev;
    const uint8_t *e = ev;
    int was = OV.open, drop = 0;
    if (type == 0x300) {
        static uint64_t kept[8]; // keys whose press the game did not get
        int sc = OV.sdl3 ? *(const int *)(e + 24) : *(const int *)(e + 16), repeat = OV.sdl3 ? e[37] : e[13];
        uint64_t *k = &kept[sc / 64 & 7], bit = 1ull << (sc & 63);
        pthread_mutex_lock(&g_in_mu);
        ov_key(sc, repeat);
        // one held when the menu closes goes on repeating: not for the game
        drop = was || OV.open || (repeat && (*k & bit));
        *k = drop ? *k | bit : *k & ~bit;
        pthread_mutex_unlock(&g_in_mu);
    } else if (type == 0x302 || type == 0x303 || type == 0x656 || type == 0x657 || type == 0x659) {
        drop = OV.open; // typed text, touchpad, gyro
    } else if ((type >= 0x650 && type <= 0x652) || type == 0x654) {
        pthread_mutex_lock(&g_in_mu);
        drop = pad_event(type, ev);
        pthread_mutex_unlock(&g_in_mu);
    } else if (type >= 0x400 && type <= 0x403) {
        if (OV.open) {
            drop = 1;
            if (type != 0x403) {
                int x, y, b = 0;
                uint32_t wid = *(const uint32_t *)(e + (OV.sdl3 ? 16 : 8));
                if (OV.sdl3) {
                    x = (int)*(const float *)(e + 28);
                    y = (int)*(const float *)(e + 32);
                    if (type != 0x400)
                        b = e[24];
                } else {
                    x = *(const int *)(e + 20);
                    y = *(const int *)(e + 24);
                    if (type != 0x400)
                        b = e[16];
                }
                void *w = p_winid ? p_winid(wid) : NULL;
                int ww = 0, wh = 0;
                if (w && p_wsize)
                    p_wsize(w, &ww, &wh);
                if (ww > 0 && SW.w) {
                    x = x * (int)SW.w / ww;
                    y = y * (int)SW.h / wh;
                }
                pthread_mutex_lock(&g_in_mu);
                ov_mouse(type, b, x, y);
                pthread_mutex_unlock(&g_in_mu);
            }
        } else if (type == 0x402) {
            pthread_mutex_lock(&g_in_mu);
            ov_release();
            pthread_mutex_unlock(&g_in_mu);
        }
    }
    return drop ? 0 : (OV.old ? OV.old(OV.old_ud, ev) : 1);
}
void ov_hook_sdl(void) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER; // called by the present and by the render threads
    static double last;
    if (OV.hooked || pthread_mutex_trylock(&mu))
        return;
    double t = now_ms();
    int s3 = 0;
    void *h = NULL;
    if (!OV.hooked && t - last >= 1000) {
        last = t;
        h = sdl_find(&s3);
    }
    void (*setf)(void *, void *) = h ? (void (*)(void *, void *))dlsym(h, "SDL_SetEventFilter") : NULL;
    int (*getf)(void *, void **) = h ? (int (*)(void *, void **))dlsym(h, "SDL_GetEventFilter") : NULL;
    if (setf && getf) {
        OV.sdl3 = s3;
        p_winid = (void *(*)(uint32_t))dlsym(h, "SDL_GetWindowFromID");
        p_wsize = (int (*)(void *, int *, int *))dlsym(h, "SDL_GetWindowSize");
        void *of = NULL, *ou = NULL;
        getf(&of, &ou);
        OV.old = (int (*)(void *, void *))of;
        OV.old_ud = ou;
        setf((void *)ov_filter, NULL);
        int n = hook_queries(h, s3);
        // SDL now points into the layer: the Vulkan loader must not unload it while the game still has SDL running
        Dl_info me;
        if (dladdr((void *)ov_filter, &me))
            dlopen(me.dli_fname, RTLD_LAZY | RTLD_NOLOAD | RTLD_NODELETE);
        OV.hooked = 1;
        LOG("overlay: input from SDL%d, %d queries held back while the menu is open (menu key %s, buttons %s)",
            s3 ? 3 : 2, n, sc_name(OV.key), pad_name((uint32_t)OV.padkey));
    }
    pthread_mutex_unlock(&mu);
}
void ov_refresh(void) {
    const char *e = getenv("XESSB_REFRESH");
    if (e && atoi(e) > 0) {
        g_refresh_max = atoi(e);
        return;
    }
    int s3 = 0, hz = 0;
    void *h = sdl_find(&s3);
    if (h && s3) {
        void *(*kf)(void) = (void *(*)(void))dlsym(h, "SDL_GetKeyboardFocus");
        uint32_t (*dfw)(void *) = (uint32_t (*)(void *))dlsym(h, "SDL_GetDisplayForWindow");
        uint32_t (*pd)(void) = (uint32_t (*)(void))dlsym(h, "SDL_GetPrimaryDisplay");
        const uint8_t *(*cm)(uint32_t) = (const uint8_t *(*)(uint32_t))dlsym(h, "SDL_GetCurrentDisplayMode");
        void *w = kf ? kf() : NULL;
        uint32_t d = w && dfw ? dfw(w) : pd ? pd() : 0;
        const uint8_t *m = d && cm ? cm(d) : NULL;
        if (m)
            hz = (int)(*(const float *)(m + 20) + 0.5f);
    } else if (h) {
        int (*cm)(int, void *) = (int (*)(int, void *))dlsym(h, "SDL_GetCurrentDisplayMode");
        int m[8] = {0};
        if (cm && !cm(0, m))
            hz = m[3];
    }
    g_refresh_max = hz >= 30 && hz <= 1000 ? hz : 165;
}

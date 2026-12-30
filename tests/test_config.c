// The config file, outside any game: one per executable, the old shared one read until a game has its own; of the menu's
// gamepad buttons, what cannot open the menu loads as the default, and what is saved loads back. Built and run by
// test_menu.py, with a temporary HOME
#include "../src/layer/common.h"
#include <assert.h>

static const char *exe = "/tmp/.mount_a1/usr/bin/game-a"; // what /proc/self/exe says; NULL: it cannot be read
static ssize_t fake_readlink(const char *path, char *buf, size_t n) {
    assert(!strcmp(path, "/proc/self/exe"));
    if (!exe)
        return -1;
    size_t len = strlen(exe);
    assert(len <= n);
    memcpy(buf, exe, len);
    return (ssize_t)len;
}
#define readlink fake_readlink
#include "../src/layer/config.c"

struct OvState OV = {.padkey = PAD_DEFAULT};
// what the table of options points at
volatile int g_low_latency, g_q_force, g_old_cap_wait, g_old_frame_order, g_stall_rec, g_test_stall, g_test_out_of_date;
int g_pace_mode;

void ov_mouse(int type, int button, int x, int y) {}
void pace_set(int mode) {}
static char said[1400]; // the layer's last log line
void LOG(const char *f, ...) {
    va_list a;
    va_start(a, f);
    vsnprintf(said, sizeof said, f, a);
    va_end(a);
}
static const char *path(const char *file) {
    static char p[320];
    snprintf(p, sizeof p, "%s/.config/xessb/%s", getenv("HOME"), file);
    return p;
}
static void write_file(const char *file, const char *line) {
    FILE *f = fopen(path(file), "w");
    assert(f);
    fputs(line, f);
    fclose(f);
}
static void write_config(const char *line) { write_file("game-a.conf", line); }
static int sharpness_of(const char *program) {
    exe = program;
    g_sharpness = 0;
    ov_load();
    return g_sharpness;
}
static void per_game(void) {
    char text[2048];
    assert(!unlink(path("game-a.conf"))); // saved by the caller
    // no file of its own: the shared one, which saving leaves as it is
    write_file("config", "sharpness=10\n");
    assert(sharpness_of("/opt/a/game-a") == 10);
    char want[1400];
    int n = snprintf(want, sizeof want, "settings: read %s, ", path("config"));
    snprintf(want + n, sizeof want - n, "saved to %s", path("game-a.conf"));
    assert(!strcmp(said, want));
    g_sharpness = 20;
    ov_save();
    FILE *f = fopen(path("config"), "r");
    assert(f);
    text[fread(text, 1, sizeof text - 1, f)] = 0;
    fclose(f);
    assert(!strcmp(text, "sharpness=10\n"));
    // the other game still has the shared one, and then its own: the two do not mix
    assert(sharpness_of("/opt/a/game-b") == 10);
    g_sharpness = 30;
    ov_save();
    assert(sharpness_of("/opt/a/game-a") == 20 && sharpness_of("/opt/a/game-b") == 30);
    // by the name alone, also once the executable has been replaced
    assert(sharpness_of("/tmp/.mount_b2/game-a") == 20 && sharpness_of("/opt/a/game-b (deleted)") == 30);
    // with its own file the shared one is not read, not even for a key that is not in its own
    write_file("game-a.conf", "perf=1\n");
    assert(sharpness_of("/opt/a/game-a") == 0);
    // the name cannot be read: the shared file, read and written
    assert(sharpness_of(NULL) == 10);
    g_sharpness = 40;
    ov_save();
    assert(sharpness_of(NULL) == 40);
    assert(!unlink(path("config")) && !unlink(path("game-a.conf")) && !unlink(path("game-b.conf")));
    exe = "/opt/a/game-a";
}
int main(void) {
    char d[320];
    snprintf(d, sizeof d, "%s/.config", getenv("HOME"));
    mkdir(d, 0755);
    OV.padkey = 1 << 5;
    ov_save();
    OV.padkey = 0;
    ov_load();
    assert(OV.padkey == 1 << 5);
    per_game();
    static const struct {
        const char *line;
        int got;
    } k[] = {{"menu_pad=32\n", 32},          // Guide alone
             {"menu_pad=3\n", 3},            // A+B
             {"menu_pad=80\n", PAD_DEFAULT}, // Select+Start
             {"menu_pad=0\n", PAD_DEFAULT},
             {"menu_pad=1\n", PAD_DEFAULT},       // A alone
             {"menu_pad=2048\n", PAD_DEFAULT},    // d-pad up alone
             {"menu_pad=-5\n", PAD_DEFAULT},
             {"menu_pad=124\n", PAD_DEFAULT},     // five buttons
             {"menu_pad=2097152\n", PAD_DEFAULT}, // a button that does not exist
             {"menu_pad=1e12\n", PAD_DEFAULT},
             {"menu_pad=nan\n", PAD_DEFAULT}};
    for (int i = 0; i < (int)(sizeof k / sizeof *k); i++) {
        OV.padkey = 1 << 7;
        write_config(k[i].line);
        ov_load();
        assert(OV.padkey == k[i].got);
    }
    // Warn on every HUD loss: saved, loaded back, and taken from the live control
    g_hud_warn = 1;
    ov_save();
    g_hud_warn = 0;
    ov_load();
    assert(g_hud_warn == 1);
    write_config("hud_warn=0\n");
    FILE *f = fopen(path("game-a.conf"), "r");
    assert(f);
    opts_read(f, IN_CTL);
    fclose(f);
    assert(!g_hud_warn);
    puts("config: ok");
    return 0;
}

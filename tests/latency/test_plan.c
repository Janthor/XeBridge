// The app's plan file, outside any window: set_option, next_block and write_ctl of app.c. Built and run by
// ../test_measures.py, which gives it an empty folder
#define main app_main
#include "app.c"
#undef main
#include <assert.h>

int main(int argc, char **argv) {
    char path[512], ctl[512], got[64] = {0};
    setenv("XDG_RUNTIME_DIR", argv[1], 1);
    snprintf(path, sizeof path, "%s/plan.txt", argv[1]);
    FILE *w = fopen(path, "w"), *r = fopen(path, "r");
    assert(w && r && next_block(r) == 0);
    fputs("segundos=9 comandos=24 seed=2 fps=36 settle=2000 frames=64 gap=100 share=0.4 ctl=fg_mult=3;pace=2\n"
          "segundos=1 ",
          w);
    fflush(w);
    assert(next_block(r) == 1);
    assert(opt.seconds == 9 && opt.commands == 24 && opt.seed == 2 && opt.fps == 36 && opt.settle == 2000);
    assert(opt.share == 0.4 && opt.frames == 64 && opt.gap == 100);
    snprintf(ctl, sizeof ctl, "%s/xessb/ctl.%d", argv[1], (int)getpid());
    FILE *c = fopen(ctl, "r");
    assert(c && fread(got, 1, sizeof got - 1, c) && !strcmp(got, "fg_mult=3\npace=2\n"));
    assert(next_block(r) == 0); // half a line: not yet
    fputs("comandos=0 gpu=25\nend\n", w);
    fflush(w);
    assert(next_block(r) == 1 && opt.seconds == 1 && opt.commands == 0 && opt.gpu == 25);
    assert(opt.share < 0 && !opt.ctl[0] && !opt.frames && opt.gap == 200); // a line's own: not kept from the one before
    assert(next_block(r) == -1);
    return 0;
}

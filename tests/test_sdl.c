// The layer's SDL hooking on a real SDL library, outside any game: dummy video, a virtual controller. The library is
// the argument (SDL3, SDL2 or sdl2-compat). Built and run by test_menu.py, which also builds it as a shared object to
// check that hooking keeps the code SDL now points into loaded
#include "../src/layer/input_sdl.c"
#include <SDL3/SDL.h> // types only: the functions come from the library under test
#include <assert.h>

struct OvState OV = {.key = 74, .padkey = PAD_DEFAULT, .hov = -1, .drag = -1, .ok = 1, .hudok = 1};
struct GameSc SW = {.w = 2560, .h = 1440};
static char logged[4096];
void LOG(const char *f, ...) {
    size_t n = strlen(logged);
    va_list a;
    va_start(a, f);
    vsnprintf(logged + n, sizeof logged - n, f, a);
    va_end(a);
}
double now_ms(void) { return 5000; }
static int pressed; // the last control the menu got from the pad
void ov_pad(int sc) { pressed = sc; }
void ov_key(int sc, int repeat) {}
void ov_mouse(int type, int button, int x, int y) {}
void ov_release(void) {}
const char *sc_name(int sc) { return "Home"; }
const char *pad_name(uint32_t buttons) { return "Select+Start"; }
void ov_pad_bound(uint32_t buttons) {}

static void *so;
#define SDL(ret, name, ...) ((ret (*)(__VA_ARGS__))dlsym(so, #name))

int main(int argc, char **argv) {
    setenv("SDL_VIDEODRIVER", "dummy", 1), setenv("SDL_AUDIODRIVER", "dummy", 1);
    setenv("SDL_JOYSTICK_HIDAPI", "0", 1), setenv("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1", 1);
    so = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL); // as an engine loads it: found by its soname only
    assert(so);
    int s3 = dlsym(so, "SDL_GetPrimaryDisplay") != NULL;
    SDL(int, SDL_Init, uint32_t)(0x20 | 0x200 | 0x2000); // video, joystick, gamepad
    void *pad, *joy;
    if (s3) {
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD, desc.naxes = 6, desc.nbuttons = 15, desc.nhats = 1;
        desc.name = "xessb test";
        uint32_t id = SDL(uint32_t, SDL_AttachVirtualJoystick, const void *)(&desc);
        assert(id);
        pad = SDL(void *, SDL_OpenGamepad, uint32_t)(id);
        joy = SDL(void *, SDL_GetGamepadJoystick, void *)(pad);
    } else {
        int i = SDL(int, SDL_JoystickAttachVirtual, int, int, int, int)(1, 6, 15, 1);
        assert(i >= 0);
        pad = SDL(void *, SDL_GameControllerOpen, int)(i);
        joy = SDL(void *, SDL_GameControllerGetJoystick, void *)(pad);
    }
    assert(pad && joy);
    void (*pump)(void) = SDL(void, SDL_PumpEvents, void);
    int (*set)(void *, int, uint8_t) =
        s3 ? SDL(int, SDL_SetJoystickVirtualButton, void *, int, uint8_t)
           : SDL(int, SDL_JoystickSetVirtualButton, void *, int, uint8_t);
#define PRESS(b, d) (set(joy, b, d), pump(), pump())
    uint8_t (*button)(void *, int) = s3 ? SDL(uint8_t, SDL_GetGamepadButton, void *, int)
                                        : SDL(uint8_t, SDL_GameControllerGetButton, void *, int);
    uint8_t (*jbutton)(void *, int) = s3 ? SDL(uint8_t, SDL_GetJoystickButton, void *, int)
                                         : SDL(uint8_t, SDL_JoystickGetButton, void *, int);
    const uint8_t *(*keys)(int *) = SDL(const uint8_t *, SDL_GetKeyboardState, int *);
    int (*mod)(void) = SDL(int, SDL_GetModState, void);
    uint32_t (*mouse)(void *, void *) = SDL(uint32_t, SDL_GetMouseState, void *, void *);
    uint32_t (*rel)(void *, void *) = SDL(uint32_t, SDL_GetRelativeMouseState, void *, void *);
    int n = 0, m = 0;
    const uint8_t *own = keys(&n);
    PRESS(0, 1);
    assert(button(pad, 0) && jbutton(joy, 0));

    ov_hook_sdl();
    // every query of this library was taken (sdl2-compat: at the SDL3 under it)
    assert(OV.hooked && !strstr(logged, "left to the game"));
    printf("  %s: %s\n", argv[1], logged);
    assert(button(pad, 0) && jbutton(joy, 0) && keys(&m) == own && m == n && n == 512);

    OV.open = 1;
    assert(!button(pad, 0) && !jbutton(joy, 0) && !mod() && !mouse(NULL, NULL) && !rel(NULL, NULL));
    assert(keys(&m) != own && m == n);
    PRESS(12, 1); // d-pad down: SDL's own calls do not go through the table, so the menu still gets it
    assert(pressed == 81 && !button(pad, 12));
    PRESS(12, 0);

    OV.open = 0; // closed with A still held
    assert(!button(pad, 0) && !jbutton(joy, 0));
    PRESS(0, 0);
    assert(!button(pad, 0) && !jbutton(joy, 0) && keys(NULL) == own);
    PRESS(0, 1);
    assert(button(pad, 0) && jbutton(joy, 0));
    return 0;
}

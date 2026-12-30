// Where the scene draws the mark and the frame number, in render pixels. Included by scene.comp, app.c and probe.c
#define RENDER_W 1707
#define RENDER_H 960
#define MARK_X 96
#define MARK_Y 32
#define MARK_SIZE 320
#define CODE_X 96 // one square per bit of the frame number in Gray code, bit 0 first
#define CODE_Y 704
#define CODE_SIZE 32
#define CODE_STEP 48
#define CODE_BITS 16
#define MARK_DARK 0.1 // away from black and white, so that the upscaler has nothing to clip
#define MARK_LIGHT 0.8

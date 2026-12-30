#include <stddef.h>
#include "common.h"
#include "config.h"
#include "fg.h"
#include "hudmatch.h"
#include "hudpass.h"
#include "xess.h"
#include "hud.inc"

// between samples; longer while there is no T, as each one is then a whole search (half a second of a core)
#define SAMPLE_MS 200.0
#define SEARCH_MS 1000.0
#define SLOW_MS 5000.0 // once the user has been told it was not found
#define SHARE_MS 30000.0 // between the log's lines of the share marked

_Static_assert(HM_SLOTS == FG_SLOTS, "hm_net_frame's slots are FG_SLOTS");

// as hud.comp declares it
typedef struct {
    uint32_t lut[HM_LEVELS], count;
} State;
typedef struct {
    int32_t size[2], off[2];
    uint32_t perm, whole, flt;
} Push;
typedef struct {
    VkBuffer b;
    VkDeviceMemory m;
    void *p;
} Buf;

static struct {
    VkDevice dev; // the pipeline's
    VkDescriptorSetLayout dl;
    VkPipelineLayout pl;
    VkPipeline pipe;
    // for one size
    uint32_t w, h, frame;
    VkImage hud[FG_SLOTS], back[FG_SLOTS];
    VkImageView vhud[FG_SLOTS], vback[FG_SLOTS]; // vhud: of the scene's image
    int flt;                                      // XeSS' output is float,
    int wide;                                     // of 16 bits per channel: two words a pixel in a sample
    VkImage own[FG_SLOTS];                        // where a float scene is captured
    VkDeviceMemory ownm[FG_SLOTS];
    Buf out, state, counts, sample; // counts: state's count of each slot's frame, where the CPU reads it
    int made;
    HmNet net;
    // the learner: a sample is copied by the GPU (in the command buffer of `slot`), then read by its thread
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t th;
    int running, quit;
    enum { S_FREE, S_GPU, S_CPU } sample_at;
    uint32_t slot, seq;
    double next;
    uint32_t *words;
    HudMatch *hm;
    HmT t; // under mu
    // for the notice: written by their thread alone, read without a lock by the menu's and the HUD's
    const char *volatile why; // hp_can's "no"
    volatile int missed, broken, lost;
    volatile int found; // the HUD was separated once: of the launch, not of the pass
    HmWatch watch;
    double seen; // when the watch last counted a frame
    double share; // when the share marked is next logged
} P = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

static void log_once(const char *why) {
    static const char *last;
    if (why != last)
        LOG("frame generation: no HUD-less color: %s (the game's HUD is interpolated)", why);
    last = why;
}

static int has_compute(Dev *D, uint32_t qfam) {
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)D->inst->gipa(
        D->inst->h, "vkGetPhysicalDeviceQueueFamilyProperties");
    VkQueueFamilyProperties q[16];
    uint32_t n = 16;
    if (!get)
        return 0;
    get(D->phys, &n, q);
    return qfam < n && q[qfam].queueFlags & VK_QUEUE_COMPUTE_BIT;
}

static int make_pipeline(Dev *D) {
    if (P.pipe && P.dev == D->h)
        return 1;
    P.pipe = VK_NULL_HANDLE;
    VkDescriptorSetLayoutBinding b[4];
    for (int i = 0; i < 4; i++)
        b[i] = (VkDescriptorSetLayoutBinding){
            (uint32_t)i, i < 2 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
            VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL,
                                          VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, 4, b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &P.dl, 1, &pr};
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof hud_comp_spv,
                                   hud_comp_spv};
    VkShaderModule mod;
    if (D->CreateDescriptorSetLayout(D->h, &di, NULL, &P.dl) || D->CreatePipelineLayout(D->h, &li, NULL, &P.pl) ||
        D->CreateShaderModule(D->h, &mi, NULL, &mod))
        return 0;
    VkComputePipelineCreateInfo ci = {
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        NULL,
        0,
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", NULL},
        P.pl,
        VK_NULL_HANDLE,
        0};
    if (D->CreateComputePipelines(D->h, VK_NULL_HANDLE, 1, &ci, NULL, &P.pipe))
        P.pipe = VK_NULL_HANDLE;
    P.dev = D->h;
    return P.pipe != VK_NULL_HANDLE;
}

static int rgba8(VkFormat f) {
    return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_UNORM ||
           f == VK_FORMAT_B8G8R8A8_SRGB;
}

int hp_float(VkFormat f) { return f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || f == VK_FORMAT_R16G16B16A16_SFLOAT; }

VkImage hp_scene(uint32_t slot) { return P.made && P.flt ? P.own[slot] : VK_NULL_HANDLE; }

// (the reasons also go on screen: 31 characters at most)
int hp_can(Dev *D, uint32_t qfam, uint32_t w, uint32_t h, int same_size, VkFormat of, VkFormat sfmt) {
    const char *e = getenv("XESSB_SHARE"); // (src/pe/fg.cpp: 0 and o keep the inputs in host memory)
    const char *why = !same_size                     ? "upscale is not the screen size"
                      : !rgba8(of) && !hp_float(of)  ? "scene format not supported"
                      : !rgba8(sfmt)                 ? "screen format not supported"
                      : e && (*e == '0' || *e == 'o') ? "inputs go through host memory"
                      : w < HM_SIDE || h < HM_SIDE   ? "the window is too small"
                      : !D->CmdPushDescriptorSet || !has_compute(D, qfam) ? "the game's queue has no compute"
                      : !make_pipeline(D)                                 ? "the pass could not be made"
                                                                          : NULL;
    if (why)
        log_once(why);
    P.why = why;
    return !why;
}

static HmSay say;

unsigned hp_notices(void) { return say.n; }

const char *hp_notice(void) {
    // nothing before XeSS has upscaled a frame of the game: what the bridge draws until then is not the game's. 1x, FG
    // off and "Interpolate Game HUD" interpolate the HUD by choice
    if (!g_exec || FG.state != 1 || fg_bypass() || g_interp_hud)
        return NULL;
    const char *na = !FG.hud ? P.why
                     : !FG.shared_in ? "inputs go through host memory"
                     : !P.made       ? "the pass could not be made"
                                     : NULL;
    return hm_say(&say, now_ms(), hm_why(na, P.missed, P.broken, P.lost, P.found, g_hud_warn));
}

// words of one tile in the sample's buffer
static size_t raw_tile(void) { return HM_N * HM_N + (size_t)HM_SIDE * HM_SIDE * (P.wide ? 2 : 1); }

// an unsigned code of 5 bits of exponent and 6 of mantissa (hud.comp's code) from a half float
static uint32_t half_code(uint16_t h) { return h & 0x8000 ? 0 : h >> 4 > 2047 ? 2047 : h >> 4; }

// the sample as hudmatch.c takes it: a half float scene packed as B10G11R11
static void sample_words(uint32_t *out, const uint32_t *in) {
    if (!P.wide) {
        memcpy(out, in, HM_WORDS * 4);
        return;
    }
    for (int i = 0; i < HM_TILES; i++, out += HM_TILE, in += raw_tile()) {
        memcpy(out, in, HM_N * HM_N * 4);
        const uint16_t *h = (const uint16_t *)(in + HM_N * HM_N);
        for (int k = 0; k < HM_SIDE * HM_SIDE; k++, h += 4)
            out[HM_N * HM_N + k] = half_code(h[0]) | half_code(h[1]) << 11 | (half_code(h[2]) >> 1) << 22;
    }
}

// host: mapped for the CPU. want first, then without what the driver may not have
static int buf_make(Dev *D, Buf *b, uint64_t size, VkBufferUsageFlags usage, VkMemoryPropertyFlags want,
                    VkMemoryPropertyFlags must) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, usage, VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer nb;
    if (D->CreateBuffer(D->h, &bi, NULL, &nb))
        return 0;
    b->b = nb;
    VkMemoryRequirements rq;
    D->GetBufferMemoryRequirements(D->h, nb, &rq);
    int t = dev_memtype(D, rq.memoryTypeBits, want);
    if (t < 0)
        t = dev_memtype(D, rq.memoryTypeBits, must);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, (uint32_t)t};
    VkDeviceMemory nm;
    if (t < 0 || D->AllocateMemory(D->h, &ai, NULL, &nm))
        return 0;
    b->m = nm;
    if (D->BindBufferMemory(D->h, nb, nm, 0))
        return 0;
    return !(must & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) || !D->MapMemory(D->h, nm, 0, VK_WHOLE_SIZE, 0, &b->p);
}

static void *learn(void *arg) {
    // where the log shows the curve: scene levels, and for a float scene the codes of these values
    static const struct {
        const char *name;
        int level;
    } at[2][4] = {{{"32", 32}, {"64", 64}, {"128", 128}, {"192", 192}},
                  {{"1/8", 12 << 6}, {"1/4", 13 << 6}, {"1/2", 14 << 6}, {"3/4", 14 << 6 | 32}}};
    pthread_mutex_lock(&P.mu);
    while (!P.quit) {
        if (P.sample_at != S_CPU) {
            pthread_cond_wait(&P.cv, &P.mu);
            continue;
        }
        pthread_mutex_unlock(&P.mu);
        double t0 = now_ms();
        sample_words(P.words, P.sample.p); // (the buffer's memory may be slow to read at random)
        int changed = hm_sample(P.hm, P.words);
        const HmT *t = hm_get(P.hm);
        if (changed) {
            char s[128];
            int n = 0;
            for (int i = 0; i < 4; i++) {
                n += snprintf(s + n, sizeof s - n, " %s:", at[P.flt][i].name);
                uint32_t e = t->lut[at[P.flt][i].level];
                for (int c = 0; c < 3; c++)
                    n += e >> (24 + c) & 1 ? snprintf(s + n, sizeof s - n, "%s%u", c ? "/" : "", e >> (8 * c) & 255)
                                           : snprintf(s + n, sizeof s - n, "%s-", c ? "/" : "");
            }
            LOG("HUD-less: the game's last pass found in %.0f ms: channels %d%d%d, offset %+d,%+d, curve%s",
                now_ms() - t0, t->perm[0], t->perm[1], t->perm[2], t->dx, t->dy, s);
        }
        pthread_mutex_lock(&P.mu);
        P.t = *t;
        P.sample_at = S_FREE;
        int missed = hm_missed(P.hm);
        if (missed && !P.missed)
            LOG("HUD-less: the game's last pass not found in %d samples of a scene: the game's HUD is interpolated",
                HM_MISSES);
        P.missed = missed;
        P.lost = hm_lost(P.hm);
        if (hm_held(P.hm) && !P.found) {
            P.found = 1;
            LOG("HUD-less: the game's HUD is separated");
        }
        P.next = now_ms() + (t->valid ? SAMPLE_MS : missed ? SLOW_MS : SEARCH_MS);
    }
    pthread_mutex_unlock(&P.mu);
    return NULL;
}

void hp_free(Dev *D) {
    if (P.running) {
        pthread_mutex_lock(&P.mu);
        P.quit = 1;
        pthread_cond_signal(&P.cv);
        pthread_mutex_unlock(&P.mu);
        pthread_join(P.th, NULL);
        P.running = 0;
    }
    PFN_vkDestroyImageView dv = (PFN_vkDestroyImageView)D->gdpa(D->h, "vkDestroyImageView");
    PFN_vkDestroyBuffer db = (PFN_vkDestroyBuffer)D->gdpa(D->h, "vkDestroyBuffer");
    PFN_vkFreeMemory fm = (PFN_vkFreeMemory)D->gdpa(D->h, "vkFreeMemory");
    for (int s = 0; s < FG_SLOTS; s++) {
        if (P.vhud[s])
            dv(D->h, P.vhud[s], NULL);
        if (P.vback[s])
            dv(D->h, P.vback[s], NULL);
        P.vhud[s] = P.vback[s] = VK_NULL_HANDLE;
        P.hud[s] = P.back[s] = VK_NULL_HANDLE;
        if (P.own[s])
            ((PFN_vkDestroyImage)D->gdpa(D->h, "vkDestroyImage"))(D->h, P.own[s], NULL);
        if (P.ownm[s])
            fm(D->h, P.ownm[s], NULL);
        P.own[s] = VK_NULL_HANDLE;
        P.ownm[s] = VK_NULL_HANDLE;
    }
    Buf *const bufs[] = {&P.out, &P.state, &P.counts, &P.sample};
    for (int i = 0; i < 4; i++) {
        if (bufs[i]->b)
            db(D->h, bufs[i]->b, NULL);
        if (bufs[i]->m)
            fm(D->h, bufs[i]->m, NULL);
        *bufs[i] = (Buf){0};
    }
    free(P.words);
    hm_free(P.hm);
    P.words = NULL;
    P.hm = NULL;
    P.made = 0;
}

static int own_make(Dev *D, int s, VkFormat fmt) {
    VkImageCreateInfo ic = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                            NULL,
                            0,
                            VK_IMAGE_TYPE_2D,
                            fmt,
                            {P.w, P.h, 1},
                            1,
                            1,
                            VK_SAMPLE_COUNT_1_BIT,
                            VK_IMAGE_TILING_OPTIMAL,
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                VK_IMAGE_USAGE_SAMPLED_BIT,
                            VK_SHARING_MODE_EXCLUSIVE,
                            0,
                            NULL,
                            VK_IMAGE_LAYOUT_UNDEFINED};
    VkImage img;
    if (D->CreateImage(D->h, &ic, NULL, &img))
        return 0;
    P.own[s] = img;
    VkMemoryRequirements rq;
    D->GetImageMemoryRequirements(D->h, img, &rq);
    int t = dev_memtype(D, rq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, (uint32_t)t};
    VkDeviceMemory m;
    if (t < 0 || D->AllocateMemory(D->h, &ai, NULL, &m))
        return 0;
    P.ownm[s] = m;
    return !D->BindImageMemory(D->h, img, m, 0);
}

void hp_make(Dev *D, VkFormat fmt, VkFormat of, uint32_t w, uint32_t h, const VkImage hud[FG_SLOTS],
             const VkImage back[FG_SLOTS]) {
    hp_free(D);
    P.flt = hp_float(of);
    P.wide = of == VK_FORMAT_R16G16B16A16_SFLOAT;
    P.w = w;
    P.h = h;
    memcpy(P.hud, hud, sizeof P.hud);
    memcpy(P.back, back, sizeof P.back);
    // the bytes as they are in memory, which is what the learner sees in its copies
    const VkComponentMapping swap = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_R,
                                     VK_COMPONENT_SWIZZLE_IDENTITY},
                             same = {0, 0, 0, 0};
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                NULL,
                                0,
                                VK_NULL_HANDLE,
                                VK_IMAGE_VIEW_TYPE_2D,
                                fmt,
                                fmt == VK_FORMAT_B8G8R8A8_UNORM ? swap : same,
                                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    int ok = 1;
    for (int s = 0; ok && s < FG_SLOTS; s++) {
        VkImageView v;
        VkImageViewCreateInfo sv = vi;
        sv.image = hud[s];
        if (P.flt) { // read by its value: no channels to swap
            ok = own_make(D, s, of);
            sv.image = P.own[s];
            sv.format = of;
            sv.components = same;
        }
        ok = ok && !D->CreateImageView(D->h, &sv, NULL, &v);
        P.vhud[s] = ok ? v : VK_NULL_HANDLE;
        vi.image = back[s];
        ok = ok && !D->CreateImageView(D->h, &vi, NULL, &v);
        P.vback[s] = ok ? v : VK_NULL_HANDLE;
    }
    const VkMemoryPropertyFlags local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    ok = ok &&
         buf_make(D, &P.out, (uint64_t)w * h * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                  local, local) &&
         // in device memory, where the pass is fast; the CPU reads a copy of the count
         buf_make(D, &P.state, sizeof(State),
                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                      VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                  local, local) &&
         buf_make(D, &P.counts, FG_SLOTS * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                  host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, host) &&
         buf_make(D, &P.sample, HM_TILES * raw_tile() * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                  host | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, host);
    P.words = malloc(HM_WORDS * 4);
    P.hm = hm_new(P.flt);
    P.t.valid = 0;
    P.sample_at = S_FREE;
    P.next = 0;
    P.quit = 0;
    P.net = (HmNet){0};
    P.watch = (HmWatch){0};
    P.missed = P.broken = P.lost = 0;
    P.seen = P.share = 0;
    if (ok && P.words && P.hm) {
        memset(P.counts.p, 0, FG_SLOTS * 4);
        P.running = !pthread_create(&P.th, NULL, learn, NULL);
    }
    P.made = P.running;
    if (!P.made)
        LOG("HUD-less: the pass could not be made: XeFG is given the final image (the game's HUD is interpolated)");
}

// between the pass's own steps, and to the CPU's reads of what was written
static void mbar(Dev *D, VkCommandBuffer c) {
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT,
                         VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
    D->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}

static void record_sample(Dev *D, VkCommandBuffer c, uint32_t slot) {
    VkBufferImageCopy r[HM_TILES * 2];
    for (int i = 0; i < HM_TILES; i++) {
        uint32_t x, y;
        hm_tile(P.w, P.h, P.seq, i, &x, &y);
        uint64_t at = (uint64_t)i * raw_tile() * 4;
        r[i] =
            (VkBufferImageCopy){at, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {(int)x, (int)y, 0}, {HM_N, HM_N, 1}};
        r[HM_TILES + i] = (VkBufferImageCopy){
            at + HM_N * HM_N * 4, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {(int)x - HM_M, (int)y - HM_M, 0},
            {HM_SIDE, HM_SIDE, 1}};
    }
    D->CmdCopyImageToBuffer(c, P.back[slot], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, P.sample.b, HM_TILES, r);
    D->CmdCopyImageToBuffer(c, P.own[slot] ? P.own[slot] : P.hud[slot], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            P.sample.b, HM_TILES, r + HM_TILES);
    mbar(D, c);
    P.seq++;
}

static void record_pass(Dev *D, VkCommandBuffer c, uint32_t slot, const HmT *t, int whole) {
    State s = {0};
    memcpy(s.lut, t->lut, sizeof s.lut);
    D->CmdUpdateBuffer(c, P.state.b, 0, sizeof s, &s);
    mbar(D, c);
    VkDescriptorImageInfo ii[2] = {{VK_NULL_HANDLE, P.vhud[slot], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                   {VK_NULL_HANDLE, P.vback[slot], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkDescriptorBufferInfo bi[2] = {{P.out.b, 0, VK_WHOLE_SIZE}, {P.state.b, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet w[4];
    for (int i = 0; i < 4; i++)
        w[i] = (VkWriteDescriptorSet){VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                      NULL,
                                      VK_NULL_HANDLE,
                                      (uint32_t)i,
                                      0,
                                      1,
                                      i < 2 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                      i < 2 ? &ii[i] : NULL,
                                      i < 2 ? NULL : &bi[i - 2],
                                      NULL};
    D->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, P.pipe);
    D->CmdPushDescriptorSet(c, VK_PIPELINE_BIND_POINT_COMPUTE, P.pl, 0, 4, w);
    uint32_t perm = (uint32_t)(t->perm[0] | t->perm[1] << 2 | t->perm[2] << 4);
    Push pc = {{(int)P.w, (int)P.h}, {t->dx, t->dy}, perm, (uint32_t)whole, (uint32_t)t->flt};
    D->CmdPushConstants(c, P.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    D->CmdDispatch(c, (P.w + 7) / 8, (P.h + 7) / 8, 1);
    mbar(D, c);
    VkBufferCopy count = {offsetof(State, count), slot * 4, 4};
    D->CmdCopyBuffer(c, P.state.b, P.counts.b, 1, &count);
    mbar(D, c);
}

// the time the safety net was up, of the time the pass ran (a gap between frames is not counted)
static void watch_frame(void) {
    double t = now_ms(), dt = P.seen ? (t - P.seen) / 1000.0 : 0;
    P.seen = t;
    int broken = hm_watch(&P.watch, dt < 0.1 ? dt : 0.1, P.net.net);
    if (broken && !P.broken)
        LOG("HUD-less: the safety net is up most of the time: the game's HUD is interpolated");
    P.broken = broken;
    // the net does not catch a T learned by half, which marks less than it takes: the log says how much is marked
    if (P.net.composed && t >= P.share) {
        P.share = t + SHARE_MS;
        LOG("HUD-less: %.1f%% of the screen marked as the game's HUD", 100.0 * P.net.last / ((double)P.w * P.h));
    }
}

// the kind of image this frame gets, from the counts of the frames that have run (none is waited for); 1: another kind
// than the frame before
static int net_frame(Dev *D, uint32_t slot, const VkFence *fence, int known) {
    int done[HM_SLOTS], turned, forced = g_test_hud_net && (P.frame++ >> 3 & 1); // (a test's: 8 frames each way)
    for (int i = 0; i < HM_SLOTS; i++)
        done[i] = P.net.at[i] && D->GetFenceStatus(D->h, fence[i]) == VK_SUCCESS;
    int changed = hm_net_frame(&P.net, (int)slot, done, P.counts.p, P.w * P.h, known, forced, &turned);
    if (turned)
        LOG("HUD-less: safety net %s, %.1f%% of the screen marked%s", turned > 0 ? "on" : "off",
            100.0 * P.net.marked / ((double)P.w * P.h), turned > 0 ? ": XeFG is given the final image" : "");
    return changed;
}

int hp_record(Dev *D, VkCommandBuffer c, uint32_t slot, const VkFence *fence, int compose, int *changed) {
    *changed = 0;
    VkImage hud = P.hud[slot], back = P.back[slot], scene = P.own[slot] ? P.own[slot] : hud;
    if (!hud || !back)
        return 0;
    HmT t = {0};
    int sample = 0;
    if (P.made && compose) {
        pthread_mutex_lock(&P.mu);
        // (its slot is not submitted again before its fence has signalled: this is read before that)
        if (P.sample_at == S_GPU && D->GetFenceStatus(D->h, fence[P.slot]) == VK_SUCCESS) {
            P.sample_at = S_CPU;
            pthread_cond_signal(&P.cv);
        }
        sample = P.sample_at == S_FREE && now_ms() >= P.next;
        if (sample) {
            P.sample_at = S_GPU;
            P.slot = slot;
        }
        t = P.t;
        pthread_mutex_unlock(&P.mu);
        *changed = net_frame(D, slot, fence, t.valid);
        if (t.valid)
            watch_frame();
    }
    const VkImageLayout dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        read = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkImageLayout ls = dst; // the scene's
    ibar(D, c, back, VK_IMAGE_ASPECT_COLOR_BIT, dst, src);
    if (P.flt) // nothing was captured into it, and all of it is written below
        ibar(D, c, hud, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, dst);
    if (sample) {
        ibar(D, c, scene, VK_IMAGE_ASPECT_COLOR_BIT, ls, src);
        ls = src;
        record_sample(D, c, slot);
    }
    if (t.valid) { // counted even with the net up: that is how it comes down
        ibar(D, c, scene, VK_IMAGE_ASPECT_COLOR_BIT, ls, read);
        ibar(D, c, back, VK_IMAGE_ASPECT_COLOR_BIT, src, read);
        record_pass(D, c, slot, &t, !P.net.composed);
        ibar(D, c, scene, VK_IMAGE_ASPECT_COLOR_BIT, read, dst);
        ibar(D, c, back, VK_IMAGE_ASPECT_COLOR_BIT, read, dst);
        VkBufferImageCopy all = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {P.w, P.h, 1}};
        D->CmdCopyBufferToImage(c, P.out.b, hud, dst, 1, &all);
        if (g_test_hud_show && P.net.composed) // what XeFG is given in the final's place too: on the screen
            D->CmdCopyBufferToImage(c, P.out.b, back, dst, 1, &all);
    } else { // T not known: the final image, never the scene as it is
        ibar(D, c, scene, VK_IMAGE_ASPECT_COLOR_BIT, ls, dst);
        VkImageCopy ic = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          {0, 0, 0},
                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          {0, 0, 0},
                          {P.w, P.h, 1}};
        D->CmdCopyImage(c, back, src, hud, dst, 1, &ic);
        ibar(D, c, back, VK_IMAGE_ASPECT_COLOR_BIT, src, dst);
    }
    return t.valid && P.net.composed;
}

#include "common.h"
#include "spirv.h"
#include "xess.h"
#include "track.h"
#include "fsr.h"
#include "fg.h"
#include "config.h"
#include "device.h"

static void read_consts(CB *b, const Mod *m, const Bind *u) {
    BufI *bi = map_get(&g_bufs, (uint64_t)u->buf);
    {
        static int n;
        if (n++ < 6) {
            MemI *q = bi ? map_get(&g_mem, (uint64_t)bi->mem) : NULL;
            LOG("consts: buf %p tracked %d mem %d ptr %p off %lu+%lu", (void *)u->buf, bi != NULL, q != NULL,
                q ? (void *)q->ptr : NULL, bi ? (unsigned long)bi->off : 0, (unsigned long)u->off);
        }
    }
    if (!bi)
        return;
    MemI *mi = map_get(&g_mem, (uint64_t)bi->mem);
    if (!mi || !mi->ptr)
        return;
    const uint8_t *p = mi->ptr + bi->off + u->off;
    Consts *c = &b->c;
    int o;
#define F(n, dst, cnt)                                                                                                 \
    if ((o = mod_mem(m, n)) >= 0)                                                                                      \
    memcpy(dst, p + o, (cnt) * 4)
    F("fJitter", c->jitter, 2);
    F("fMotionVectorScale", c->mv_scale, 2);
    F("fDeltaTime", &c->dtime, 1);
    F("fFrameIndex", &c->frame_index, 1);
    F("fDeviceToViewDepth", c->d2v, 4);
    F("iRenderSize", c->render, 2);
    F("iUpscaleSize", c->upscale, 2);
    F("fDeltaPreExposure", &c->pre_exposure, 1);
    F("fTanHalfFOV", &c->tan_half_fov, 1);
    // FSR 2 (cbFSR2). Its -Os build leaves each pass only the members it reads, so each value comes from whichever pass
    // has it. The frame index is an integer; 2.0 and 2.1 also name the vector scale differently
    if (m->v2) {
        F("MotionVectorScale", c->mv_scale, 2);
        int32_t fi;
        if ((o = mod_mem(m, "iFrameIndex")) >= 0 || (o = mod_mem(m, "uFrameIndex")) >= 0) {
            memcpy(&fi, p + o, 4);
            c->frame_index = (float)fi;
        }
        // 2.0 and 2.1 have fixed depth factors, {a, -1, k}, for view depth k / (depth + a); 2.2 has {a, k} for
        // k / (depth - a), k > 0 meaning inverted. Turn the first into the second
        if (mod_mem(m, "fDeviceToViewDepth") >= 0) {
            if (c->d2v[1] == -1.0f && (c->d2v[2] == 0.1f || c->d2v[2] == -0.200019985f)) {
                c->d2v[0] = -c->d2v[0];
                c->d2v[1] = c->d2v[2];
            } else
                c->tan_half_fov = c->d2v[2]; // the same number as fTanHalfFOV, which no 2.2 pass keeps
        }
    }
    // FSR 4 (MLSR_Optimized_Constants)
    F("jitter", c->jitter, 2);
    F("mv_scale", c->mv_scale, 2);
    F("width_lr", &c->render[0], 1);
    F("height_lr", &c->render[1], 1);
    F("inv_size", c->inv_size, 2);
    F("reset", &c->reset, 1);
    F("rcas_enabled", &c->rcas, 1);
    c->ok = c->render[0] > 0;
}

static int vinfo(const Snap *s, xess_vk_image_view_info *o, uint32_t *w, uint32_t *h, VkFormat *fmt) {
    ViewI *v = map_get(&g_views, (uint64_t)s->view);
    if (!v)
        return 0;
    ImgI *i = map_get(&g_imgs, (uint64_t)v->img);
    if (!i)
        return 0;
    o->imageView = s->view;
    o->image = v->img;
    o->subresourceRange = v->r;
    o->format = v->fmt;
    o->width = i->w;
    o->height = i->h;
    if (w)
        *w = i->w;
    if (h)
        *h = i->h;
    if (fmt)
        *fmt = v->fmt;
    return 1;
}
static int run_xess(Dev *D, VkCommandBuffer c, CB *b, const Snap *out) {
    xess_vk_execute_params_t p;
    memset(&p, 0, sizeof p);
    uint32_t ow, oh, cw, ch;
    VkFormat cf, df, mf;
    if (!vinfo(&b->snap[S_COLOR], &p.colorTexture, &cw, &ch, &cf) ||
        !vinfo(&b->snap[S_DEPTH], &p.depthTexture, 0, 0, &df) ||
        !vinfo(&b->snap[S_MV], &p.velocityTexture, 0, 0, &mf) || !vinfo(out, &p.outputTexture, &ow, &oh, 0)) {
        LOG("inputs not tracked (color %d depth %d mv %d)", b->snap[S_COLOR].ok, b->snap[S_DEPTH].ok, b->snap[S_MV].ok);
        return 0;
    }
    {
        int dd = df == VK_FORMAT_D32_SFLOAT || df == VK_FORMAT_D32_SFLOAT_S8_UINT ||
                 df == VK_FORMAT_D24_UNORM_S8_UINT || df == VK_FORMAT_D16_UNORM ||
                 df == VK_FORMAT_X8_D24_UNORM_PACK32 || df == VK_FORMAT_R32_SFLOAT;
        int md = mf == VK_FORMAT_D32_SFLOAT || mf == VK_FORMAT_D32_SFLOAT_S8_UINT ||
                 mf == VK_FORMAT_D24_UNORM_S8_UINT || mf == VK_FORMAT_D16_UNORM || mf == VK_FORMAT_X8_D24_UNORM_PACK32;
        if (!dd && md) {
            Snap t = b->snap[S_DEPTH];
            b->snap[S_DEPTH] = b->snap[S_MV];
            b->snap[S_MV] = t;
            static int w;
            if (!w++)
                LOG("depth and motion vector bindings were swapped (by format): corrected");
            vinfo(&b->snap[S_DEPTH], &p.depthTexture, 0, 0, &df);
            vinfo(&b->snap[S_MV], &p.velocityTexture, 0, 0, &mf);
        }
    }
    uint32_t rw = b->c.ok ? (uint32_t)b->c.render[0] : cw, rh = b->c.ok ? (uint32_t)b->c.render[1] : ch;
    int f4 = b->pipe_mod->fsr4 != F4_NONE;
    if (f4 && b->c.inv_size[0] > 0 && b->c.inv_size[1] > 0) { // FSR 4 may be writing part of a larger image
        uint32_t uw = (uint32_t)(1.0f / b->c.inv_size[0] + 0.5f), uh = (uint32_t)(1.0f / b->c.inv_size[1] + 0.5f);
        if (uw && uh && uw <= ow && uh <= oh)
            ow = uw, oh = uh;
    }
    uint32_t flags = 0;
    int ldr = env_on("XESSB_LDR", 0) || cf == VK_FORMAT_R8G8B8A8_UNORM || cf == VK_FORMAT_B8G8R8A8_UNORM ||
              cf == VK_FORMAT_R8G8B8A8_SRGB || cf == VK_FORMAT_B8G8R8A8_SRGB;
    if (LV.ldr >= 0)
        ldr = LV.ldr;
    if (ldr)
        flags |= XESS_INIT_FLAG_LDR_INPUT_COLOR;
    else if (LV.autoexp >= 0 ? LV.autoexp : env_on("XESSB_AUTOEXP", 1))
        flags |= XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE;
    int inv = b->c.ok && b->c.d2v[1] > 0.0f; // FSR 4 has no depth constants: not inverted unless forced
    {
        const char *e = getenv("XESSB_INVERTED_DEPTH");
        if (e)
            inv = atoi(e);
    }
    if (LV.inv >= 0)
        inv = LV.inv;
    if (inv)
        flags |= XESS_INIT_FLAG_INVERTED_DEPTH;
    if (inv && f4)
        b->c.d2v[1] = 0.1f; // forced inverted: a near plane for frame generation (infinite far), not 0
    if (env_on("XESSB_JITTERED_MV", 0))
        flags |= XESS_INIT_FLAG_JITTERED_MV;
    // FSR 2 says which in its accumulate pass; for the others the size of the image is the hint
    int v2 = b->pipe_mod->v2;
    if (v2 ? b->hires_mv : p.velocityTexture.width >= ow && p.velocityTexture.width > rw)
        flags |= XESS_INIT_FLAG_HIGH_RES_MV;
    if (!sr_context(D, ow, oh, rw, rh, flags))
        return 0;
    // FSR keeps its scale divided by the render size (it works in UV); XeSS takes it in pixels
    uint32_t mw = v2 && b->hires_mv ? ow : rw, mh = v2 && b->hires_mv ? oh : rh;
    float msx = b->c.ok && b->c.mv_scale[0] != 0 ? b->c.mv_scale[0] * mw : 1.0f,
          msy = b->c.ok && b->c.mv_scale[1] != 0 ? b->c.mv_scale[1] * mh : 1.0f;
    msx *= LV.mvs;
    msy *= LV.mvs;
    X.vel(D->xctx, msx, msy);
    X.jit(D->xctx, 1.0f, 1.0f);
    p.jitterOffsetX = b->c.jitter[0] * LV.jit;
    p.jitterOffsetY = b->c.jitter[1] * LV.jit;
    p.exposureScale = LV.expo;
    p.inputWidth = rw;
    p.inputHeight = rh;
    static float prev_fi = -1;
    static int prev_in;
    static int n; // logged frames
    p.resetHistory = f4 ? b->c.reset != 0 : b->c.frame_index == 0.0f || b->c.frame_index < prev_fi;
    prev_fi = b->c.frame_index;
    if (prev_in && g_up_in != prev_in) { // the game switched upscalers: what XeSS kept is from the other one
        p.resetHistory = 1;
        n = 0;
    }
    prev_in = g_up_in;
    if (LV.reset_n != LV.seen_reset) {
        LV.seen_reset = LV.reset_n;
        p.resetHistory = 1;
    }
    const VkImageLayout R = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, G = VK_IMAGE_LAYOUT_GENERAL;
    VkImageLayout lc = b->snap[S_COLOR].layout, ld = b->snap[S_DEPTH].layout, lm = b->snap[S_MV].layout;
    const VkAccessFlags any = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    bar(D, c, &p.colorTexture, lc, R, any, VK_ACCESS_SHADER_READ_BIT);
    bar(D, c, &p.depthTexture, ld, R, any, VK_ACCESS_SHADER_READ_BIT);
    bar(D, c, &p.velocityTexture, lm, R, any, VK_ACCESS_SHADER_READ_BIT);
    bar(D, c, &p.outputTexture, G, G, any, any);
    xess_result_t r = xess_exec(D, c, &p, ow, oh, rw, rh, flags, msx, msy);
    bar(D, c, &p.colorTexture, R, lc, VK_ACCESS_SHADER_READ_BIT, any);
    bar(D, c, &p.depthTexture, R, ld, VK_ACCESS_SHADER_READ_BIT, any);
    bar(D, c, &p.velocityTexture, R, lm, VK_ACCESS_SHADER_READ_BIT, any);
    bar(D, c, &p.outputTexture, G, G, any, any);
    if (r == 0)
        fg_capture(D, c, &p, rw, rh, ow, oh, df, mf, vf_of(&p), ld, lm, inv, msx, msy, &b->c);
    if (!r)
        g_exec++;
    {
        static uint32_t lw, lh;
        if (rw != lw || rh != lh) {
            LOG("render size now %ux%u (XeSS %ux%u, quality %d)", rw, rh, ow, oh, D->quality);
            lw = rw;
            lh = rh;
        }
    }
    if (r || n++ < 3)
        LOG("xessVKExecute %s: render %ux%u -> %ux%u jitter %+.3f %+.3f mvscale %g,%g inverted %d ldr %d reset %u "
            "input FSR%d",
            rname(r), rw, rh, ow, oh, p.jitterOffsetX, p.jitterOffsetY, msx, msy, inv, ldr, p.resetHistory, g_up_in);
    return r == 0;
}
// the images of one pass that XeSS takes, by their names in that FSR version
static void take_inputs(CB *b, const Mod *m, const char *const nm[S_N]) {
    for (int i = 0; i < S_N; i++) {
        const RB *r = mod_rb(m, nm[i]);
        const Bind *bd = r ? find_bind(b, r) : NULL;
        if (bd && bd->view)
            b->snap[i].view = bd->view, b->snap[i].layout = bd->layout ? bd->layout : VK_IMAGE_LAYOUT_GENERAL,
            b->snap[i].ok = 1;
    }
}
// XeSS into the image bound to `name`. FSR's own chain was dropped by now, so a failure leaves no output
static void final_pass(Dev *D, VkCommandBuffer c, CB *b, const Mod *m, const char *name) {
    const RB *r = mod_rb(m, name);
    const Bind *ob = r ? find_bind(b, r) : NULL;
    Snap out = {ob ? ob->view : VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL, ob != NULL};
    if (ob && b->snap[S_COLOR].ok && b->snap[S_DEPTH].ok && b->snap[S_MV].ok && run_xess(D, c, b, &out)) {
        b->ran++;
        return;
    }
    LOG("XeSS skipped for this frame: FSR's own chain was dropped; output not produced");
}
// FSR 4 (v07): auto exposure, pre-pass, 12 model passes, post-pass and, with sharpening, RCAS, all in one command
// buffer. The pre-pass decides: with its inputs known, the whole chain is dropped and XeSS runs at the pass that writes
// the game's output (RCAS when the constants say sharpening is on, the post-pass otherwise). Returns 1 if dropped.
static int fsr4_pass(Dev *D, VkCommandBuffer c, CB *b, const Mod *m) {
    static int ours; // the last pre-pass was dropped (the auto exposure pass comes before it)
    if (m->fsr4 == F4_SPD)
        return ours && LV.sr && D->sr_state > 0;
    if (m->fsr4 == F4_PRE) {
        g_up_in = 4;
        live_poll(); // only here: one decision for the whole chain
        ours = b->fsr4 = 0;
        if (!LV.sr || !sr_usable(D))
            return 0;
        static const char *const nm[S_N] = {"r_input_color", "r_depth", "r_velocity", "r_input_exposure"};
        memset(b->snap, 0, sizeof b->snap);
        memset(&b->c, 0, sizeof b->c);
        take_inputs(b, m, nm);
        if (!b->snap[S_COLOR].ok || !b->snap[S_DEPTH].ok || !b->snap[S_MV].ok) {
            static int w;
            if (!w++)
                LOG("FSR 4 inputs not found: its own passes run");
            return 0;
        }
        ours = b->fsr4 = 1;
    }
    if (!b->fsr4)
        return 0; // FSR 4 runs natively, or this is a game's own shader with a pass's names
    if (m->fsr4 == F4_PRE || m->fsr4 == F4_POST) {
        const RB *u = mod_rb(m, "MLSR_Optimized_Constants");
        const Bind *bd = u ? find_bind(b, u) : NULL;
        if (bd && bd->buf)
            read_consts(b, m, bd);
    }
    // without readable constants rcas is 0: XeSS runs at the post-pass and FSR's RCAS, if on, sharpens it
    if ((m->fsr4 == F4_POST && !b->c.rcas) || m->fsr4 == F4_RCAS) {
        b->fsr4 = 0;
        final_pass(D, c, b, m, m->fsr4 == F4_RCAS ? "rw_rcas_output" : "rw_mlsr_output_color");
    }
    return 1;
}
VKAPI_ATTR void VKAPI_CALL xb_CmdDispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z) {
    Dev *D = dev_of(c);
    if (D->on && c != g_xcmd) {
        CB *b = cb_of(c);
        Mod *m = b->pipe_mod;
        if (m && m->fsr4 && fsr4_pass(D, c, b, m))
            return;
        if (m && m->fsr) {
            if (m->v3)
                g_up_in = 3;
            else if (m->v2 || !g_up_in)
                g_up_in = 2;
            live_poll();
        }
        if (m && m->fsr && LV.sr && sr_usable(D)) {
            static const char *const nm[S_N] = {"r_input_color_jittered", "r_input_depth", "r_input_motion_vectors",
                                                "r_input_exposure"};
            take_inputs(b, m, nm);
            if (m->v2) {
                static const char *const old[S_N] = {"r_input_color_jittered", "r_depth", "r_motion_vectors",
                                                     "r_exposure"}; // 2.0 and 2.1
                take_inputs(b, m, old);
                // accumulate reads the dilated vectors only when the game's are at render size
                if (mod_rb(m, "rw_internal_upscaled_color"))
                    b->hires_mv = !mod_rb(m, "r_dilated_motion_vectors");
            }
            const RB *cb2 = mod_rb(m, "cbFSR2");
            for (int i = 0; i < m->nrb; i++)
                if (m->rb[i].ubo && (!cb2 || &m->rb[i] == cb2)) {
                    const Bind *u = find_bind(b, &m->rb[i]);
                    if (u && u->buf) {
                        read_consts(b, m, u);
                        break;
                    }
                }
            if (m->accum) {
                final_pass(D, c, b, m, "rw_upscaled_output");
                return;
            }
            b->skipped++;
            return;
        }
    }
    D->CmdDispatch(c, x, y, z);
}

#include "common.h"
#include "spirv.h"

static const char *const kFsrNames[] = {"r_input_color_jittered",
                                        "r_input_depth",
                                        "r_input_motion_vectors",
                                        "r_input_exposure",
                                        "r_dilated_motion_vectors",
                                        "r_dilated_reactive_masks",
                                        "rw_dilated_motion_vectors",
                                        "rw_dilated_depth",
                                        "rw_farthest_depth",
                                        "rw_current_luma",
                                        "rw_internal_upscaled_color",
                                        "r_internal_upscaled_color",
                                        "rw_upscaled_output",
                                        "rw_new_locks",
                                        "r_new_locks",
                                        "rw_reconstructed_previous_nearest_depth",
                                        "r_lanczos_lut",
                                        "rw_spd_global_atomic",
                                        "r_reactive_mask",
                                        "rw_shading_change",
                                        "r_transparency_and_composition_mask",
                                        "rw_dilated_reactive_masks",
                                        "rw_luma_history",
                                        "r_luma_history",
                                        "rw_luma_instability",
                                        "r_luma_instability",
                                        "rw_frame_info",
                                        "rw_accumulation",
                                        "r_accumulation",
                                        "r_prepared_input_color",
                                        "rw_prepared_input_color",
                                        "rw_lock_status",
                                        "r_lock_status",
                                        "r_reconstructed_previous_nearest_depth",
                                        "rw_spd_mip0",
                                        "r_spd_mips",
                                        "r_farthest_depth_mip1",
                                        "r_depth_clip",
                                        "rw_depth_clip",
                                        "r_input_opaque_only",
                                        "r_current_luma",
                                        "r_dilated_depth",
                                        NULL};

// FSR 4 (v07): r_depth and the like are common names, so every class asks for something only that provider has
static int fsr4_kind(const Mod *m, int model) {
    if (model)
        return F4_MODEL;
    if (mod_rb(m, "MLSR_Optimized_Constants")) {
        if (mod_rb(m, "rw_mlsr_output_color"))
            return F4_POST;
        if (mod_rb(m, "r_input_color") && mod_rb(m, "r_depth") && mod_rb(m, "r_velocity"))
            return F4_PRE;
    }
    if (mod_rb(m, "cbRCAS") && mod_rb(m, "r_rcas_input") && mod_rb(m, "rw_rcas_output"))
        return F4_RCAS;
    if (mod_rb(m, "AutoExposureSPDConstants") && mod_rb(m, "rw_auto_exposure_texture"))
        return F4_SPD;
    return F4_NONE;
}

Mod *parse_spv(const uint32_t *w, size_t n) {
    if (n < 5 || w[0] != 0x07230203)
        return NULL;
    uint32_t bound = w[3];
    if (bound > (1u << 22))
        return NULL;
    const char **names = calloc(bound, sizeof *names);
    uint32_t *bind = calloc(bound, 4), *set = calloc(bound, 4), *ptee = calloc(bound, 4);
    uint8_t *hasb = calloc(bound, 1);
    struct {
        uint32_t t, i;
        const char *s;
    } mn[256];
    int nmn = 0;
    struct {
        uint32_t t, i, off;
    } mo[256];
    int nmo = 0;
    struct {
        uint32_t id, pt, sc;
    } vars[256];
    int nv = 0, model = 0;
    for (size_t p = 5; p < n;) {
        uint32_t op = w[p] & 0xffff, len = w[p] >> 16;
        if (!len || p + len > n)
            break;
        const uint32_t *o = w + p + 1;
        if (op == 15 && len > 3 && !strncmp((const char *)(o + 2), "fsr4_model_", 11))
            model = 1; // the model passes have only buffers: the entry point's name is what tells them
        else if (op == 5 && o[0] < bound)
            names[o[0]] = (const char *)(o + 1);
        else if (op == 6 && nmn < 256)
            mn[nmn].t = o[0], mn[nmn].i = o[1], mn[nmn++].s = (const char *)(o + 2);
        else if (op == 71 && o[0] < bound) {
            if (o[1] == 33)
                bind[o[0]] = o[2], hasb[o[0]] = 1;
            else if (o[1] == 34)
                set[o[0]] = o[2];
        } else if (op == 72 && o[2] == 35 && nmo < 256)
            mo[nmo].t = o[0], mo[nmo].i = o[1], mo[nmo++].off = o[3];
        else if (op == 32 && o[0] < bound)
            ptee[o[0]] = o[2];
        else if (op == 59 && nv < 256)
            vars[nv].pt = o[0], vars[nv].id = o[1], vars[nv++].sc = o[2];
        p += len;
    }
    Mod *m = calloc(1, sizeof *m);
    for (int v = 0; v < nv; v++) {
        uint32_t id = vars[v].id;
        if (id >= bound || !hasb[id])
            continue;
        if (vars[v].sc == 0 || vars[v].sc == 12) { // UniformConstant: images; StorageBuffer
            if (!names[id] || m->nrb >= 40)
                continue;
            RB *r = &m->rb[m->nrb++];
            snprintf(r->name, sizeof r->name, "%s", names[id]);
            r->set = set[id];
            r->binding = bind[id];
        } else if (vars[v].sc == 2) { // Uniform: the constants block
            uint32_t st = vars[v].pt < bound ? ptee[vars[v].pt] : 0;
            if (m->nrb >= 40)
                continue;
            RB *r = &m->rb[m->nrb++];
            snprintf(r->name, sizeof r->name, "%s", names[id] ? names[id] : "ubo");
            r->set = set[id];
            r->binding = bind[id];
            r->ubo = 1;
            // some passes have a second block (FSR 4's weights, RCAS, SPD): the constants are these
            int main_cb = !strcmp(r->name, "MLSR_Optimized_Constants") || !strcmp(r->name, "cbFSR2");
            if (main_cb)
                m->nmem = 0;
            if (main_cb || !m->has_cb) {
                for (int i = 0; i < nmn; i++)
                    if (mn[i].t == st)
                        for (int k = 0; k < nmo; k++)
                            if (mo[k].t == st && mo[k].i == mn[i].i && m->nmem < 40) {
                                snprintf(m->mem[m->nmem].name, sizeof m->mem[0].name, "%s", mn[i].s);
                                m->mem[m->nmem++].off = mo[k].off;
                            }
                m->has_cb = m->nmem > 0;
            }
        }
    }
    int hits = 0, out = 0, col = 0;
    for (int i = 0; i < m->nrb; i++)
        for (int k = 0; kFsrNames[k]; k++)
            if (!strcmp(m->rb[i].name, kFsrNames[k])) {
                hits++;
                break;
            }
    for (int i = 0; i < m->nrb; i++) {
        if (!strcmp(m->rb[i].name, "rw_upscaled_output"))
            out = 1;
        if (!strcmp(m->rb[i].name, "r_input_color_jittered"))
            col = 1;
    }
    // FSR 2.0 and 2.1 name depth and motion vectors r_depth and r_motion_vectors, too common to count: their block tells
    m->v2 = mod_rb(m, "cbFSR2") != NULL;
    m->fsr = hits >= 2 || m->v2;
    m->accum = out;
    (void)col;
    for (int i = 0; i < m->nrb; i++)
        if (!strncmp(m->rb[i].name, "cbFSR3", 6))
            m->v3 = 1; /* (the constant buffer is named after the version) */
    m->fsr4 = fsr4_kind(m, model);
    free(names);
    free(bind);
    free(set);
    free(ptee);
    free(hasb);
    return m;
}
const RB *mod_rb(const Mod *m, const char *name) {
    for (int i = 0; i < m->nrb; i++)
        if (!strcmp(m->rb[i].name, name))
            return &m->rb[i];
    return NULL;
}
int mod_mem(const Mod *m, const char *name) {
    for (int i = 0; i < m->nmem; i++)
        if (!strcmp(m->mem[i].name, name))
            return (int)m->mem[i].off;
    return -1;
}

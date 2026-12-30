#include "common.h"
#include "spirv.h"
#include "track.h"
#include "device.h"

static Map g_pipes = MAP_INIT, g_sets = MAP_INIT, g_cbs = MAP_INIT, g_modsbyh = MAP_INIT;
Map g_imgs = MAP_INIT, g_views = MAP_INIT, g_bufs = MAP_INIT, g_mem = MAP_INIT;
VkCommandBuffer g_xcmd; // the command buffer XeSS is recording into now: its own calls are not tracked
// ---- creation tracking ----
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci,
                                                     const VkAllocationCallbacks *a, VkShaderModule *o) {
    Dev *D = dev_of(d);
    VkResult r = D->CreateShaderModule(d, ci, a, o);
    if (!r && D->on) {
        Mod *m = parse_spv(ci->pCode, ci->codeSize / 4);
        if (m)
            map_put(&g_modsbyh, (uint64_t)*o, m);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateComputePipelines(VkDevice d, VkPipelineCache c, uint32_t n,
                                                         const VkComputePipelineCreateInfo *ci,
                                                         const VkAllocationCallbacks *a, VkPipeline *o) {
    Dev *D = dev_of(d);
    VkResult r = D->CreateComputePipelines(d, c, n, ci, a, o);
    if (D->on)
        for (uint32_t i = 0; i < n; i++) {
            Mod *m = map_get(&g_modsbyh, (uint64_t)ci[i].stage.module);
            if (m && o[i])
                map_put(&g_pipes, (uint64_t)o[i], m);
        }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a,
                                              VkImage *o) {
    Dev *D = dev_of(d);
    VkResult r;
    uint32_t t;
    int src = (ci->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (D->fg && !src && ci->imageType == VK_IMAGE_TYPE_2D && ci->tiling == VK_IMAGE_TILING_OPTIMAL &&
        ci->samples == VK_SAMPLE_COUNT_1_BIT && fg_dxgi((uint32_t)ci->format, &t) &&
        (ci->usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))) {
        VkImageCreateInfo c2 = *ci;
        c2.usage |=
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT; // (frame generation reads depth, motion vectors and the XeSS output)
        r = D->CreateImage(d, &c2, a, o);
        src = !r;
        if (r)
            r = D->CreateImage(d, ci, a, o);
    } else
        r = D->CreateImage(d, ci, a, o);
    if (!r && D->on) {
        ImgI *i = calloc(1, sizeof *i);
        i->src = src;
        i->img = *o;
        i->fmt = ci->format;
        i->w = ci->extent.width;
        i->h = ci->extent.height;
        map_put(&g_imgs, (uint64_t)*o, i);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci,
                                                  const VkAllocationCallbacks *a, VkImageView *o) {
    Dev *D = dev_of(d);
    VkResult r = D->CreateImageView(d, ci, a, o);
    if (!r && D->on) {
        ViewI *v = map_get(&g_views, (uint64_t)*o);
        if (!v) { // else the handle of a destroyed view: its record is reused
            v = calloc(1, sizeof *v);
            map_put(&g_views, (uint64_t)*o, v);
        }
        v->img = ci->image;
        v->fmt = ci->format;
        v->r = ci->subresourceRange;
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a,
                                               VkBuffer *o) {
    Dev *D = dev_of(d);
    VkResult r = D->CreateBuffer(d, ci, a, o);
    if (!r && D->on) {
        BufI *b = calloc(1, sizeof *b);
        b->size = ci->size;
        map_put(&g_bufs, (uint64_t)*o, b);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL xb_BindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize off) {
    Dev *D = dev_of(d);
    BufI *i = map_get(&g_bufs, (uint64_t)b);
    if (i)
        i->mem = m, i->off = off;
    return D->BindBufferMemory(d, b, m, off);
}
VKAPI_ATTR VkResult VKAPI_CALL xb_BindBufferMemory2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo *in) {
    Dev *D = dev_of(d);
    for (uint32_t k = 0; k < n; k++) {
        BufI *i = map_get(&g_bufs, (uint64_t)in[k].buffer);
        if (i)
            i->mem = in[k].memory, i->off = in[k].memoryOffset;
    }
    return D->BindBufferMemory2(d, n, in);
}
VKAPI_ATTR VkResult VKAPI_CALL xb_MapMemory(VkDevice d, VkDeviceMemory m, VkDeviceSize off, VkDeviceSize size,
                                            VkMemoryMapFlags f, void **pp) {
    Dev *D = dev_of(d);
    VkResult r = D->MapMemory(d, m, off, size, f, pp);
    if (!r && D->on) {
        MemI *i = map_get(&g_mem, (uint64_t)m);
        if (!i) {
            i = calloc(1, sizeof *i);
            map_put(&g_mem, (uint64_t)m, i);
        }
        i->ptr = (uint8_t *)*pp - off;
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL xb_AllocateDescriptorSets(VkDevice d, const VkDescriptorSetAllocateInfo *ai,
                                                         VkDescriptorSet *o) {
    Dev *D = dev_of(d);
    VkResult r = D->AllocateDescriptorSets(d, ai, o);
    if (!r && D->on)
        for (uint32_t i = 0; i < ai->descriptorSetCount; i++) {
            // FSR 4 takes a set per pass per frame from a pool it resets: a handle seen before keeps its record
            DSet *s = map_get(&g_sets, (uint64_t)o[i]);
            if (s)
                memset(s, 0, sizeof *s);
            else
                map_put(&g_sets, (uint64_t)o[i], calloc(1, sizeof(DSet)));
        }
    return r;
}
static Bind *dset_slot(DSet *s, uint32_t binding) {
    for (int i = 0; i < s->n; i++)
        if (s->b[i].binding == binding)
            return &s->b[i];
    if (s->n >= 24)
        return NULL;
    Bind *b = &s->b[s->n++];
    memset(b, 0, sizeof *b);
    b->binding = binding;
    return b;
}
static void apply_write(DSet *s, const VkWriteDescriptorSet *w) {
    Bind *b = dset_slot(s, w->dstBinding);
    if (!b)
        return;
    b->type = w->descriptorType;
    switch (w->descriptorType) {
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
        if (w->pImageInfo)
            b->view = w->pImageInfo[0].imageView, b->layout = w->pImageInfo[0].imageLayout;
        break;
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        if (w->pBufferInfo)
            b->buf = w->pBufferInfo[0].buffer, b->off = w->pBufferInfo[0].offset, b->range = w->pBufferInfo[0].range;
        break;
    default:
        break;
    }
}
VKAPI_ATTR void VKAPI_CALL xb_UpdateDescriptorSets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc,
                                                   const VkCopyDescriptorSet *c) {
    Dev *D = dev_of(d);
    if (D->on)
        for (uint32_t i = 0; i < nw; i++) {
            DSet *s = map_get(&g_sets, (uint64_t)w[i].dstSet);
            if (s)
                apply_write(s, &w[i]);
        }
    D->UpdateDescriptorSets(d, nw, w, nc, c);
}

// ---- command buffer state ----
CB *cb_of(VkCommandBuffer c) {
    CB *b = map_get(&g_cbs, (uint64_t)c);
    if (!b) {
        b = calloc(1, sizeof *b);
        map_put(&g_cbs, (uint64_t)c, b);
    }
    return b;
}
// command buffers allocated by a call that skips the loader's trampoline (XeFG's vkd3d, this layer) keep the ICD's
// magic as dispatch key: give them the device's
void cb_key_fix(VkDevice d, uint32_t n, VkCommandBuffer *c) {
    for (uint32_t i = 0; i < n; i++)
        if (c[i] && *(uintptr_t *)c[i] == 0x01CDC0DEu)
            *(void **)c[i] = key(d);
}
VKAPI_ATTR VkResult VKAPI_CALL xb_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai,
                                                         VkCommandBuffer *c) {
    Dev *D = dev_of(d);
    VkResult r = D->AllocateCommandBuffers(d, ai, c);
    if (!r)
        cb_key_fix(d, ai->commandBufferCount, c);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL xb_BeginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo *bi) {
    Dev *D = dev_of(c);
    if (!D) {
        LOG("BeginCommandBuffer: unknown device for cb %p key %p (the device %p key %p)", (void *)c, key(c),
            g_the_dev ? (void *)g_the_dev->h : NULL, g_the_dev ? key(g_the_dev->h) : NULL);
        D = g_the_dev;
    }
    if (D->on)
        memset(cb_of(c), 0, sizeof(CB));
    return D->BeginCommandBuffer(c, bi);
}
VKAPI_ATTR void VKAPI_CALL xb_CmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p) {
    Dev *D = dev_of(c);
    if (D->on && bp == VK_PIPELINE_BIND_POINT_COMPUTE && c != g_xcmd) {
        CB *b = cb_of(c);
        b->pipe_mod = map_get(&g_pipes, (uint64_t)p);
    }
    D->CmdBindPipeline(c, bp, p);
}
VKAPI_ATTR void VKAPI_CALL xb_CmdBindDescriptorSets(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l,
                                                    uint32_t first, uint32_t n, const VkDescriptorSet *s, uint32_t nd,
                                                    const uint32_t *dyn) {
    Dev *D = dev_of(c);
    if (D->on && bp == VK_PIPELINE_BIND_POINT_COMPUTE && c != g_xcmd) {
        CB *b = cb_of(c);
        if (first == 0 && n)
            b->have_push = 0;
        for (uint32_t i = 0; i < n && first + i < 4; i++)
            b->sets[first + i] = s[i];
    }
    D->CmdBindDescriptorSets(c, bp, l, first, n, s, nd, dyn);
}
VKAPI_ATTR void VKAPI_CALL xb_CmdPushDescriptorSet(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l,
                                                   uint32_t set, uint32_t n, const VkWriteDescriptorSet *w) {
    Dev *D = dev_of(c);
    if (D->on && bp == VK_PIPELINE_BIND_POINT_COMPUTE && c != g_xcmd) {
        CB *b = cb_of(c);
        if (set == 0) {
            b->push.n = 0;
            b->have_push = 1;
            for (uint32_t i = 0; i < n; i++)
                apply_write(&b->push, &w[i]);
        }
    }
    D->CmdPushDescriptorSet(c, bp, l, set, n, w);
}

const Bind *find_bind(CB *b, const RB *r) {
    if (r->set == 0 && b->have_push)
        for (int i = 0; i < b->push.n; i++)
            if (b->push.b[i].binding == r->binding)
                return &b->push.b[i];
    if (r->set < 4 && b->sets[r->set]) {
        DSet *s = map_get(&g_sets, (uint64_t)b->sets[r->set]);
        if (s)
            for (int i = 0; i < s->n; i++)
                if (s->b[i].binding == r->binding)
                    return &s->b[i];
    }
    return NULL;
}
// descriptor update templates: Lantern pushes the FSR descriptors this way
typedef struct {
    uint32_t n;
    VkDescriptorUpdateTemplateEntry e[24]; // as many as a DSet holds; FSR 2.2's accumulate has 18
} Tpl;
static Map g_tpls;
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateDescriptorUpdateTemplate(VkDevice d,
                                                                 const VkDescriptorUpdateTemplateCreateInfo *ci,
                                                                 const VkAllocationCallbacks *a,
                                                                 VkDescriptorUpdateTemplate *o) {
    Dev *D = dev_of(d);
    VkResult r = D->CreateTpl(d, ci, a, o);
    if (!r && D->on) {
        Tpl *t = calloc(1, sizeof *t);
        t->n = ci->descriptorUpdateEntryCount > 24 ? 24 : ci->descriptorUpdateEntryCount;
        memcpy(t->e, ci->pDescriptorUpdateEntries, t->n * sizeof t->e[0]);
        map_put(&g_tpls, (uint64_t)*o, t);
    }
    return r;
}
static void tpl_apply(DSet *s, const Tpl *t, const void *data) {
    for (uint32_t i = 0; i < t->n; i++) {
        const VkDescriptorUpdateTemplateEntry *e = &t->e[i];
        VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstBinding = e->dstBinding;
        w.descriptorType = e->descriptorType;
        w.descriptorCount = 1;
        const char *p = (const char *)data + e->offset;
        if (e->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
            e->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
            e->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
            w.pBufferInfo = (const VkDescriptorBufferInfo *)p;
        else
            w.pImageInfo = (const VkDescriptorImageInfo *)p;
        apply_write(s, &w);
    }
}
VKAPI_ATTR void VKAPI_CALL xb_CmdPushDescriptorSetWithTemplate(VkCommandBuffer c, VkDescriptorUpdateTemplate t,
                                                               VkPipelineLayout l, uint32_t set, const void *data) {
    Dev *D = dev_of(c);
    Tpl *tp = D->on && c != g_xcmd && set == 0 ? map_get(&g_tpls, (uint64_t)t) : NULL;
    if (tp) {
        CB *b = cb_of(c);
        b->push.n = 0;
        b->have_push = 1;
        tpl_apply(&b->push, tp, data);
    }
    D->PushTpl(c, t, l, set, data);
}
VKAPI_ATTR void VKAPI_CALL xb_UpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet ds,
                                                              VkDescriptorUpdateTemplate t, const void *data) {
    Dev *D = dev_of(d);
    Tpl *tp = D->on ? map_get(&g_tpls, (uint64_t)t) : NULL;
    DSet *s = tp ? map_get(&g_sets, (uint64_t)ds) : NULL;
    if (s)
        tpl_apply(s, tp, data);
    D->UpdateTpl(d, ds, t, data);
}

#include "common.h"
#include "xess.h"
#include "frametime.h"
#include "fg.h"
#include "swapchain.h"
#include "config.h"
#include "input_sdl.h"
#include "hud.h"
#include "menu.h"
#include "overlay.h"
#include "device.h"
#include "ovl.inc"

// ---- in-game overlay (XeBridge): a panel drawn by the CPU and copied onto every image the presenter shows ----
// Input comes from the game's own SDL through an event filter: while the panel is open, keyboard and mouse events are
// dropped so the game does not see them.
struct OvState OV = {.key = 74, .padkey = PAD_DEFAULT, .hov = -1, .drag = -1, .el = 0x7f};
static void menu_pack(void);
// held by the presenter from ov_hud_copy to ov_copy_done: hob and mob are not replaced or freed under it
static pthread_mutex_t ov_mu = PTHREAD_MUTEX_INITIALIZER;
static double hud_next; // when the HUD is drawn again
// the HUD's picture is on screen: the performance HUD, or the notice in its place
static int hud_on(void) { return OV.perf || OV.note; }
// ---- drawing onto the real image: three rectangles (menu, cursor, monitor) alpha-blended by a small render pass;
// works with any swapchain format ----
int ov_inframe(void) {
    return (OV.open && !menucopy_on()) || (hud_on() && OV.hh && !hudcopy_on());
} /* is anything left for the blend into the game's frame */
int ov_active(void) { return OV.ok && OV.hudok && (OV.open || hud_on()); }
void ov_update(void) {
    double t = now_ms();
    if (OV.open && ((OV.dirty && t > OV.last + 16) || t > OV.next)) {
        OV.last = t;
        OV.dirty = 0;
        OV.next = t + 250;
        if (!g_refresh_max)
            ov_refresh();
        const char *q = g_q_force && g_q_bad == g_q_force ? "  (this preset does not fit the game's render size)" : "";
        {
            int n = snprintf(OV.status, sizeof OV.status, "game %.0f fps, shown %.0f fps", ov_rate(g_gts, &g_gn),
                             ov_rate(g_sts, &g_sn));
            if (LV.sr && g_ctx_ow && !g_sr_off)
                snprintf(OV.status + n, sizeof OV.status - n, ", XeSS %dx%d -> %dx%d%s", g_ctx_rw, g_ctx_rh, g_ctx_ow,
                         g_ctx_oh, q);
        }
        ov_draw();
        memcpy(OV.gpu, OV.pix, (size_t)OV_PW * (OV.ph > 0 ? OV.ph : OV_PHMAX) * 4);
        if (menucopy_on())
            menu_pack();
    }
    /* with frame generation a changed HUD makes XeFG drop it from the frame it generates between the two (it sees UI
     * that differs): fewer updates, fewer gaps */
    double per = (FG.state == 1 && !fg_bypass() && !hudcopy_on()) ? 250 : 100;
    if (hud_on() && t > hud_next) {
        hud_next = t + per;
        hud_draw();
        tr_ov = now_ms() - t;
    }
}
static void ov_layer(Dev *D, VkCommandBuffer c, uint64_t off, uint64_t bytes, int x, int y, int w, int h, int sc) {
    VkDescriptorBufferInfo bi = {OV.buf, off, bytes};
    VkWriteDescriptorSet wr = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                               NULL,
                               VK_NULL_HANDLE,
                               0,
                               0,
                               1,
                               VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                               NULL,
                               &bi,
                               NULL};
    D->CmdPushDescriptorSet(c, VK_PIPELINE_BIND_POINT_GRAPHICS, OV.pl, 0, 1, &wr);
    int pc[8] = {x, y, w, h, (int)SW.w, (int)SW.h, OV.srgb, sc};
    D->CmdPushConstants(c, OV.pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
    VkRect2D rc = {{x, y}, {(uint32_t)(w * sc), (uint32_t)(h * sc)}};
    D->CmdSetScissor(c, 0, 1, &rc);
    D->CmdDraw(c, 4, 1, 0, 0);
}
static int ov_gfx(Dev *D);
// the image arrives in `from` and leaves in `to`; everything the overlay shows is drawn here
void ov_blend(Dev *D, VkCommandBuffer c, VkImage img, uint32_t idx, VkImageLayout from, VkImageLayout to) {
    ov_update();
    if (OV.rebuild && !ov_gfx(D)) {
        ibar(D, c, img, VK_IMAGE_ASPECT_COLOR_BIT, from, to);
        return;
    } /* (failure paths: leave the image as the caller expects) */
    if (!OV.fbs[idx]) {
        VkImageViewCreateInfo vi = {
            VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img, VK_IMAGE_VIEW_TYPE_2D, SW.fmt, {0, 0, 0, 0},
            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkFramebufferCreateInfo fi = {
            VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, NULL, 0, OV.rp, 1, &OV.views[idx], SW.w, SW.h, 1};
        if (D->CreateImageView(D->h, &vi, NULL, &OV.views[idx]) ||
            D->CreateFramebuffer(D->h, &fi, NULL, &OV.fbs[idx])) {
            OV.fbs[idx] = VK_NULL_HANDLE;
            ibar(D, c, img, VK_IMAGE_ASPECT_COLOR_BIT, from, to);
            return;
        }
    }
    ibar(D, c, img, VK_IMAGE_ASPECT_COLOR_BIT, from, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderPassBeginInfo rb = {
        VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, NULL, OV.rp, OV.fbs[idx], {{0, 0}, {SW.w, SW.h}}, 0, NULL};
    D->CmdBeginRenderPass(c, &rb, VK_SUBPASS_CONTENTS_INLINE);
    D->CmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, OV.pipe);
    VkViewport vp = {0, 0, (float)SW.w, (float)SW.h, 0, 1};
    D->CmdSetViewport(c, 0, 1, &vp);
    const uint64_t mb = (uint64_t)OV_PW * OV_PHMAX * 4, cb = mb + 16 * 16 * 4;
    if (hud_on() && OV.hh && !hudcopy_on()) {
        int hx, hy, hw = OV.hw > 0 ? OV.hw : HUD_W;
        hud_origin(hw * ov_ps(), OV.hh * ov_ps(), &hx, &hy);
        ov_layer(D, c, cb + (uint64_t)OV.hslot * HUD_W * HUD_H * 4, (uint64_t)HUD_W * HUD_H * 4, hx, hy, hw, OV.hh,
                 ov_ps());
    }
    if (OV.open && !menucopy_on()) { /* (with the copy path the menu and cursor are pasted by the presenter instead) */
        int S = ov_us(), ph = OV.ph > 0 ? OV.ph : 100;
        if (ph * S > (int)SW.h - OV_Y)
            ph = ((int)SW.h - OV_Y) / S;
        ov_layer(D, c, 0, mb, OV_X, OV_Y, OV_PW, ph, S);
        if (OV.mouse) {
            int cx = OV.mx, cy = OV.my;
            if (cx < 0)
                cx = 0;
            if (cy < 0)
                cy = 0;
            if (cx > (int)SW.w - 16 * S)
                cx = (int)SW.w - 16 * S;
            if (cy > (int)SW.h - 16 * S)
                cy = (int)SW.h - 16 * S;
            ov_layer(D, c, mb, 16 * 16 * 4, cx, cy, 16, 16, S);
        }
    }
    D->CmdEndRenderPass(c);
    ibar(D, c, img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, to);
}
// no frame generation: the game's own present. Returns 0x7fffffff when nothing was drawn (the caller presents as usual)
VkResult hud_present(Dev *D, VkQueue q, const VkPresentInfoKHR *pi) {
    if (!ov_active() || pi->waitSemaphoreCount > 16)
        return (VkResult)0x7fffffff;
    static unsigned n;
    int k = n++ & 1;
    uint32_t idx = pi->pImageIndices[0];
    D->WaitForFences(D->h, 1, &OV.hf[k], VK_TRUE, 1000000000ull);
    D->ResetCommandBuffer(OV.hcb[k], 0);
    VkCommandBufferBeginInfo hb = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    D->BeginCommandBuffer(OV.hcb[k], &hb);
    ov_blend(D, OV.hcb[k], SW.imgs[idx], idx, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    D->EndCommandBuffer(OV.hcb[k]);
    VkPipelineStageFlags ws[16];
    for (uint32_t i = 0; i < pi->waitSemaphoreCount; i++)
        ws[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo hs = {VK_STRUCTURE_TYPE_SUBMIT_INFO,
                       NULL,
                       pi->waitSemaphoreCount,
                       pi->pWaitSemaphores,
                       ws,
                       1,
                       &OV.hcb[k],
                       1,
                       &OV.hs[k]};
    LOCK(g_qlock);
    D->ResetFences(D->h, 1, &OV.hf[k]);
    VkResult r = D->QueueSubmit(q, 1, &hs, OV.hf[k]);
    if (r) {
        D->QueueSubmit(q, 0, NULL, OV.hf[k]);
        lk_unlock(&g_qlock);
        return (VkResult)0x7fffffff;
    } /* (the fence is signalled again; present as the game asked) */
    VkPresentInfoKHR p2 = *pi;
    p2.waitSemaphoreCount = 1;
    p2.pWaitSemaphores = &OV.hs[k];
    LOCK(g_scpres);
    r = sw_present(D, SW_HUD_PRESENT, q, &p2);
    lk_unlock(&g_scpres);
    lk_unlock(&g_qlock);
    return r;
}
void ov_sc_changed(void) {
    if (!OV.ok)
        return;
    Dev *D = g_the_dev;
    D->WaitForFences(D->h, 2, OV.hf, VK_TRUE,
                     1000000000ull); /* (the old images' views and framebuffers may still be in use) */
    for (uint32_t i = 0; i < OV.nv; i++) {
        if (OV.fbs[i])
            D->DestroyFramebuffer(D->h, OV.fbs[i], NULL);
        if (OV.views[i])
            D->DestroyImageView(D->h, OV.views[i], NULL);
    }
    for (int i = 0; i < MN_SLOTS; i++)
        OV.mw[i] = 0;
    OV.dirty = 1; /* (the menu copy is made again for the new size) */
    OV.nv = SW.n;
    free(OV.views);
    free(OV.fbs);
    OV.views = calloc(SW.n, sizeof *OV.views);
    OV.fbs = calloc(SW.n, sizeof *OV.fbs);
    if (SW.fmt != OV.pfmt)
        OV.rebuild = 1;
}
// the render pass and pipeline for the swapchain's format (made again when it changes)
static int ov_gfx(Dev *D) {
    OV.rebuild = 0;
    OV.pfmt = SW.fmt;
    OV.srgb = SW.fmt == 43 || SW.fmt == 50 || SW.fmt == 15 || SW.fmt == 29;
    if (!OV.pl) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo di = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL,
                                              VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, 1, &b};
        VkDescriptorSetLayout dl;
        if (!D->CmdPushDescriptorSet || D->CreateDescriptorSetLayout(D->h, &di, NULL, &dl))
            return 0;
        VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dl, 1, &pr};
        if (D->CreatePipelineLayout(D->h, &li, NULL, &OV.pl))
            return 0;
        VkShaderModuleCreateInfo vm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof ovl_vert_spv,
                                       ovl_vert_spv},
                                 fm = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sizeof ovl_frag_spv,
                                       ovl_frag_spv};
        if (D->CreateShaderModule(D->h, &vm, NULL, &OV.vs) || D->CreateShaderModule(D->h, &fm, NULL, &OV.fs))
            return 0;
    }
    VkAttachmentDescription at = {0,
                                  SW.fmt,
                                  VK_SAMPLE_COUNT_1_BIT,
                                  VK_ATTACHMENT_LOAD_OP_LOAD,
                                  VK_ATTACHMENT_STORE_OP_STORE,
                                  VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                  VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference ar = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp = {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, NULL, 1, &ar, NULL, NULL, 0, NULL};
    VkRenderPassCreateInfo ri = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, NULL, 0, 1, &at, 1, &sp, 0, NULL};
    if (D->CreateRenderPass(D->h, &ri, NULL, &OV.rp))
        return 0;
    VkPipelineShaderStageCreateInfo st[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, OV.vs, "main", NULL},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, OV.fs, "main",
         NULL}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0,
                                                 VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_FALSE};
    VkPipelineViewportStateCreateInfo vp = {
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 NULL,
                                                 0,
                                                 VK_FALSE,
                                                 VK_FALSE,
                                                 VK_POLYGON_MODE_FILL,
                                                 VK_CULL_MODE_NONE,
                                                 VK_FRONT_FACE_COUNTER_CLOCKWISE,
                                                 VK_FALSE,
                                                 0,
                                                 0,
                                                 0,
                                                 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0,
                                               VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState ba = {VK_TRUE,
                                              VK_BLEND_FACTOR_SRC_ALPHA,
                                              VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                                              VK_BLEND_OP_ADD,
                                              VK_BLEND_FACTOR_ONE,
                                              VK_BLEND_FACTOR_ZERO,
                                              VK_BLEND_OP_ADD,
                                              0xf};
    VkPipelineColorBlendStateCreateInfo cb = {
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_LOGIC_OP_COPY, 1, &ba};
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn};
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                       NULL,
                                       0,
                                       2,
                                       st,
                                       &vi,
                                       &ia,
                                       NULL,
                                       &vp,
                                       &rs,
                                       &ms,
                                       NULL,
                                       &cb,
                                       &ds,
                                       OV.pl,
                                       OV.rp,
                                       0,
                                       VK_NULL_HANDLE,
                                       0};
    return D->CreateGraphicsPipelines(D->h, VK_NULL_HANDLE, 1, &gi, NULL, &OV.pipe) == VK_SUCCESS;
}
// The config file, read once: before the first swapchain, and never again, so that it does not override what was
// changed since
void ov_config(void) {
    static int loaded;
    if (!loaded)
        loaded = 1, ov_load();
}
static void ov_fit(Dev *D);
void ov_init(Dev *D, uint32_t qfam) {
    if (OV.ok) {
        ov_fit(D); // (every present comes through here, also with the menu closed and the HUD off)
        return;
    }
    if (OV.pix)
        return;
    ov_config(); // (even in a window too narrow for the overlay)
    if (SW.w < OV_PW + 24)
        return;
    uint64_t size = (uint64_t)OV_PW * OV_PHMAX * 4 + 16 * 16 * 4 + (uint64_t)HUD_W * HUD_H * 4 * HUD_SLOTS;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                             NULL,
                             0,
                             size,
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             VK_SHARING_MODE_EXCLUSIVE};
    if (D->CreateBuffer(D->h, &bi, NULL, &OV.buf))
        return;
    VkMemoryRequirements rq;
    D->GetBufferMemoryRequirements(D->h, OV.buf, &rq);
    int t =
        dev_memtype(D, rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, rq.size, (uint32_t)t};
    VkDeviceMemory m;
    void *ptr = NULL;
    if (t < 0 || D->AllocateMemory(D->h, &ai, NULL, &m) || D->BindBufferMemory(D->h, OV.buf, m, 0) ||
        D->MapMemory(D->h, m, 0, VK_WHOLE_SIZE, 0, &ptr))
        return;
    OV.gpu = ptr;
    OV.pix = calloc(OV_PW * OV_PHMAX, 4);
    OV.cur = (uint32_t *)((char *)ptr + (uint64_t)OV_PW * OV_PHMAX * 4);
    for (int j = 0; j < 16; j++)
        for (int i = 0; i < 16; i++) {
            int w = j / 2 + 2;
            OV.cur[j * 16 + i] = i >= w ? 0u : (i == 0 || i == w - 1 || j == 15) ? 0xff000000u : 0xffffffffu;
        }
    OV.hud = (uint32_t *)((char *)ptr + (uint64_t)OV_PW * OV_PHMAX * 4 + 16 * 16 * 4);
    OV.views = calloc(SW.n, sizeof *OV.views);
    OV.fbs = calloc(SW.n, sizeof *OV.fbs);
    OV.nv = SW.n;
    OV.nv = SW.n;
    {
        VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                      VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
        VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, VK_FENCE_CREATE_SIGNALED_BIT};
        VkCommandBufferAllocateInfo ca = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, VK_NULL_HANDLE,
                                          VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        OV.hudok =
            !D->CreateSemaphore(D->h, &si, NULL, &OV.hs[0]) && !D->CreateSemaphore(D->h, &si, NULL, &OV.hs[1]) &&
            !D->CreateFence(D->h, &fi, NULL, &OV.hf[0]) && !D->CreateFence(D->h, &fi, NULL, &OV.hf[1]) &&
            !D->CreateCommandPool(D->h, &pi, NULL, &OV.hpool) &&
            (ca.commandBufferCount = 2, ca.commandPool = OV.hpool, !D->AllocateCommandBuffers(D->h, &ca, OV.hcb)) &&
            ov_gfx(D);
    }
    if (!OV.hudok)
        LOG("overlay unavailable (could not make its pipeline)");
    OV.ok = 1;
    LOG("overlay ready (%dx%d max, menu key %s)", OV_PW, OV_PHMAX, sc_name(OV.key));
}
// ---- the performance HUD after frame generation: opaque pixels, copied by the presenter into every shown image ----
// The HUD is drawn by the CPU (hud_draw also writes an opaque copy, scaled, in the swapchain's byte order), and the
// presenter, right after copying XeFG's output into the image, copies that rectangle on top on the same copy-engine
// queue: no blend, no other queue (a second queue costs the game 5 to 10% of its frame rate), and XeFG never sees the
// HUD.
static int hudfmt_ok(void) {
    return FG.sfmt == 37 || FG.sfmt == 43 || FG.sfmt == 44 || FG.sfmt == 50;
} /* R8G8B8A8 and B8G8R8A8, UNORM and SRGB */
static int copy_path(void) { return g_hudcopy && FG.state == 1 && FG.run && !fg_bypass() && OV.ok && hudfmt_ok(); }
int hudcopy_on(void) { return copy_path() && OV.hobp && hud_on() && OV.hh; }
static void hud_copy(Dev *D, VkCommandBuffer c, VkImage img) {
    unsigned sl = (unsigned)OV.hslot;
    int w = OV.hobw[sl], h = OV.hobh[sl];
    if (w <= 0 || h <= 0)
        return;
    int hx, hy;
    hud_origin(w, h, &hx, &hy);
    if (hx + w > (int)SW.w)
        w = (int)SW.w - hx;
    if (hy + h > (int)SW.h)
        h = (int)SW.h - hy;
    if (w <= 0 || h <= 0)
        return;
    VkBufferImageCopy rg = {sl * OV.hslotb, (uint32_t)OV.hobw[sl],        0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            {hx, hy, 0},    {(uint32_t)w, (uint32_t)h, 1}};
    VkMemoryBarrier mb = {
        VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT}; /* the frame's copy must land first: two writes to the same texels */
    D->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0,
                          NULL);
    D->CmdCopyBufferToImage(c, OV.hob, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
}
static int menu_geom(int *S, int *w,
                     int *h) { /* the menu's scale and its size in pixels on screen, as ov_blend would draw it */
    int s = ov_us(), ph = OV.ph > 0 ? OV.ph : 100;
    if (ph * s > (int)SW.h - OV_Y)
        ph = ((int)SW.h - OV_Y) / s;
    if (ph <= 0)
        return 0;
    *S = s;
    *w = OV_PW * s;
    *h = ph * s;
    return (uint64_t)*w * *h * 4 <= OV.mslotb;
}
int menucopy_on(void) {
    int S, w, h;
    return copy_path() && OV.mobp && OV.open && menu_geom(&S, &w, &h);
}
// the menu panel over a dark backdrop (so it is opaque), scaled in whole steps, in the swapchain's byte order, into the
// next slot; the cursor shapes are made once per scale
static void menu_pack(void) {
    int S, w, h;
    if (!menu_geom(&S, &w, &h))
        return;
    int sw = FG.sfmt == 44 || FG.sfmt == 50;
    unsigned nx = ((unsigned)OV.mslot + 1) % MN_SLOTS;
    uint32_t *o = (uint32_t *)((char *)OV.mobp + (uint64_t)nx * OV.mslotb), row[OV_PW];
    for (int y = 0; y < h / S; y++) {
        const uint32_t *p = OV.pix + (size_t)y * OV_PW;
        for (int x = 0; x < OV_PW; x++) {
            uint32_t v = p[x], a = v >> 24, r = (v & 255) * a / 255, g = (v >> 8 & 255) * a / 255,
                     b = (v >> 16 & 255) * a / 255;
            row[x] = 0xff000000u | (sw ? r << 16 | g << 8 | b : b << 16 | g << 8 | r);
        }
        uint32_t *d = o + (size_t)y * S * w;
        for (int x = 0; x < OV_PW; x++)
            for (int k = 0; k < S; k++)
                d[x * S + k] = row[x];
        for (int k = 1; k < S; k++)
            memcpy(d + (size_t)k * w, d, (size_t)w * 4);
    }
    if (OV.curdone[S] != 1) {
        uint32_t *c = (uint32_t *)((char *)OV.mobp + OV.mslotb * MN_SLOTS) +
                      256 * (S == 1   ? 0
                             : S == 2 ? 1
                             : S == 3 ? 5
                                      : 14); /* (black and white: the same in both byte orders) */
        for (int y = 0; y < 16 * S; y++)
            for (int x = 0; x < 16 * S; x++)
                c[y * 16 * S + x] = OV.cur[(y / S) * 16 + x / S];
        OV.curdone[S] = 1;
    }
    OV.mw[nx] = w;
    OV.mh[nx] = h;
    OV.mpx[nx] = OV_X;
    OV.mpy[nx] = OV_Y;
    __sync_synchronize();
    OV.mslot = (int)nx;
}
static void menu_copy(Dev *D, VkCommandBuffer c, VkImage img) {
    unsigned sl = (unsigned)OV.mslot;
    int w = OV.mw[sl], h = OV.mh[sl], x = OV.mpx[sl], y = OV.mpy[sl];
    if (w <= 0 || h <= 0)
        return;
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_TRANSFER_WRITE_BIT};
    if (x + w > (int)SW.w)
        w = (int)SW.w - x;
    if (y + h > (int)SW.h)
        h = (int)SW.h - y;
    if (w > 0 && h > 0) {
        VkBufferImageCopy rg = {OV.mslotb * sl, (uint32_t)OV.mw[sl],          0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                {x, y, 0},      {(uint32_t)w, (uint32_t)h, 1}};
        D->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0,
                              NULL);
        D->CmdCopyBufferToImage(c, OV.mob, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    }
    int S = OV.mw[sl] / OV_PW;
    if (!OV.mouse || S < 1 || S > 4 || OV.curdone[S] != 1)
        return;
    int cx = OV.mx, cy = OV.my;
    if (cx < 0)
        cx = 0;
    if (cy < 0)
        cy = 0;
    if (cx > (int)SW.w - 16 * S)
        cx = (int)SW.w - 16 * S;
    if (cy > (int)SW.h - 16 * S)
        cy = (int)SW.h - 16 * S;
    if (cx < 0 || cy < 0)
        return;
    uint64_t co = OV.mslotb * MN_SLOTS + 1024ull * (S == 1 ? 0 : S == 2 ? 1 : S == 3 ? 5 : 14);
    VkBufferImageCopy
        rc[16]; /* the arrow is one run per row: copy only those, the rest of the 16x16 stays the frame's */
    for (int j = 0; j < 16; j++)
        rc[j] = (VkBufferImageCopy){
            co + (uint64_t)j * S * 16 * S * 4,    (uint32_t)(16 * S),  0,
            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {cx, cy + j * S, 0}, {(uint32_t)((j / 2 + 2) * S), (uint32_t)S, 1}};
    D->CmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0,
                          NULL);
    D->CmdCopyBufferToImage(c, OV.mob, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 16, rc);
}
void ov_hud_copy(Dev *D, VkCommandBuffer c, VkImage img) {
    pthread_mutex_lock(&ov_mu);
    if (hudcopy_on())
        hud_copy(D, c, img);
    if (menucopy_on())
        menu_copy(D, c, img);
}
void ov_copy_done(void) { pthread_mutex_unlock(&ov_mu); }
// ---- the two opaque copies: only while the copy path is in use, at the size in use ----
// freeing mapped memory unmaps it
static void ov_free(Dev *D, VkBuffer *b, VkDeviceMemory *m) {
    if (*b)
        ((PFN_vkDestroyBuffer)D->gdpa(D->h, "vkDestroyBuffer"))(D->h, *b, NULL);
    if (*m)
        ((PFN_vkFreeMemory)D->gdpa(D->h, "vkFreeMemory"))(D->h, *m, NULL);
    *b = VK_NULL_HANDLE;
    *m = VK_NULL_HANDLE;
}
// a transfer source in host memory, mapped; NULL, with nothing left behind, when it cannot be made
static void *ov_host_buf(Dev *D, uint64_t size, VkBuffer *b, VkDeviceMemory *m) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                             NULL,
                             0,
                             size,
                             VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                             VK_SHARING_MODE_EXCLUSIVE};
    if (D->CreateBuffer(D->h, &bi, NULL, b)) {
        *b = VK_NULL_HANDLE;
        return NULL;
    }
    VkMemoryRequirements mr;
    D->GetBufferMemoryRequirements(D->h, *b, &mr);
    int t =
        dev_memtype(D, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo ma = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, (uint32_t)t};
    void *p = NULL;
    if (t < 0 || D->AllocateMemory(D->h, &ma, NULL, m) || D->BindBufferMemory(D->h, *b, *m, 0) ||
        D->MapMemory(D->h, *m, 0, VK_WHOLE_SIZE, 0, &p)) {
        LOG("overlay: no %lu KiB for an opaque copy, drawing into the game's frame", (unsigned long)(size >> 10));
        ov_free(D, b, m);
        return NULL;
    }
    return p;
}
// one of the menu's slots at the interface scale in use: its whole height, as far as the screen goes
static uint64_t menu_slot(void) {
    int S = ov_us();
    uint64_t h = (uint64_t)OV_PHMAX * S;
    if (h > SW.h - OV_Y)
        h = SW.h - OV_Y;
    return (uint64_t)OV_PW * S * h * 4;
}
// Makes, replaces or frees the copies to match the copy path and the scales. Until then the overlay is drawn into the
// game's frame. A size that could not be made is not asked for again until another one is wanted.
// The menu's does not depend on the menu being open: making or freeing it in the present that opens or closes the menu
// made the game stutter
static void ov_fit(Dev *D) {
    static VkDeviceMemory hm, mm;
    const char *note = hud_note();
    if (note != OV.note) {
        OV.note = note;
        hud_next = 0; // drawn again now
    }
    int copy = OV.hudok && copy_path(), ps = copy && hud_on() ? ov_ps() : 0;
    uint64_t ms = copy ? menu_slot() : 0;
    if (ps == OV.hps && ms == OV.mslotb)
        return;
    if (pthread_mutex_trylock(&ov_mu)) // the presenter is copying: at the next present
        return;
    if (ps != OV.hps) {
        OV.hobp = NULL;
        ov_free(D, &OV.hob, &hm);
        memset(OV.hobw, 0, sizeof OV.hobw);
        memset(OV.hobh, 0, sizeof OV.hobh);
        OV.hps = ps;
        OV.hslotb = (uint64_t)HUD_W * HUD_H * 4 * ps * ps; // (holds the top bar too)
        if (ps)
            OV.hobp = ov_host_buf(D, OV.hslotb * HUD_SLOTS, &OV.hob, &hm);
        hud_next = 0;
    }
    if (ms != OV.mslotb) {
        OV.mobp = NULL;
        ov_free(D, &OV.mob, &mm);
        memset(OV.mw, 0, sizeof OV.mw);
        memset(OV.curdone, 0, sizeof OV.curdone);
        OV.mslotb = ms;
        if (ms) // (the menu's slots, then the cursor at each scale)
            OV.mobp = ov_host_buf(D, ms * MN_SLOTS + 30 * 256 * 4, &OV.mob, &mm);
        OV.last = OV.next = 0;
        OV.dirty = 1;
    }
    ov_update(); // filled before the presenter can see them: no output goes out without the HUD or the menu
    pthread_mutex_unlock(&ov_mu);
}

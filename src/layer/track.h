#pragma once
#include "common.h"
#include "spirv.h"

typedef struct {
    VkImage img;
    VkFormat fmt;
    uint32_t w, h;
    int src;
} ImgI;
typedef struct {
    VkImage img;
    VkFormat fmt;
    VkImageSubresourceRange r;
} ViewI;
typedef struct {
    uint32_t binding;
    VkDescriptorType type;
    VkImageView view;
    VkImageLayout layout;
    VkBuffer buf;
    VkDeviceSize off, range;
} Bind;
typedef struct {
    Bind b[24];
    int n;
} DSet;
typedef struct {
    VkDeviceMemory mem;
    VkDeviceSize off;
    VkDeviceSize size;
} BufI;
typedef struct {
    uint8_t *ptr;
} MemI;
typedef struct {
    VkImageView view;
    VkImageLayout layout;
    int ok;
} Snap;
typedef struct {
    float jitter[2], mv_scale[2], dtime, frame_index, d2v[4], pre_exposure, tan_half_fov;
    int32_t render[2], upscale[2];
    float inv_size[2]; // FSR 4: 1 / output size
    int32_t reset, rcas; // FSR 4: history reset and sharpening on
    int ok;
} Consts;
enum { S_COLOR, S_DEPTH, S_MV, S_EXPO, S_N };
typedef struct {
    Mod *pipe_mod;
    DSet push;
    int have_push;
    VkDescriptorSet sets[4];
    Snap snap[S_N];
    Consts c;
    uint32_t skipped, ran;
    int fsr4; // FSR 4's pre-pass was dropped: the rest of its chain is ours
    int hires_mv; // FSR 2: its motion vectors are at output resolution
} CB;

extern Map g_imgs, g_views, g_bufs, g_mem;
extern VkCommandBuffer g_xcmd;
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo *ci,
                                                     const VkAllocationCallbacks *a, VkShaderModule *o);
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateComputePipelines(VkDevice d, VkPipelineCache c, uint32_t n,
                                                         const VkComputePipelineCreateInfo *ci,
                                                         const VkAllocationCallbacks *a, VkPipeline *o);
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a,
                                              VkImage *o);
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateImageView(VkDevice d, const VkImageViewCreateInfo *ci,
                                                  const VkAllocationCallbacks *a, VkImageView *o);
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateBuffer(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a,
                                               VkBuffer *o);
VKAPI_ATTR VkResult VKAPI_CALL xb_BindBufferMemory(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize off);
VKAPI_ATTR VkResult VKAPI_CALL xb_BindBufferMemory2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo *in);
VKAPI_ATTR VkResult VKAPI_CALL xb_MapMemory(VkDevice d, VkDeviceMemory m, VkDeviceSize off, VkDeviceSize size,
                                            VkMemoryMapFlags f, void **pp);
VKAPI_ATTR VkResult VKAPI_CALL xb_AllocateDescriptorSets(VkDevice d, const VkDescriptorSetAllocateInfo *ai,
                                                         VkDescriptorSet *o);
VKAPI_ATTR void VKAPI_CALL xb_UpdateDescriptorSets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc,
                                                   const VkCopyDescriptorSet *c);
CB *cb_of(VkCommandBuffer c);
void cb_key_fix(VkDevice d, uint32_t n, VkCommandBuffer *c);
VKAPI_ATTR VkResult VKAPI_CALL xb_AllocateCommandBuffers(VkDevice d, const VkCommandBufferAllocateInfo *ai,
                                                         VkCommandBuffer *c);
VKAPI_ATTR VkResult VKAPI_CALL xb_BeginCommandBuffer(VkCommandBuffer c, const VkCommandBufferBeginInfo *bi);
VKAPI_ATTR void VKAPI_CALL xb_CmdBindPipeline(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipeline p);
VKAPI_ATTR void VKAPI_CALL xb_CmdBindDescriptorSets(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l,
                                                    uint32_t first, uint32_t n, const VkDescriptorSet *s, uint32_t nd,
                                                    const uint32_t *dyn);
VKAPI_ATTR void VKAPI_CALL xb_CmdPushDescriptorSet(VkCommandBuffer c, VkPipelineBindPoint bp, VkPipelineLayout l,
                                                   uint32_t set, uint32_t n, const VkWriteDescriptorSet *w);
const Bind *find_bind(CB *b, const RB *r);
VKAPI_ATTR VkResult VKAPI_CALL xb_CreateDescriptorUpdateTemplate(VkDevice d,
                                                                 const VkDescriptorUpdateTemplateCreateInfo *ci,
                                                                 const VkAllocationCallbacks *a,
                                                                 VkDescriptorUpdateTemplate *o);
VKAPI_ATTR void VKAPI_CALL xb_CmdPushDescriptorSetWithTemplate(VkCommandBuffer c, VkDescriptorUpdateTemplate t,
                                                               VkPipelineLayout l, uint32_t set, const void *data);
VKAPI_ATTR void VKAPI_CALL xb_UpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet ds,
                                                              VkDescriptorUpdateTemplate t, const void *data);

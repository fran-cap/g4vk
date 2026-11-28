/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 */

/* perfvfy: self-checking Vulkan tests for the g4vk performance milestone
 * (BO cache, program/draw-state/binding caches, NO_RELOC, tiled swapchain
 * images, pre-packed SURFACE_STATE of image views).  Every test computes
 * the expected image on the CPU and compares the read-back pixels, so no
 * reference driver is needed.  README.md describes the modes.
 *
 *   perfvfy ksweep <count> <seed> [maxN]
 *   perfvfy kone N K0 KD K1 M P pattern seed rebind vbsep barrier resubmit
 *   perfvfy threads <nthreads> <iters> <seed>
 *   perfvfy multidev <iters> <seed>
 *   perfvfy heapfull <iters> <seed>
 *   perfvfy pingpong <rounds> <frames>
 *   perfvfy wsi <frames-per-size> <rounds> [WxH ...]
 *   perfvfy views
 *   perfvfy depthfilter
 *   perfvfy samplers
 *
 * A draw fills one cell of a grid; its colour is (VS UBO of set 0 | texel
 * buffer of set 1, dynamic FS UBO, texture of set 1 read through one of two
 * samplers, vertex buffer 1), each chosen independently per draw.  Exit 0: all images as expected; 1: a
 * mismatch; 2: API error.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define VK_USE_PLATFORM_XCB_KHR
#include <xcb/xcb.h>
#include <vulkan/vulkan.h>

#include "v_spv.h"
#include "f0_spv.h"
#include "f1_spv.h"
#include "f2_spv.h"
#include "fsq_spv.h"
#include "via_spv.h"
#include "vcube_spv.h"
#include "vlayer_spv.h"
#include "vvol_spv.h"
#include "vdepth_spv.h"
#include "samp_spv.h"
#include "sampv_spv.h"
#include "sampc_spv.h"
#include "vbs_spv.h"
#include "vbsf_spv.h"

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "%s:%d: %s = %d\n", __FILE__, __LINE__, #x, r_); exit(2); } } while (0)

#define KMAX 20
#define TW 256
#define SLOT 256

static int VA(int i) { return 20 + 11 * i; }   /* VS UBO -> R (pipe 0) */
static int VB_(int i) { return 15 + 12 * i; }  /* FS dynamic UBO -> G */
static int VC(int i) { return 25 + 11 * i; }   /* texture -> B */
static int VT(int i) { return 30 + 11 * i; }   /* texel buffer -> R (pipe 1) */
static int VD(int i) { return 35 + 11 * i; }   /* vertex buffer 1 -> A */

struct pc { float cell[2]; float grid; float pad; float add[4]; };

struct ctx {
   bool wsi;
   VkInstance inst;
   VkPhysicalDevice pdev;
   VkDevice dev;
   VkQueue queue;
   pthread_mutex_t qlock;
   VkPhysicalDeviceMemoryProperties mp;
   VkDescriptorSetLayout dsl[2];
   VkPipelineLayout pl;
   VkDescriptorPool dpool;
   VkShaderModule vs, fs[3];
   VkRenderPass rp, rp_pp;
   VkPipeline pipe[3];
   VkBuffer vubo, fubo, tbuf, vb0, vb1, vb1s[KMAX];
   VkDeviceMemory mems[8 + 2 * KMAX];
   uint32_t nmems;
   VkBufferView tbv[KMAX];
   VkImage tex[KMAX];
   VkImageView texv[KMAX];
   VkSampler samp, samp_rep;
   VkDescriptorSet set0[KMAX], set1[KMAX][2];
   VkCommandPool pool;
};

struct target {
   struct ctx *c;
   uint32_t w, h;
   VkImage img;
   VkDeviceMemory mem, rbmem;
   VkImageView view;
   VkFramebuffer fb, fb_pp;
   VkBuffer rb;
   uint8_t *rbmap;
   VkCommandPool pool;
   VkDescriptorSet as_tex;
   VkCommandBuffer ring[3];
   uint32_t nring;
};

struct cfg {
   int N, grid, K0, KD, K1, M, P, pattern;
   uint32_t seed;
   int rebind, vbsep, barrier, resubmit;
};

struct gen {
   uint32_t s;
   int d, p, s0, q, s1, m, sm, run;
};

static uint32_t
lcg(uint32_t *s)
{
   *s = *s * 1664525u + 1013904223u;
   return *s >> 8;
}

static void
gen_init(const struct cfg *f, struct gen *g)
{
   memset(g, 0, sizeof(*g));
   g->s = f->seed * 2654435761u + 12345;
   g->d = -1;
}

static void
gen_next(const struct cfg *f, struct gen *g)
{
   g->d++;
   const int d = g->d;
   switch (f->pattern) {
   case 0:
      g->p = d % f->P; g->s0 = d % f->K0; g->q = d % f->KD;
      g->s1 = d % f->K1; g->m = d % f->M; g->sm = (d / 3) % 2;
      break;
   case 1:
      g->p = lcg(&g->s) % f->P; g->s0 = lcg(&g->s) % f->K0;
      g->q = lcg(&g->s) % f->KD; g->s1 = lcg(&g->s) % f->K1;
      g->m = lcg(&g->s) % f->M; g->sm = lcg(&g->s) % 2;
      break;
   case 2:
      if (d > 0) {
         switch (lcg(&g->s) % 6) {
         case 0: g->p = lcg(&g->s) % f->P; break;
         case 1: g->s0 = lcg(&g->s) % f->K0; break;
         case 2: g->q = lcg(&g->s) % f->KD; break;
         case 3: g->s1 = lcg(&g->s) % f->K1; break;
         case 4: g->sm = lcg(&g->s) % 2; break;
         default: g->m = lcg(&g->s) % f->M; break;
         }
      }
      break;
   default:
      if (g->run == 0) {
         g->p = lcg(&g->s) % f->P; g->s0 = lcg(&g->s) % f->K0;
         g->q = lcg(&g->s) % f->KD; g->s1 = lcg(&g->s) % f->K1;
         g->m = lcg(&g->s) % f->M; g->sm = lcg(&g->s) % 2;
         g->run = 1 + lcg(&g->s) % 700;
      }
      g->run--;
      break;
   }
}

static void
cfg_print(const struct cfg *f)
{
   printf("kone %d %d %d %d %d %d %d %u %d %d %d %d", f->N, f->K0, f->KD,
          f->K1, f->M, f->P, f->pattern, f->seed, f->rebind, f->vbsep,
          f->barrier, f->resubmit);
}

static int
grid_for(int n)
{
   return n <= 64 ? 8 : n <= 256 ? 16 : n <= 1024 ? 32 : n <= 4096 ? 64 : 128;
}

static void
cfg_random(struct cfg *f, uint32_t *s, int maxn)
{
   static const int ns[] = { 37, 300, 1000, 2500, 4096, 9000, 16384 };
   do {
      f->N = ns[lcg(s) % 7];
   } while (f->N > maxn);
   f->grid = grid_for(f->N);
   int *k[4] = { &f->K0, &f->KD, &f->K1, &f->M };
   for (int i = 0; i < 4; i++)
      *k[i] = (lcg(s) & 1) ? 1 + lcg(s) % 4 : 1 + lcg(s) % KMAX;
   f->P = 1 + lcg(s) % 2;
   f->pattern = lcg(s) % 4;
   f->seed = lcg(s);
   f->rebind = lcg(s) % 2;
   f->vbsep = lcg(s) % 2;
   f->barrier = (lcg(s) % 4 == 0) ? 1 + lcg(s) % 50 : 0;
   f->resubmit = lcg(s) % 3 == 0;
}

/* ---------------------------------------------------------------- helpers */

static uint32_t
mem_type(struct ctx *c, uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t i = 0; i < c->mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) &&
          (c->mp.memoryTypes[i].propertyFlags & want) == want)
         return i;
   fprintf(stderr, "no memory type\n");
   exit(2);
}

static VkBuffer
host_buffer(struct ctx *c, VkDeviceSize size, VkBufferUsageFlags usage,
            void **map, VkDeviceMemory *mem)
{
   VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
   bi.size = size;
   bi.usage = usage;
   VkBuffer b;
   CHECK(vkCreateBuffer(c->dev, &bi, NULL, &b));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(c->dev, b, &req);
   VkMemoryAllocateInfo ai = {
      VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size,
      mem_type(c, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
   CHECK(vkAllocateMemory(c->dev, &ai, NULL, mem));
   CHECK(vkBindBufferMemory(c->dev, b, *mem, 0));
   CHECK(vkMapMemory(c->dev, *mem, 0, VK_WHOLE_SIZE, 0, map));
   return b;
}

static VkBuffer
ctx_buffer(struct ctx *c, VkDeviceSize size, VkBufferUsageFlags usage,
           void **map)
{
   return host_buffer(c, size, usage, map, &c->mems[c->nmems++]);
}

static VkImage
make_image(struct ctx *c, VkFormat fmt, uint32_t w, uint32_t h,
           VkImageUsageFlags usage, VkDeviceMemory *mem)
{
   VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
   ii.imageType = VK_IMAGE_TYPE_2D;
   ii.format = fmt;
   ii.extent = (VkExtent3D) { w, h, 1 };
   ii.mipLevels = 1;
   ii.arrayLayers = 1;
   ii.samples = VK_SAMPLE_COUNT_1_BIT;
   ii.tiling = VK_IMAGE_TILING_OPTIMAL;
   ii.usage = usage;
   ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   VkImage img;
   CHECK(vkCreateImage(c->dev, &ii, NULL, &img));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(c->dev, img, &req);
   VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL,
                               req.size, mem_type(c, req.memoryTypeBits, 0) };
   CHECK(vkAllocateMemory(c->dev, &ai, NULL, mem));
   CHECK(vkBindImageMemory(c->dev, img, *mem, 0));
   return img;
}

static VkImageView
make_view(struct ctx *c, VkImage img, VkFormat fmt)
{
   VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
   vi.image = img;
   vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
   vi.format = fmt;
   vi.subresourceRange = (VkImageSubresourceRange) {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
   VkImageView v;
   CHECK(vkCreateImageView(c->dev, &vi, NULL, &v));
   return v;
}

static void
img_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from,
            VkImageLayout to)
{
   VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
   b.srcAccessMask = 0x1ffff;
   b.dstAccessMask = 0x1ffff;
   b.oldLayout = from;
   b.newLayout = to;
   b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
   b.image = img;
   b.subresourceRange = (VkImageSubresourceRange) {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                        NULL, 1, &b);
}

static VkCommandBuffer
cmd_begin(struct ctx *c, VkCommandPool pool, VkCommandBufferUsageFlags flags)
{
   VkCommandBufferAllocateInfo ai = {
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
      VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
   VkCommandBuffer cb;
   CHECK(vkAllocateCommandBuffers(c->dev, &ai, &cb));
   VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
   bi.flags = flags;
   CHECK(vkBeginCommandBuffer(cb, &bi));
   return cb;
}

static void
submit_wait(struct ctx *c, VkCommandBuffer cb, VkSemaphore wait)
{
   VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   VkFence fence;
   CHECK(vkCreateFence(c->dev, &fi, NULL, &fence));
   VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
   VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
   si.commandBufferCount = 1;
   si.pCommandBuffers = &cb;
   if (wait != VK_NULL_HANDLE) {
      si.waitSemaphoreCount = 1;
      si.pWaitSemaphores = &wait;
      si.pWaitDstStageMask = &stage;
   }
   pthread_mutex_lock(&c->qlock);
   VkResult r = vkQueueSubmit(c->queue, 1, &si, fence);
   pthread_mutex_unlock(&c->qlock);
   CHECK(r);
   CHECK(vkWaitForFences(c->dev, 1, &fence, VK_TRUE, 60ull * 1000000000ull));
   vkDestroyFence(c->dev, fence, NULL);
}

static VkRenderPass
make_rp(struct ctx *c, VkFormat fmt, bool pp)
{
   VkAttachmentDescription att = { 0 };
   att.format = fmt;
   att.samples = VK_SAMPLE_COUNT_1_BIT;
   att.loadOp = pp ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
   att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
   att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
   att.initialLayout = pp ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
   att.finalLayout = pp ? VK_IMAGE_LAYOUT_GENERAL :
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   VkAttachmentReference ref = {
      0, pp ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   VkSubpassDescription sub = { 0 };
   sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
   sub.colorAttachmentCount = 1;
   sub.pColorAttachments = &ref;
   const VkPipelineStageFlags st =
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
   const VkAccessFlags ac =
      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
      VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT |
      VK_ACCESS_TRANSFER_WRITE_BIT;
   VkSubpassDependency dep[3] = {
      { VK_SUBPASS_EXTERNAL, 0, st, st, ac, ac, 0 },
      { 0, VK_SUBPASS_EXTERNAL, st, st, ac, ac, 0 },
      { 0, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT },
   };
   VkRenderPassCreateInfo ri = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
   ri.attachmentCount = 1;
   ri.pAttachments = &att;
   ri.subpassCount = 1;
   ri.pSubpasses = &sub;
   ri.dependencyCount = pp ? 2 : 3;
   ri.pDependencies = dep;
   VkRenderPass rp;
   CHECK(vkCreateRenderPass(c->dev, &ri, NULL, &rp));
   return rp;
}

static VkPipeline
make_pipe(struct ctx *c, VkRenderPass rp, VkShaderModule fs)
{
   VkPipelineShaderStageCreateInfo st[2] = {
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
        VK_SHADER_STAGE_VERTEX_BIT, c->vs, "main", NULL },
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
        VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL },
   };
   VkVertexInputBindingDescription vb[2] = {
      { 0, 8, VK_VERTEX_INPUT_RATE_VERTEX },
      { 1, 16, VK_VERTEX_INPUT_RATE_VERTEX },
   };
   VkVertexInputAttributeDescription va[2] = {
      { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 },
      { 1, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 0 },
   };
   VkPipelineVertexInputStateCreateInfo vi = {
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
   vi.vertexBindingDescriptionCount = 2;
   vi.pVertexBindingDescriptions = vb;
   vi.vertexAttributeDescriptionCount = 2;
   vi.pVertexAttributeDescriptions = va;
   VkPipelineInputAssemblyStateCreateInfo ia = {
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
   ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
   VkPipelineViewportStateCreateInfo vp = {
      VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
   vp.viewportCount = 1;
   vp.scissorCount = 1;
   VkPipelineRasterizationStateCreateInfo rs = {
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
   rs.polygonMode = VK_POLYGON_MODE_FILL;
   rs.cullMode = VK_CULL_MODE_NONE;
   rs.lineWidth = 1.0f;
   VkPipelineMultisampleStateCreateInfo ms = {
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
   ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
   VkPipelineColorBlendAttachmentState ba = { 0 };
   ba.colorWriteMask = 0xf;
   VkPipelineColorBlendStateCreateInfo cbs = {
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
   cbs.attachmentCount = 1;
   cbs.pAttachments = &ba;
   VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
   VkPipelineDynamicStateCreateInfo ds = {
      VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
   ds.dynamicStateCount = 2;
   ds.pDynamicStates = dyn;
   VkGraphicsPipelineCreateInfo pi = {
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
   pi.stageCount = 2;
   pi.pStages = st;
   pi.pVertexInputState = &vi;
   pi.pInputAssemblyState = &ia;
   pi.pViewportState = &vp;
   pi.pRasterizationState = &rs;
   pi.pMultisampleState = &ms;
   pi.pColorBlendState = &cbs;
   pi.pDynamicState = &ds;
   pi.layout = c->pl;
   pi.renderPass = rp;
   VkPipeline p;
   CHECK(vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &pi, NULL, &p));
   return p;
}

static VkShaderModule
make_shader(struct ctx *c, const uint32_t *code, size_t size)
{
   VkShaderModuleCreateInfo si = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
   si.codeSize = size;
   si.pCode = code;
   VkShaderModule m;
   CHECK(vkCreateShaderModule(c->dev, &si, NULL, &m));
   return m;
}

static VkDescriptorSet
alloc_set(struct ctx *c, uint32_t which)
{
   VkDescriptorSetAllocateInfo ai = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, c->dpool, 1,
      &c->dsl[which] };
   VkDescriptorSet s;
   CHECK(vkAllocateDescriptorSets(c->dev, &ai, &s));
   return s;
}

static void
write_set1(struct ctx *c, VkDescriptorSet set, VkSampler samp,
           VkImageView view, VkImageLayout layout, VkBufferView tbv)
{
   VkDescriptorImageInfo ii = { samp, view, layout };
   VkWriteDescriptorSet w[2] = {
      { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 1,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii, NULL, NULL },
      { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1,
        VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, NULL, NULL, &tbv },
   };
   vkUpdateDescriptorSets(c->dev, 2, w, 0, NULL);
}

static struct ctx *
ctx_create(bool wsi)
{
   struct ctx *c = calloc(1, sizeof(*c));
   c->wsi = wsi;
   pthread_mutex_init(&c->qlock, NULL);
   VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
   app.apiVersion = VK_API_VERSION_1_1;
   const char *iext[] = { "VK_KHR_surface", "VK_KHR_xcb_surface" };
   VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
   ici.pApplicationInfo = &app;
   if (wsi) {
      ici.enabledExtensionCount = 2;
      ici.ppEnabledExtensionNames = iext;
   }
   CHECK(vkCreateInstance(&ici, NULL, &c->inst));
   uint32_t n = 1;
   VkResult r = vkEnumeratePhysicalDevices(c->inst, &n, &c->pdev);
   if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0) {
      fprintf(stderr, "no physical device\n");
      exit(2);
   }
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(c->pdev, &props);
   printf("device: %s\n", props.deviceName);
   vkGetPhysicalDeviceMemoryProperties(c->pdev, &c->mp);
   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
   qci.queueFamilyIndex = 0;
   qci.queueCount = 1;
   qci.pQueuePriorities = &prio;
   const char *dext[] = { "VK_KHR_swapchain" };
   VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
   dci.queueCreateInfoCount = 1;
   dci.pQueueCreateInfos = &qci;
   if (wsi) {
      dci.enabledExtensionCount = 1;
      dci.ppEnabledExtensionNames = dext;
   }
   CHECK(vkCreateDevice(c->pdev, &dci, NULL, &c->dev));
   vkGetDeviceQueue(c->dev, 0, 0, &c->queue);

   VkFormatProperties fp;
   vkGetPhysicalDeviceFormatProperties(c->pdev, VK_FORMAT_R8G8B8A8_UNORM, &fp);
   if (!(fp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT)) {
      fprintf(stderr, "RGBA8 uniform texel buffers not supported\n");
      exit(2);
   }

   VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
   cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
   CHECK(vkCreateCommandPool(c->dev, &cpi, NULL, &c->pool));

   VkDescriptorSetLayoutBinding b0[2] = {
      { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL },
      { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1,
        VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
   };
   VkDescriptorSetLayoutBinding b1[2] = {
      { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
        VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
      { 1, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1,
        VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
   };
   VkDescriptorSetLayoutCreateInfo li = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
   li.bindingCount = 2;
   li.pBindings = b0;
   CHECK(vkCreateDescriptorSetLayout(c->dev, &li, NULL, &c->dsl[0]));
   li.pBindings = b1;
   CHECK(vkCreateDescriptorSetLayout(c->dev, &li, NULL, &c->dsl[1]));
   VkPushConstantRange pcr = {
      VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
      sizeof(struct pc) };
   VkPipelineLayoutCreateInfo pli = {
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
   pli.setLayoutCount = 2;
   pli.pSetLayouts = c->dsl;
   pli.pushConstantRangeCount = 1;
   pli.pPushConstantRanges = &pcr;
   CHECK(vkCreatePipelineLayout(c->dev, &pli, NULL, &c->pl));

   VkDescriptorPoolSize ps[4] = {
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 64 },
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 64 },
      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 256 },
      { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 256 },
   };
   VkDescriptorPoolCreateInfo dpi = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
   dpi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
   dpi.maxSets = 320;
   dpi.poolSizeCount = 4;
   dpi.pPoolSizes = ps;
   CHECK(vkCreateDescriptorPool(c->dev, &dpi, NULL, &c->dpool));

   c->vs = make_shader(c, v_spv, sizeof(v_spv));
   c->fs[0] = make_shader(c, f0_spv, sizeof(f0_spv));
   c->fs[1] = make_shader(c, f1_spv, sizeof(f1_spv));
   c->fs[2] = make_shader(c, f2_spv, sizeof(f2_spv));
   c->rp = make_rp(c, VK_FORMAT_R8G8B8A8_UNORM, false);
   c->rp_pp = make_rp(c, VK_FORMAT_R8G8B8A8_UNORM, true);
   for (int i = 0; i < 3; i++)
      c->pipe[i] = make_pipe(c, c->rp, c->fs[i]);

   VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
   sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
   sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
   sci.addressModeU = sci.addressModeV = sci.addressModeW =
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   CHECK(vkCreateSampler(c->dev, &sci, NULL, &c->samp));
   sci.addressModeU = sci.addressModeV = sci.addressModeW =
      VK_SAMPLER_ADDRESS_MODE_REPEAT;
   CHECK(vkCreateSampler(c->dev, &sci, NULL, &c->samp_rep));

   void *map;
   float *fm;
   c->vubo = ctx_buffer(c, KMAX * SLOT, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &map);
   for (int i = 0; i < KMAX; i++) {
      fm = (float *)((char *)map + i * SLOT);
      fm[0] = VA(i) / 255.0f; fm[1] = fm[2] = fm[3] = 0.5f;
   }
   c->fubo = ctx_buffer(c, KMAX * SLOT, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &map);
   for (int i = 0; i < KMAX; i++) {
      fm = (float *)((char *)map + i * SLOT);
      fm[1] = VB_(i) / 255.0f; fm[0] = fm[2] = fm[3] = 0.25f;
   }
   c->tbuf = ctx_buffer(c, KMAX * SLOT,
                        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT, &map);
   for (int i = 0; i < KMAX; i++) {
      uint8_t *t = (uint8_t *)map + i * SLOT;
      for (int k = 0; k < 4; k++) {
         t[4 * k] = k == 1 ? VT(i) : 3;
         t[4 * k + 1] = 5; t[4 * k + 2] = 7; t[4 * k + 3] = 255;
      }
      VkBufferViewCreateInfo bvi = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO };
      bvi.buffer = c->tbuf;
      bvi.format = VK_FORMAT_R8G8B8A8_UNORM;
      bvi.offset = i * SLOT;
      bvi.range = 16;
      CHECK(vkCreateBufferView(c->dev, &bvi, NULL, &c->tbv[i]));
   }
   static const float quad[12] = { 0, 0, 1, 0, 0, 1, 0, 1, 1, 0, 1, 1 };
   c->vb0 = ctx_buffer(c, sizeof(quad), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &map);
   memcpy(map, quad, sizeof(quad));
   c->vb1 = ctx_buffer(c, KMAX * 96, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &map);
   for (int i = 0; i < KMAX; i++) {
      fm = (float *)((char *)map + i * 96);
      for (int k = 0; k < 6; k++) {
         fm[4 * k] = fm[4 * k + 1] = fm[4 * k + 2] = 0.75f;
         fm[4 * k + 3] = VD(i) / 255.0f;
      }
      void *m2;
      c->vb1s[i] = ctx_buffer(c, 96, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &m2);
      memcpy(m2, fm, 96);
   }

   /* Textures: 4x4, (9, 11, VC(i), 255) in the left two columns and
    * VC(i) + 3 in the right two: sampled at u = 1.25, REPEAT reads the
    * left half and CLAMP_TO_EDGE the right.
    */
   void *stage_map;
   VkBuffer stage = ctx_buffer(c, 64, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               &stage_map);
   for (int i = 0; i < KMAX; i++) {
      VkDeviceMemory m;
      c->tex[i] = make_image(c, VK_FORMAT_R8G8B8A8_UNORM, 4, 4,
                             VK_IMAGE_USAGE_SAMPLED_BIT |
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT, &m);
      c->texv[i] = make_view(c, c->tex[i], VK_FORMAT_R8G8B8A8_UNORM);
      uint8_t *t = stage_map;
      for (int k = 0; k < 16; k++) {
         t[4 * k] = 9; t[4 * k + 1] = 11; t[4 * k + 3] = 255;
         t[4 * k + 2] = VC(i) + (k % 4 >= 2 ? 3 : 0);
      }
      VkCommandBuffer cb = cmd_begin(c, c->pool, 0);
      img_barrier(cb, c->tex[i], VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      VkBufferImageCopy reg = { 0 };
      reg.imageSubresource = (VkImageSubresourceLayers) {
         VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
      reg.imageExtent = (VkExtent3D) { 4, 4, 1 };
      vkCmdCopyBufferToImage(cb, stage, c->tex[i],
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
      img_barrier(cb, c->tex[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      CHECK(vkEndCommandBuffer(cb));
      submit_wait(c, cb, VK_NULL_HANDLE);
      vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);
   }

   for (int i = 0; i < KMAX; i++) {
      c->set0[i] = alloc_set(c, 0);
      VkDescriptorBufferInfo bv = { c->vubo, i * SLOT, 16 };
      VkDescriptorBufferInfo bf = { c->fubo, 0, 16 };
      VkWriteDescriptorSet w[2] = {
         { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, c->set0[i], 0, 0, 1,
           VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &bv, NULL },
         { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, c->set0[i], 1, 0, 1,
           VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, NULL, &bf, NULL },
      };
      vkUpdateDescriptorSets(c->dev, 2, w, 0, NULL);
      for (int k = 0; k < 2; k++) {
         c->set1[i][k] = alloc_set(c, 1);
         write_set1(c, c->set1[i][k], k ? c->samp_rep : c->samp, c->texv[i],
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, c->tbv[i]);
      }
   }
   return c;
}

static struct target *
target_create(struct ctx *c, uint32_t w, uint32_t h)
{
   struct target *t = calloc(1, sizeof(*t));
   t->c = c;
   t->w = w;
   t->h = h;
   t->img = make_image(c, VK_FORMAT_R8G8B8A8_UNORM, w, h,
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                       VK_IMAGE_USAGE_SAMPLED_BIT, &t->mem);
   t->view = make_view(c, t->img, VK_FORMAT_R8G8B8A8_UNORM);
   VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
   fi.renderPass = c->rp;
   fi.attachmentCount = 1;
   fi.pAttachments = &t->view;
   fi.width = w;
   fi.height = h;
   fi.layers = 1;
   CHECK(vkCreateFramebuffer(c->dev, &fi, NULL, &t->fb));
   fi.renderPass = c->rp_pp;
   CHECK(vkCreateFramebuffer(c->dev, &fi, NULL, &t->fb_pp));
   void *map;
   t->rb = host_buffer(c, (VkDeviceSize)w * h * 4,
                       VK_BUFFER_USAGE_TRANSFER_DST_BIT, &map, &t->rbmem);
   t->rbmap = map;
   VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
   cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
   CHECK(vkCreateCommandPool(c->dev, &cpi, NULL, &t->pool));
   pthread_mutex_lock(&c->qlock);
   t->as_tex = alloc_set(c, 1);
   write_set1(c, t->as_tex, c->samp, t->view, VK_IMAGE_LAYOUT_GENERAL, c->tbv[0]);
   pthread_mutex_unlock(&c->qlock);
   return t;
}

static void
target_destroy(struct target *t)
{
   struct ctx *c = t->c;
   vkDestroyCommandPool(c->dev, t->pool, NULL);
   vkDestroyFramebuffer(c->dev, t->fb, NULL);
   vkDestroyFramebuffer(c->dev, t->fb_pp, NULL);
   vkDestroyImageView(c->dev, t->view, NULL);
   vkDestroyImage(c->dev, t->img, NULL);
   vkFreeMemory(c->dev, t->mem, NULL);
   vkDestroyBuffer(c->dev, t->rb, NULL);
   vkFreeMemory(c->dev, t->rbmem, NULL);
   free(t);
}

static void
ctx_destroy(struct ctx *c)
{
   vkDeviceWaitIdle(c->dev);
   for (int i = 0; i < 3; i++)
      vkDestroyPipeline(c->dev, c->pipe[i], NULL);
   vkDestroyRenderPass(c->dev, c->rp, NULL);
   vkDestroyRenderPass(c->dev, c->rp_pp, NULL);
   vkDestroyShaderModule(c->dev, c->vs, NULL);
   for (int i = 0; i < 3; i++)
      vkDestroyShaderModule(c->dev, c->fs[i], NULL);
   vkDestroyDescriptorPool(c->dev, c->dpool, NULL);
   vkDestroyPipelineLayout(c->dev, c->pl, NULL);
   vkDestroyDescriptorSetLayout(c->dev, c->dsl[0], NULL);
   vkDestroyDescriptorSetLayout(c->dev, c->dsl[1], NULL);
   vkDestroySampler(c->dev, c->samp, NULL);
   vkDestroySampler(c->dev, c->samp_rep, NULL);
   for (int i = 0; i < KMAX; i++) {
      vkDestroyBufferView(c->dev, c->tbv[i], NULL);
      vkDestroyImageView(c->dev, c->texv[i], NULL);
      vkDestroyImage(c->dev, c->tex[i], NULL);
      vkDestroyBuffer(c->dev, c->vb1s[i], NULL);
   }
   vkDestroyBuffer(c->dev, c->vubo, NULL);
   vkDestroyBuffer(c->dev, c->fubo, NULL);
   vkDestroyBuffer(c->dev, c->tbuf, NULL);
   vkDestroyBuffer(c->dev, c->vb0, NULL);
   vkDestroyBuffer(c->dev, c->vb1, NULL);
   for (uint32_t i = 0; i < c->nmems; i++)
      vkFreeMemory(c->dev, c->mems[i], NULL);
   vkDestroyCommandPool(c->dev, c->pool, NULL);
   /* (Texture memories are leaked to the device teardown on purpose: a
    * few objects alive at vkDestroyDevice.)
    */
   vkDestroyDevice(c->dev, NULL);
   vkDestroyInstance(c->inst, NULL);
   free(c);
}

/* ------------------------------------------------------- record and check */

static void
record_draws(struct ctx *c, VkCommandBuffer cb, const struct cfg *f,
             VkPipeline *pipes, uint32_t w, uint32_t h)
{
   VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 };
   VkRect2D sc = { { 0, 0 }, { w, h } };
   vkCmdSetViewport(cb, 0, 1, &vp);
   vkCmdSetScissor(cb, 0, 1, &sc);
   VkDeviceSize zero = 0;
   vkCmdBindVertexBuffers(cb, 0, 1, &c->vb0, &zero);

   struct gen g, last = { 0 };
   gen_init(f, &g);
   for (int d = 0; d < f->N; d++) {
      gen_next(f, &g);
      const bool first = d == 0, all = first || f->rebind;
      if (all || g.p != last.p)
         vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[g.p]);
      if (all || g.s0 != last.s0 || g.q != last.q) {
         uint32_t dyn = g.q * SLOT;
         vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->pl, 0,
                                 1, &c->set0[g.s0], 1, &dyn);
      }
      if (all || g.s1 != last.s1 || g.sm != last.sm)
         vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->pl, 1,
                                 1, &c->set1[g.s1][g.sm], 0, NULL);
      if (all || g.m != last.m) {
         VkDeviceSize off = f->vbsep ? 0 : g.m * 96;
         vkCmdBindVertexBuffers(cb, 1, 1, f->vbsep ? &c->vb1s[g.m] : &c->vb1,
                                &off);
      }
      struct pc pc = { { (float)(d % f->grid), (float)(d / f->grid) },
                       (float)f->grid, 0, { 0, 0, 0, 0 } };
      vkCmdPushConstants(cb, c->pl, VK_SHADER_STAGE_VERTEX_BIT |
                         VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
      vkCmdDraw(cb, 6, 1, 0, 0);
      if (f->barrier && d % f->barrier == f->barrier - 1) {
         VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                VK_ACCESS_INPUT_ATTACHMENT_READ_BIT };
         vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                              VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, NULL, 0,
                              NULL);
      }
      last = g;
   }
}

/* Expected RGBA per cell (grid * grid entries); cells not drawn are 0. */
static void
expect_cells(const struct cfg *f, uint8_t (*e)[4])
{
   memset(e, 0, (size_t)f->grid * f->grid * 4);
   struct gen g;
   gen_init(f, &g);
   for (int d = 0; d < f->N; d++) {
      gen_next(f, &g);
      e[d][0] = g.p == 0 ? VA(g.s0) : VT(g.s1);
      e[d][1] = VB_(g.q);
      e[d][2] = VC(g.s1) + (g.sm ? 0 : 3);
      e[d][3] = VD(g.m);
   }
}

/* Compares the w x h pattern of @f (as rendered to a w x h target) with
 * the top-left rw x rh pixels in @px (row pitch @pitch bytes).  @exact:
 * cell edges are on pixel boundaries; else pixels within a pixel of a cell
 * edge are skipped.  Returns the number of wrong pixels.
 */
static bool g_noalpha;

static int
verify(const struct cfg *f, const uint8_t *px, uint32_t pitch, uint32_t w,
       uint32_t h, uint32_t rw, uint32_t rh, bool bgra, bool exact,
       const char *what)
{
   uint8_t (*e)[4] = malloc((size_t)f->grid * f->grid * 4);
   expect_cells(f, e);
   int bad = 0;
   for (uint32_t y = 0; y < rh; y++) {
      const double fy = (y + 0.5) * f->grid / h;
      const int cy = (int)fy;
      if (!exact && ((fy - cy) * h / f->grid < 1.0 ||
                     (cy + 1 - fy) * h / f->grid < 1.0))
         continue;
      for (uint32_t x = 0; x < rw; x++) {
         const double fx = (x + 0.5) * f->grid / w;
         const int cx = (int)fx;
         if (!exact && ((fx - cx) * w / f->grid < 1.0 ||
                        (cx + 1 - fx) * w / f->grid < 1.0))
            continue;
         const uint8_t *p = px + (size_t)y * pitch + x * 4;
         const uint8_t *x4 = e[cy * f->grid + cx];
         const uint8_t got[4] = { bgra ? p[2] : p[0], p[1],
                                  bgra ? p[0] : p[2], p[3] };
         bool ok = true;
         for (int k = 0; k < (g_noalpha ? 3 : 4); k++)
            ok &= abs((int)got[k] - (int)x4[k]) <= 1;
         if (!ok && bad++ < 6) {
            printf("  %s: pixel (%u,%u) draw %d: expected %d %d %d %d, "
                   "got %d %d %d %d\n", what, x, y, cy * f->grid + cx, x4[0],
                   x4[1], x4[2], x4[3], got[0], got[1], got[2], got[3]);
         }
      }
   }
   free(e);
   return bad;
}

static VkCommandBuffer
record_frame(struct target *t, const struct cfg *f)
{
   struct ctx *c = t->c;
   VkCommandBuffer cb = cmd_begin(c, t->pool, 0);
   VkClearValue clear = { 0 };
   VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
   rb.renderPass = c->rp;
   rb.framebuffer = t->fb;
   rb.renderArea = (VkRect2D) { { 0, 0 }, { t->w, t->h } };
   rb.clearValueCount = 1;
   rb.pClearValues = &clear;
   vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
   record_draws(c, cb, f, c->pipe, t->w, t->h);
   vkCmdEndRenderPass(cb);
   VkBufferImageCopy reg = { 0 };
   reg.imageSubresource = (VkImageSubresourceLayers) {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
   reg.imageExtent = (VkExtent3D) { t->w, t->h, 1 };
   vkCmdCopyImageToBuffer(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          t->rb, 1, &reg);
   CHECK(vkEndCommandBuffer(cb));
   return cb;
}

/* Frees @cb later: up to three stay allocated, freed oldest first or all
 * at once through a pool reset.
 */
static void
retire(struct target *t, VkCommandBuffer cb, uint32_t r)
{
   struct ctx *c = t->c;
   t->ring[t->nring++] = cb;
   if (t->nring < 3)
      return;
   if (r % 5 == 0) {
      CHECK(vkResetCommandPool(c->dev, t->pool,
                               VK_COMMAND_POOL_RESET_RELEASE_RESOURCES_BIT));
      vkFreeCommandBuffers(c->dev, t->pool, t->nring, t->ring);
      t->nring = 0;
   } else {
      vkFreeCommandBuffers(c->dev, t->pool, 1, &t->ring[0]);
      t->ring[0] = t->ring[1];
      t->ring[1] = t->ring[2];
      t->nring = 2;
   }
}

static int
run_cfg(struct target *t, const struct cfg *f)
{
   struct ctx *c = t->c;
   VkCommandBuffer cb = record_frame(t, f);
   memset(t->rbmap, 0x5a, (size_t)t->w * t->h * 4);
   submit_wait(c, cb, VK_NULL_HANDLE);
   int bad = verify(f, t->rbmap, t->w * 4, t->w, t->h, t->w, t->h, false, true,
                    "first submit");
   if (f->resubmit) {
      /* Other work in between, then the same command buffer again. */
      struct cfg f2;
      uint32_t s = f->seed ^ 0x9e3779b9;
      cfg_random(&f2, &s, 4096);
      VkCommandBuffer cb2 = record_frame(t, &f2);
      submit_wait(c, cb2, VK_NULL_HANDLE);
      vkFreeCommandBuffers(c->dev, t->pool, 1, &cb2);
      memset(t->rbmap, 0x5a, (size_t)t->w * t->h * 4);
      submit_wait(c, cb, VK_NULL_HANDLE);
      bad += verify(f, t->rbmap, t->w * 4, t->w, t->h, t->w, t->h, false, true,
                    "resubmit");
   }
   retire(t, cb, f->seed);
   if (bad) {
      printf("FAIL (%d pixels): ", bad);
      cfg_print(f);
      printf("\n");
      fflush(stdout);
   }
   return bad != 0;
}

/* ------------------------------------------------------------------ tests */

static int
test_ksweep(int count, uint32_t seed, int maxn)
{
   struct ctx *c = ctx_create(false);
   struct target *t = target_create(c, TW, TW);
   int fails = 0;
   for (int i = 0; i < count; i++) {
      struct cfg f;
      cfg_random(&f, &seed, maxn);
      fails += run_cfg(t, &f);
   }
   printf("ksweep: %d configurations, %d failed\n", count, fails);
   target_destroy(t);
   ctx_destroy(c);
   return fails != 0;
}

struct thread_arg {
   struct ctx *c;
   int iters;
   uint32_t seed;
   int fails;
};

static void *
thread_main(void *p)
{
   struct thread_arg *a = p;
   struct target *t = target_create(a->c, TW, TW);
   for (int i = 0; i < a->iters; i++) {
      struct cfg f;
      cfg_random(&f, &a->seed, 2500);
      a->fails += run_cfg(t, &f);
   }
   target_destroy(t);
   return NULL;
}

static int
test_threads(int nthreads, int iters, uint32_t seed)
{
   struct ctx *c = ctx_create(false);
   pthread_t th[16];
   struct thread_arg arg[16];
   if (nthreads > 16)
      nthreads = 16;
   for (int i = 0; i < nthreads; i++) {
      arg[i] = (struct thread_arg) { c, iters, seed + 7919 * i, 0 };
      pthread_create(&th[i], NULL, thread_main, &arg[i]);
   }
   int fails = 0;
   for (int i = 0; i < nthreads; i++) {
      pthread_join(th[i], NULL);
      fails += arg[i].fails;
   }
   printf("threads: %d threads x %d iterations, %d failed\n", nthreads, iters,
          fails);
   ctx_destroy(c);
   return fails != 0;
}

static int
test_multidev(int iters, uint32_t seed)
{
   struct ctx *a = ctx_create(false), *b = ctx_create(false);
   struct target *ta = target_create(a, TW, TW), *tb = target_create(b, TW, TW);
   int fails = 0;
   for (int i = 0; i < iters; i++) {
      struct cfg f;
      cfg_random(&f, &seed, 2500);
      fails += run_cfg(ta, &f);
      cfg_random(&f, &seed, 2500);
      fails += run_cfg(tb, &f);
   }
   printf("multidev: alternating, %d failed\n", fails);
   pthread_t th[2];
   struct thread_arg arg[2] = { { a, iters, seed + 1, 0 }, { b, iters, seed + 2, 0 } };
   for (int i = 0; i < 2; i++)
      pthread_create(&th[i], NULL, thread_main, &arg[i]);
   for (int i = 0; i < 2; i++) {
      pthread_join(th[i], NULL);
      fails += arg[i].fails;
   }
   printf("multidev: concurrent, %d failed so far\n", fails);
   target_destroy(ta);
   ctx_destroy(a);
   for (int i = 0; i < iters; i++) {
      struct cfg f;
      cfg_random(&f, &seed, 2500);
      fails += run_cfg(tb, &f);
   }
   printf("multidev: after destroying one device, %d failed in total\n", fails);
   target_destroy(tb);
   ctx_destroy(b);
   return fails != 0;
}

/* Render to B sampling A, then to A sampling B, ... in one command buffer
 * with no explicit barrier (the render pass declares the dependencies):
 * each round adds 8/255 to every channel.
 */
static int
test_pingpong(int rounds, int frames)
{
   struct ctx *c = ctx_create(false);
   struct target *t[2] = { target_create(c, TW, TW), target_create(c, TW, TW) };
   int fails = 0;
   if (rounds > 22)
      rounds = 22;
   for (int fr = 0; fr < frames; fr++) {
      VkCommandBuffer cb = cmd_begin(c, c->pool, 0);
      const int base[4] = { 16 + fr % 7, 32, 48, 64 };
      VkClearColorValue cc = { { base[0] / 255.0f, base[1] / 255.0f,
                                 base[2] / 255.0f, base[3] / 255.0f } };
      VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
      for (int i = 0; i < 2; i++)
         img_barrier(cb, t[i]->img, VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_GENERAL);
      vkCmdClearColorImage(cb, t[0]->img, VK_IMAGE_LAYOUT_GENERAL, &cc, 1,
                           &range);
      int src = 0;
      for (int r = 0; r < rounds; r++, src ^= 1) {
         struct target *dst = t[src ^ 1];
         VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
         rb.renderPass = c->rp_pp;
         rb.framebuffer = dst->fb_pp;
         rb.renderArea = (VkRect2D) { { 0, 0 }, { TW, TW } };
         vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
         VkViewport vp = { 0, 0, TW, TW, 0, 1 };
         VkRect2D sc = { { 0, 0 }, { TW, TW } };
         vkCmdSetViewport(cb, 0, 1, &vp);
         vkCmdSetScissor(cb, 0, 1, &sc);
         VkDeviceSize zero = 0;
         vkCmdBindVertexBuffers(cb, 0, 1, &c->vb0, &zero);
         vkCmdBindVertexBuffers(cb, 1, 1, &c->vb1, &zero);
         vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->pipe[2]);
         uint32_t dyn = 0;
         vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->pl, 0,
                                 1, &c->set0[0], 1, &dyn);
         vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->pl, 1,
                                 1, &t[src]->as_tex, 0, NULL);
         struct pc pc = { { 0, 0 }, 1, 0, { 8 / 255.0f, 8 / 255.0f, 8 / 255.0f,
                                           8 / 255.0f } };
         vkCmdPushConstants(cb, c->pl, VK_SHADER_STAGE_VERTEX_BIT |
                            VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
         vkCmdDraw(cb, 6, 1, 0, 0);
         vkCmdEndRenderPass(cb);
      }
      struct target *fin = t[src];
      img_barrier(cb, fin->img, VK_IMAGE_LAYOUT_GENERAL,
                  VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      VkBufferImageCopy reg = { 0 };
      reg.imageSubresource = (VkImageSubresourceLayers) {
         VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
      reg.imageExtent = (VkExtent3D) { TW, TW, 1 };
      vkCmdCopyImageToBuffer(cb, fin->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             fin->rb, 1, &reg);
      CHECK(vkEndCommandBuffer(cb));
      memset(fin->rbmap, 0x5a, TW * TW * 4);
      submit_wait(c, cb, VK_NULL_HANDLE);
      vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);
      int bad = 0;
      for (int i = 0; i < TW * TW; i++) {
         for (int k = 0; k < 4; k++) {
            const int want = base[k] + 8 * rounds;
            const int got = fin->rbmap[4 * i + k];
            if (abs(got - want) > 1 && bad++ < 6)
               printf("  pingpong frame %d pixel (%d,%d) ch %d: expected %d, "
                      "got %d\n", fr, i % TW, i / TW, k, want, got);
         }
      }
      if (bad) {
         printf("FAIL pingpong frame %d: %d channel values wrong\n", fr, bad);
         fails++;
      }
   }
   printf("pingpong: %d rounds x %d frames, %d frames failed\n", rounds, frames,
          fails);
   return fails != 0;
}

/* Device memory allocated up to the heap limit (never touched, so no pages
 * are behind it), then frames: batch, state and temporary BOs come from the
 * BO cache, outside the heap accounting.
 */
static int
test_heapfull(int iters, uint32_t seed)
{
   struct ctx *c = ctx_create(false);
   struct target *t = target_create(c, TW, TW);
   static VkDeviceMemory mems[4096];
   int n = 0, fails = 0;
   VkResult r = VK_SUCCESS;
   for (VkDeviceSize sz = 64ull << 20; sz >= 4096 && n < 4000; ) {
      VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL,
                                  sz, 0 };
      r = vkAllocateMemory(c->dev, &ai, NULL, &mems[n]);
      if (r == VK_SUCCESS)
         n++;
      else
         sz /= 4;
   }
   printf("heapfull: %d allocations until the heap was full (last result %d), "
          "heap size %llu MiB\n", n, r,
          (unsigned long long)(c->mp.memoryHeaps[0].size >> 20));
   for (int i = 0; i < iters; i++) {
      struct cfg f;
      cfg_random(&f, &seed, 4096);
      fails += run_cfg(t, &f);
   }
   printf("heapfull: %d failed with the heap full\n", fails);
   for (int i = 0; i < n; i++)
      vkFreeMemory(c->dev, mems[i], NULL);
   for (int i = 0; i < iters; i++) {
      struct cfg f;
      cfg_random(&f, &seed, 4096);
      fails += run_cfg(t, &f);
   }
   printf("heapfull: %d failed in total\n", fails);
   target_destroy(t);
   ctx_destroy(c);
   return fails != 0;
}

/* ------------------------------------------------------------------- WSI */

struct sc_image {
   VkImage img, alias;
   VkImageView view, alias_view;
   VkFramebuffer fb, alias_fb;
   VkDescriptorSet set;
};

static int
test_wsi(int frames, int rounds, int nsizes, const uint32_t (*sizes)[2])
{
   struct ctx *c = ctx_create(true);
   xcb_connection_t *conn = xcb_connect(NULL, NULL);
   if (xcb_connection_has_error(conn)) {
      fprintf(stderr, "no X connection\n");
      exit(2);
   }
   xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
   xcb_window_t win = xcb_generate_id(conn);
   xcb_create_window(conn, XCB_COPY_FROM_PARENT, win, screen->root, 10, 10, 300,
                     300, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
                     0, NULL);
   xcb_map_window(conn, win);
   xcb_flush(conn);

   VkXcbSurfaceCreateInfoKHR xi = {
      VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR, NULL, 0, conn, win };
   VkSurfaceKHR surf;
   CHECK(vkCreateXcbSurfaceKHR(c->inst, &xi, NULL, &surf));
   VkBool32 sup = VK_FALSE;
   CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(c->pdev, 0, surf, &sup));
   if (!sup) {
      fprintf(stderr, "surface not supported\n");
      exit(2);
   }
   VkSurfaceFormatKHR fmts[32];
   uint32_t nf = 32;
   VkResult r = vkGetPhysicalDeviceSurfaceFormatsKHR(c->pdev, surf, &nf, fmts);
   if (r != VK_SUCCESS && r != VK_INCOMPLETE)
      CHECK(r);
   VkSurfaceFormatKHR sf = fmts[0];
   for (uint32_t i = 0; i < nf; i++)
      if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM)
         sf = fmts[i];
   const bool bgra = sf.format == VK_FORMAT_B8G8R8A8_UNORM;
   if (!bgra && sf.format != VK_FORMAT_R8G8B8A8_UNORM) {
      fprintf(stderr, "surface format %d not handled\n", sf.format);
      exit(2);
   }
   VkPresentModeKHR modes[8];
   uint32_t nm = 8;
   vkGetPhysicalDeviceSurfacePresentModesKHR(c->pdev, surf, &nm, modes);
   VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
   for (uint32_t i = 0; i < nm; i++)
      if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR)
         mode = modes[i];

   VkRenderPass rp_sc = make_rp(c, sf.format, false);
   VkPipeline pipes_sc[2] = { make_pipe(c, rp_sc, c->fs[0]),
                              make_pipe(c, rp_sc, c->fs[1]) };
   struct target *off = target_create(c, TW, TW);
   VkSemaphoreCreateInfo semi = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
   VkSemaphore sem;
   CHECK(vkCreateSemaphore(c->dev, &semi, NULL, &sem));

   VkSwapchainKHR sc = VK_NULL_HANDLE;
   int fails = 0, total = 0;
   uint32_t seed = 4242;
   for (int round = 0; round < rounds; round++) {
      for (int si = 0; si < nsizes; si++) {
         uint32_t cfgv[2] = { sizes[si][0], sizes[si][1] };
         xcb_configure_window(conn, win, XCB_CONFIG_WINDOW_WIDTH |
                              XCB_CONFIG_WINDOW_HEIGHT, cfgv);
         xcb_flush(conn);
         VkSurfaceCapabilitiesKHR caps;
         for (int tries = 0; tries < 50; tries++) {
            CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c->pdev, surf, &caps));
            if (caps.currentExtent.width == cfgv[0] &&
                caps.currentExtent.height == cfgv[1])
               break;
            usleep(20000);
         }
         const uint32_t w = caps.currentExtent.width, h = caps.currentExtent.height;
         const bool sampled =
            caps.supportedUsageFlags & VK_IMAGE_USAGE_SAMPLED_BIT;
         VkSwapchainCreateInfoKHR sci = {
            VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
         sci.surface = surf;
         sci.minImageCount = caps.minImageCount;
         sci.imageFormat = sf.format;
         sci.imageColorSpace = sf.colorSpace;
         sci.imageExtent = caps.currentExtent;
         sci.imageArrayLayers = 1;
         sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                          (sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : 0);
         sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
         sci.preTransform = caps.currentTransform;
         sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
         sci.presentMode = mode;
         sci.clipped = VK_TRUE;
         sci.oldSwapchain = sc;
         VkSwapchainKHR nsc;
         CHECK(vkCreateSwapchainKHR(c->dev, &sci, NULL, &nsc));
         if (sc != VK_NULL_HANDLE)
            vkDestroySwapchainKHR(c->dev, sc, NULL);
         sc = nsc;

         VkImage imgs[16];
         uint32_t ni = 16;
         CHECK(vkGetSwapchainImagesKHR(c->dev, sc, &ni, imgs));
         struct sc_image si_[16];
         memset(si_, 0, sizeof(si_));
         int alias_ok = 0;
         for (uint32_t i = 0; i < ni; i++) {
            struct sc_image *s = &si_[i];
            s->img = imgs[i];
            s->view = make_view(c, s->img, sf.format);
            VkFramebufferCreateInfo fi = {
               VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
            fi.renderPass = rp_sc;
            fi.attachmentCount = 1;
            fi.pAttachments = &s->view;
            fi.width = w;
            fi.height = h;
            fi.layers = 1;
            CHECK(vkCreateFramebuffer(c->dev, &fi, NULL, &s->fb));
            if (sampled) {
               s->set = alloc_set(c, 1);
               write_set1(c, s->set, c->samp, s->view,
                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, c->tbv[0]);
            }
            /* An application image bound to the swapchain image's memory. */
            VkImageSwapchainCreateInfoKHR isc = {
               VK_STRUCTURE_TYPE_IMAGE_SWAPCHAIN_CREATE_INFO_KHR, NULL, sc };
            VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
            ii.pNext = &isc;
            ii.imageType = VK_IMAGE_TYPE_2D;
            ii.format = sf.format;
            ii.extent = (VkExtent3D) { w, h, 1 };
            ii.mipLevels = 1;
            ii.arrayLayers = 1;
            ii.samples = VK_SAMPLE_COUNT_1_BIT;
            ii.tiling = VK_IMAGE_TILING_OPTIMAL;
            ii.usage = sci.imageUsage;
            ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(c->dev, &ii, NULL, &s->alias) == VK_SUCCESS) {
               VkBindImageMemorySwapchainInfoKHR bsi = {
                  VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_SWAPCHAIN_INFO_KHR, NULL,
                  sc, i };
               VkBindImageMemoryInfo bi = {
                  VK_STRUCTURE_TYPE_BIND_IMAGE_MEMORY_INFO, &bsi, s->alias,
                  VK_NULL_HANDLE, 0 };
               VkResult br = vkBindImageMemory2(c->dev, 1, &bi);
               if (br == VK_SUCCESS) {
                  s->alias_view = make_view(c, s->alias, sf.format);
                  fi.pAttachments = &s->alias_view;
                  CHECK(vkCreateFramebuffer(c->dev, &fi, NULL, &s->alias_fb));
                  alias_ok++;
               } else {
                  printf("  alias bind failed: %d\n", br);
                  vkDestroyImage(c->dev, s->alias, NULL);
                  s->alias = VK_NULL_HANDLE;
               }
            } else {
               s->alias = VK_NULL_HANDLE;
            }
         }
         void *rbmap;
         VkDeviceMemory rbmem;
         VkBuffer rbuf = host_buffer(c, (VkDeviceSize)w * h * 4,
                                     VK_BUFFER_USAGE_TRANSFER_DST_BIT, &rbmap,
                                     &rbmem);
         int size_fails = 0, used_alias = 0;
         for (int fr = 0; fr < frames; fr++) {
            uint32_t idx;
            r = vkAcquireNextImageKHR(c->dev, sc, UINT64_MAX, sem,
                                      VK_NULL_HANDLE, &idx);
            if (r == VK_ERROR_OUT_OF_DATE_KHR) {
               printf("  %ux%u: out of date at acquire\n", w, h);
               break;
            }
            if (r != VK_SUBOPTIMAL_KHR)
               CHECK(r);
            struct sc_image *s = &si_[idx];
            struct cfg f;
            cfg_random(&f, &seed, 64);
            f.N = 64;
            f.grid = 8;
            f.resubmit = 0;
            const bool alias = (fr & 1) && s->alias != VK_NULL_HANDLE;
            used_alias += alias;
            VkCommandBuffer cb = cmd_begin(c, c->pool, 0);
            VkClearValue clear = { 0 };
            VkRenderPassBeginInfo rb = {
               VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
            rb.renderPass = rp_sc;
            rb.framebuffer = alias ? s->alias_fb : s->fb;
            rb.renderArea = (VkRect2D) { { 0, 0 }, { w, h } };
            rb.clearValueCount = 1;
            rb.pClearValues = &clear;
            vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
            record_draws(c, cb, &f, pipes_sc, w, h);
            vkCmdEndRenderPass(cb);
            VkBufferImageCopy reg = { 0 };
            reg.imageSubresource = (VkImageSubresourceLayers) {
               VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            reg.imageExtent = (VkExtent3D) { w, h, 1 };
            vkCmdCopyImageToBuffer(cb, s->img,
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf,
                                   1, &reg);
            const uint32_t vw = w < TW ? w : TW, vh = h < TW ? h : TW;
            if (sampled) {
               img_barrier(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
               rb.renderPass = c->rp;
               rb.framebuffer = off->fb;
               rb.renderArea = (VkRect2D) { { 0, 0 }, { TW, TW } };
               vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
               VkViewport vp = { 0, 0, (float)vw, (float)vh, 0, 1 };
               VkRect2D scr = { { 0, 0 }, { vw, vh } };
               vkCmdSetViewport(cb, 0, 1, &vp);
               vkCmdSetScissor(cb, 0, 1, &scr);
               VkDeviceSize zero = 0;
               vkCmdBindVertexBuffers(cb, 0, 1, &c->vb0, &zero);
               vkCmdBindVertexBuffers(cb, 1, 1, &c->vb1, &zero);
               vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 c->pipe[2]);
               uint32_t dyn = 0;
               vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                       c->pl, 0, 1, &c->set0[0], 1, &dyn);
               vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                       c->pl, 1, 1, &s->set, 0, NULL);
               struct pc pc = { { 0, 0 }, 1, 0, { 0, 0, 0, 0 } };
               vkCmdPushConstants(cb, c->pl, VK_SHADER_STAGE_VERTEX_BIT |
                                  VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc),
                                  &pc);
               vkCmdDraw(cb, 6, 1, 0, 0);
               vkCmdEndRenderPass(cb);
               reg.imageExtent = (VkExtent3D) { TW, TW, 1 };
               vkCmdCopyImageToBuffer(cb, off->img,
                                      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                      off->rb, 1, &reg);
               img_barrier(cb, s->img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            } else {
               img_barrier(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
            }
            CHECK(vkEndCommandBuffer(cb));
            memset(rbmap, 0x5a, (size_t)w * h * 4);
            memset(off->rbmap, 0x5a, TW * TW * 4);
            submit_wait(c, cb, sem);
            vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);
            int bad = verify(&f, rbmap, w * 4, w, h, w, h, bgra, false,
                             alias ? "copy (rendered through alias)" : "copy");
            if (sampled)
               bad += verify(&f, off->rbmap, TW * 4, w, h, vw, vh, false, false,
                             "sampled");
            total++;
            if (bad) {
               printf("FAIL wsi %ux%u frame %d image %u: %d pixels; ", w, h,
                      fr, idx, bad);
               cfg_print(&f);
               printf("\n");
               size_fails++;
            }
            VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
            pi.swapchainCount = 1;
            pi.pSwapchains = &sc;
            pi.pImageIndices = &idx;
            r = vkQueuePresentKHR(c->queue, &pi);
            if (r == VK_ERROR_OUT_OF_DATE_KHR) {
               printf("  %ux%u: out of date at present\n", w, h);
               break;
            }
            if (r != VK_SUBOPTIMAL_KHR)
               CHECK(r);
            /* What the X server shows for the window after the present. */
            if (fr == frames - 1 && getenv("VFY_XSHOT")) {
               usleep(250000);
               xcb_get_image_reply_t *img = xcb_get_image_reply(
                  conn, xcb_get_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, win, 0,
                                      0, w, h, ~0u), NULL);
               if (img == NULL || xcb_get_image_data_length(img) < (int)(w * h * 4)) {
                  printf("  %ux%u: no X image\n", w, h);
               } else {
                  g_noalpha = true;
                  int xbad = verify(&f, xcb_get_image_data(img), w * 4, w, h,
                                    w, h, true, false, "X GetImage");
                  g_noalpha = false;
                  printf("  %ux%u: X GetImage %s (%d pixels differ)\n", w, h,
                         xbad ? "DIFFERS" : "matches", xbad);
                  if (xbad)
                     size_fails++;
               }
               free(img);
            }
         }
         printf("wsi %ux%u (asked %ux%u): %u images, sampled %d, alias images "
                "%d (rendered through %d times), %d of %d frames failed\n", w,
                h, cfgv[0], cfgv[1], ni, sampled, alias_ok, used_alias,
                size_fails, frames);
         fflush(stdout);
         fails += size_fails;
         vkDeviceWaitIdle(c->dev);
         for (uint32_t i = 0; i < ni; i++) {
            struct sc_image *s = &si_[i];
            if (s->alias != VK_NULL_HANDLE) {
               vkDestroyFramebuffer(c->dev, s->alias_fb, NULL);
               vkDestroyImageView(c->dev, s->alias_view, NULL);
               vkDestroyImage(c->dev, s->alias, NULL);
            }
            if (sampled)
               vkFreeDescriptorSets(c->dev, c->dpool, 1, &s->set);
            vkDestroyFramebuffer(c->dev, s->fb, NULL);
            vkDestroyImageView(c->dev, s->view, NULL);
         }
         vkDestroyBuffer(c->dev, rbuf, NULL);
         vkFreeMemory(c->dev, rbmem, NULL);
      }
   }
   vkDestroySwapchainKHR(c->dev, sc, NULL);
   vkDestroySemaphore(c->dev, sem, NULL);
   vkDestroyPipeline(c->dev, pipes_sc[0], NULL);
   vkDestroyPipeline(c->dev, pipes_sc[1], NULL);
   vkDestroyRenderPass(c->dev, rp_sc, NULL);
   target_destroy(off);
   vkDestroySurfaceKHR(c->inst, surf, NULL);
   printf("wsi: %d frames, %d failed\n", total, fails);
   ctx_destroy(c);
   xcb_disconnect(conn);
   return fails != 0;
}

/* ----------------------------------------------------------------- views */

/* Image views of every type an application can create, including views
 * whose image usage allows a use the view type does not (a cube view of an
 * image with INPUT_ATTACHMENT usage: dEQP-VK.image.sample_cubemap.
 * write_face_0, which vkCreateImageView aborted on with package D's
 * pre-packed input-attachment SURFACE_STATE), then three checked draws:
 * face views of cube-compatible images read as input attachments, cube
 * views sampled per face, and 3D views 64, 1024 and 2048 deep sampled per
 * slice (Render Target View Extent of a SURFTYPE_3D holds 512 at most).
 */

#define VW 32

struct vimg {
   VkImage img;
   VkDeviceMemory mem;
   bool ok;
};

static void
vimg_create(struct ctx *c, VkImageType type, VkFormat fmt, uint32_t w,
            uint32_t h, uint32_t d, uint32_t layers, VkImageCreateFlags flags,
            VkImageUsageFlags usage, const char *what, struct vimg *o)
{
   memset(o, 0, sizeof(*o));
   VkImageFormatProperties ifp;
   if (vkGetPhysicalDeviceImageFormatProperties(c->pdev, fmt, type,
                                                VK_IMAGE_TILING_OPTIMAL, usage,
                                                flags, &ifp) != VK_SUCCESS ||
       ifp.maxArrayLayers < layers || ifp.maxExtent.width < w ||
       ifp.maxExtent.height < h || ifp.maxExtent.depth < d) {
      printf("  %s: not supported, skipped\n", what);
      return;
   }
   VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
   ii.flags = flags;
   ii.imageType = type;
   ii.format = fmt;
   ii.extent = (VkExtent3D) { w, h, d };
   ii.mipLevels = 1;
   ii.arrayLayers = layers;
   ii.samples = VK_SAMPLE_COUNT_1_BIT;
   ii.tiling = VK_IMAGE_TILING_OPTIMAL;
   ii.usage = usage;
   ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   CHECK(vkCreateImage(c->dev, &ii, NULL, &o->img));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(c->dev, o->img, &req);
   VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL,
                               req.size, mem_type(c, req.memoryTypeBits, 0) };
   CHECK(vkAllocateMemory(c->dev, &ai, NULL, &o->mem));
   CHECK(vkBindImageMemory(c->dev, o->img, o->mem, 0));
   o->ok = true;
}

static void
vimg_destroy(struct ctx *c, struct vimg *o)
{
   if (!o->ok)
      return;
   vkDestroyImage(c->dev, o->img, NULL);
   vkFreeMemory(c->dev, o->mem, NULL);
}

static VkImageView g_vviews[256];
static int g_nvviews;

static VkImageView
vview(struct ctx *c, const struct vimg *o, VkImageViewType type, VkFormat fmt,
      VkImageAspectFlags aspect, uint32_t base_layer, uint32_t layers)
{
   if (!o->ok)
      return VK_NULL_HANDLE;
   VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
   vi.image = o->img;
   vi.viewType = type;
   vi.format = fmt;
   vi.subresourceRange = (VkImageSubresourceRange) {
      aspect, 0, 1, base_layer, layers };
   VkImageView v;
   CHECK(vkCreateImageView(c->dev, &vi, NULL, &v));
   if (g_nvviews < 256)
      g_vviews[g_nvviews++] = v;
   return v;
}

static void
vcolor(uint32_t layer, uint8_t out[4])
{
   out[0] = 10 + 20 * layer;
   out[1] = 250 - 15 * layer;
   out[2] = 5 + 7 * layer;
   out[3] = 255;
}

/* Clears every layer of @o to vcolor(layer) and leaves it in
 * SHADER_READ_ONLY_OPTIMAL.
 */
static void
vclear_layers(struct ctx *c, const struct vimg *o, uint32_t layers)
{
   VkCommandBuffer cb = cmd_begin(c, c->pool, 0);
   VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
   b.srcAccessMask = 0;
   b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
   b.image = o->img;
   b.subresourceRange = (VkImageSubresourceRange) {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
                        &b);
   for (uint32_t l = 0; l < layers; l++) {
      uint8_t k[4];
      vcolor(l, k);
      VkClearColorValue cc = { { k[0] / 255.0f, k[1] / 255.0f, k[2] / 255.0f,
                                 k[3] / 255.0f } };
      VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, l, 1 };
      vkCmdClearColorImage(cb, o->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           &cc, 1, &r);
   }
   b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                     VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
   b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0,
                        NULL, 1, &b);
   CHECK(vkEndCommandBuffer(cb));
   submit_wait(c, cb, VK_NULL_HANDLE);
   vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);
}

static VkPipeline
vpipe_topo(struct ctx *c, VkRenderPass rp, VkPipelineLayout pl,
           VkShaderModule vs, VkShaderModule fs, uint32_t w, uint32_t h,
           VkPrimitiveTopology topology)
{
   VkPipelineShaderStageCreateInfo st[2] = {
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
        VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL },
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
        VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL },
   };
   VkPipelineVertexInputStateCreateInfo vi = {
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
   VkPipelineInputAssemblyStateCreateInfo ia = {
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
   ia.topology = topology;
   VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 };
   VkRect2D sc = { { 0, 0 }, { w, h } };
   VkPipelineViewportStateCreateInfo vps = {
      VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
   vps.viewportCount = 1;
   vps.pViewports = &vp;
   vps.scissorCount = 1;
   vps.pScissors = &sc;
   VkPipelineRasterizationStateCreateInfo rs = {
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
   rs.polygonMode = VK_POLYGON_MODE_FILL;
   rs.cullMode = VK_CULL_MODE_NONE;
   rs.lineWidth = 1.0f;
   VkPipelineMultisampleStateCreateInfo ms = {
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
   ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
   VkPipelineColorBlendAttachmentState ba = { 0 };
   ba.colorWriteMask = 0xf;
   VkPipelineColorBlendStateCreateInfo cbs = {
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
   cbs.attachmentCount = 1;
   cbs.pAttachments = &ba;
   VkGraphicsPipelineCreateInfo pi = {
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
   pi.stageCount = 2;
   pi.pStages = st;
   pi.pVertexInputState = &vi;
   pi.pInputAssemblyState = &ia;
   pi.pViewportState = &vps;
   pi.pRasterizationState = &rs;
   pi.pMultisampleState = &ms;
   pi.pColorBlendState = &cbs;
   pi.layout = pl;
   pi.renderPass = rp;
   VkPipeline p;
   CHECK(vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &pi, NULL, &p));
   return p;
}

static VkPipeline
vpipe(struct ctx *c, VkRenderPass rp, VkPipelineLayout pl, VkShaderModule vs,
      VkShaderModule fs, uint32_t w, uint32_t h)
{
   return vpipe_topo(c, rp, pl, vs, fs, w, h,
                     VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
}

/* Render pass: attachment 0 an input attachment (loaded, read only), 1 the
 * colour target, read back afterwards.
 */
static VkRenderPass
vrp_ia(struct ctx *c)
{
   VkAttachmentDescription att[2] = { { 0 }, { 0 } };
   for (int i = 0; i < 2; i++) {
      att[i].format = VK_FORMAT_R8G8B8A8_UNORM;
      att[i].samples = VK_SAMPLE_COUNT_1_BIT;
      att[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      att[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
   }
   att[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
   att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   att[0].initialLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   att[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   att[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
   att[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   att[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   att[1].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   VkAttachmentReference in = { 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
   VkAttachmentReference col = { 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   VkSubpassDescription sub = { 0 };
   sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
   sub.inputAttachmentCount = 1;
   sub.pInputAttachments = &in;
   sub.colorAttachmentCount = 1;
   sub.pColorAttachments = &col;
   const VkPipelineStageFlags st =
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
   const VkAccessFlags ac =
      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
      VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
   VkSubpassDependency dep[2] = {
      { VK_SUBPASS_EXTERNAL, 0, st, st, ac, ac, 0 },
      { 0, VK_SUBPASS_EXTERNAL, st, st, ac, ac, 0 },
   };
   VkRenderPassCreateInfo ri = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
   ri.attachmentCount = 2;
   ri.pAttachments = att;
   ri.subpassCount = 1;
   ri.pSubpasses = &sub;
   ri.dependencyCount = 2;
   ri.pDependencies = dep;
   VkRenderPass rp;
   CHECK(vkCreateRenderPass(c->dev, &ri, NULL, &rp));
   return rp;
}

struct vtarget {
   VkImage img;
   VkDeviceMemory mem, rbmem;
   VkImageView view;
   VkBuffer rb;
   uint8_t *map;
};

/* Records a draw of @pipe with @set into a render pass on @fb, copies the
 * target to the read-back buffer and waits.
 */
static void
vdraw(struct ctx *c, struct vtarget *t, VkRenderPass rp, VkFramebuffer fb,
      uint32_t nclear, VkPipeline pipe, VkPipelineLayout pl,
      VkDescriptorSet set, int32_t push)
{
   VkCommandBuffer cb = cmd_begin(c, c->pool, 0);
   VkClearValue clear[2];
   memset(clear, 0, sizeof(clear));
   VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
   rb.renderPass = rp;
   rb.framebuffer = fb;
   rb.renderArea = (VkRect2D) { { 0, 0 }, { VW, VW } };
   rb.clearValueCount = nclear;
   rb.pClearValues = clear;
   vkCmdBeginRenderPass(cb, &rb, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set,
                           0, NULL);
   if (push >= 0)
      vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &push);
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndRenderPass(cb);
   VkBufferImageCopy reg = { 0 };
   reg.imageSubresource = (VkImageSubresourceLayers) {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
   reg.imageExtent = (VkExtent3D) { VW, VW, 1 };
   vkCmdCopyImageToBuffer(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          t->rb, 1, &reg);
   CHECK(vkEndCommandBuffer(cb));
   memset(t->map, 0x5a, VW * VW * 4);
   submit_wait(c, cb, VK_NULL_HANDLE);
   vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);
}

typedef void (*vexpect_fn)(uint32_t x, uint32_t y, int arg, uint8_t out[4]);

static void
vexpect_layer(uint32_t x, uint32_t y, int layer, uint8_t out[4])
{
   vcolor(layer, out);
}

static void
vexpect_face(uint32_t x, uint32_t y, int base, uint8_t out[4])
{
   vcolor(base + x % 6, out);
}

static void
vexpect_layer3(uint32_t x, uint32_t y, int base, uint8_t out[4])
{
   vcolor(base + x % 3, out);
}

static void
vexpect_slice(uint32_t x, uint32_t y, int depth, uint8_t out[4])
{
   const uint32_t z = ((x + 32 * y) * 37) & (depth - 1);
   out[0] = z & 255;
   out[1] = 20 + 40 * (z >> 8);
   out[2] = 77;
   out[3] = 255;
}

static int
vcheck(const struct vtarget *t, vexpect_fn fn, int arg, const char *what)
{
   int bad = 0;
   for (uint32_t y = 0; y < VW; y++) {
      for (uint32_t x = 0; x < VW; x++) {
         uint8_t e[4];
         fn(x, y, arg, e);
         const uint8_t *p = t->map + 4 * (y * VW + x);
         bool ok = true;
         for (int k = 0; k < 4; k++)
            ok &= abs((int)p[k] - (int)e[k]) <= 1;
         if (!ok && bad++ < 4)
            printf("  %s: pixel (%u,%u): expected %d %d %d %d, got %d %d %d "
                   "%d\n", what, x, y, e[0], e[1], e[2], e[3], p[0], p[1],
                   p[2], p[3]);
      }
   }
   printf("  %s: %s\n", what, bad ? "FAIL" : "ok");
   return bad != 0;
}

static int
test_views(void)
{
   struct ctx *c = ctx_create(false);
   VkPhysicalDeviceFeatures feat;
   vkGetPhysicalDeviceFeatures(c->pdev, &feat);
   const VkFormat rgba = VK_FORMAT_R8G8B8A8_UNORM;
   const VkImageUsageFlags color_ia =
      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   const VkImageAspectFlags col = VK_IMAGE_ASPECT_COLOR_BIT;
   const VkImageAspectFlags dep = VK_IMAGE_ASPECT_DEPTH_BIT;
   const VkImageAspectFlags stc = VK_IMAGE_ASPECT_STENCIL_BIT;

   /* 1. Creation of every view type. */
   printf("views: creation\n");
   struct vimg cube6, cube12, img1d, img3d, ds6, d32c, bc6, vol[3];
   vimg_create(c, VK_IMAGE_TYPE_2D, rgba, VW, VW, 1, 6,
               VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, color_ia,
               "RGBA8 cube-compatible, 6 layers", &cube6);
   vimg_create(c, VK_IMAGE_TYPE_2D, rgba, VW, VW, 1, 12,
               VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, color_ia,
               "RGBA8 cube-compatible, 12 layers", &cube12);
   vimg_create(c, VK_IMAGE_TYPE_1D, rgba, 64, 1, 1, 4, 0, color_ia,
               "RGBA8 1D, 4 layers", &img1d);
   vimg_create(c, VK_IMAGE_TYPE_3D, rgba, VW, VW, 8, 1,
               VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT, color_ia,
               "RGBA8 3D 32x32x8, 2D-array compatible", &img3d);
   vimg_create(c, VK_IMAGE_TYPE_2D, VK_FORMAT_D24_UNORM_S8_UINT, VW, VW, 1, 6,
               VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
               VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
               "D24S8 cube-compatible, 6 layers", &ds6);
   vimg_create(c, VK_IMAGE_TYPE_2D, VK_FORMAT_D32_SFLOAT, VW, VW, 1, 6,
               VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
               VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
               "D32 cube-compatible, 6 layers", &d32c);
   vimg_create(c, VK_IMAGE_TYPE_2D, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VW, VW, 1,
               6, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT,
               VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
               "BC1 cube-compatible, 6 layers", &bc6);
   static const uint32_t depths[3] = { 64, 1024, 2048 };
   for (int i = 0; i < 3; i++) {
      char what[64];
      snprintf(what, sizeof(what), "RGBA8 3D 4x4x%u", depths[i]);
      vimg_create(c, VK_IMAGE_TYPE_3D, rgba, 4, 4, depths[i], 1, 0,
                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                  what, &vol[i]);
   }

   VkImageView cube6_cube = vview(c, &cube6, VK_IMAGE_VIEW_TYPE_CUBE, rgba, col, 0, 6);
   VkImageView cube6_face[6], cube12_face[12];
   for (uint32_t l = 0; l < 6; l++)
      cube6_face[l] = vview(c, &cube6, VK_IMAGE_VIEW_TYPE_2D, rgba, col, l, 1);
   VkImageView cube6_arr[2] = {
      vview(c, &cube6, VK_IMAGE_VIEW_TYPE_2D_ARRAY, rgba, col, 0, 6),
      vview(c, &cube6, VK_IMAGE_VIEW_TYPE_2D_ARRAY, rgba, col, 2, 3),
   };
   if (feat.imageCubeArray)
      vview(c, &cube6, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, rgba, col, 0, 6);
   vview(c, &cube12, VK_IMAGE_VIEW_TYPE_CUBE, rgba, col, 0, 6);
   VkImageView cube12_cube = vview(c, &cube12, VK_IMAGE_VIEW_TYPE_CUBE, rgba, col, 6, 6);
   for (uint32_t l = 0; l < 12; l++)
      cube12_face[l] = vview(c, &cube12, VK_IMAGE_VIEW_TYPE_2D, rgba, col, l, 1);
   vview(c, &cube12, VK_IMAGE_VIEW_TYPE_2D_ARRAY, rgba, col, 0, 12);
   if (feat.imageCubeArray)
      vview(c, &cube12, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, rgba, col, 0, 12);
   vview(c, &img1d, VK_IMAGE_VIEW_TYPE_1D, rgba, col, 0, 1);
   vview(c, &img1d, VK_IMAGE_VIEW_TYPE_1D_ARRAY, rgba, col, 0, 4);
   vview(c, &img1d, VK_IMAGE_VIEW_TYPE_1D_ARRAY, rgba, col, 3, 1);
   vview(c, &img3d, VK_IMAGE_VIEW_TYPE_3D, rgba, col, 0, 1);
   vview(c, &img3d, VK_IMAGE_VIEW_TYPE_2D, rgba, col, 0, 1);
   vview(c, &img3d, VK_IMAGE_VIEW_TYPE_2D, rgba, col, 5, 1);
   vview(c, &img3d, VK_IMAGE_VIEW_TYPE_2D_ARRAY, rgba, col, 0, 8);
   const VkFormat d24 = VK_FORMAT_D24_UNORM_S8_UINT;
   vview(c, &ds6, VK_IMAGE_VIEW_TYPE_CUBE, d24, dep, 0, 6);
   vview(c, &ds6, VK_IMAGE_VIEW_TYPE_CUBE, d24, stc, 0, 6);
   vview(c, &ds6, VK_IMAGE_VIEW_TYPE_2D, d24, dep, 3, 1);
   vview(c, &ds6, VK_IMAGE_VIEW_TYPE_2D, d24, stc, 3, 1);
   vview(c, &ds6, VK_IMAGE_VIEW_TYPE_2D, d24, dep | stc, 3, 1);
   vview(c, &ds6, VK_IMAGE_VIEW_TYPE_2D_ARRAY, d24, dep | stc, 0, 6);
   vview(c, &d32c, VK_IMAGE_VIEW_TYPE_CUBE, VK_FORMAT_D32_SFLOAT, dep, 0, 6);
   vview(c, &d32c, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_D32_SFLOAT, dep, 5, 1);
   vview(c, &bc6, VK_IMAGE_VIEW_TYPE_CUBE, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, col, 0, 6);
   vview(c, &bc6, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, col, 4, 1);
   VkImageView vol_view[3];
   for (int i = 0; i < 3; i++)
      vol_view[i] = vview(c, &vol[i], VK_IMAGE_VIEW_TYPE_3D, rgba, col, 0, 1);
   printf("views: %d views created\n", g_nvviews);

   /* 2. Draws. */
   int fails = 0;
   struct vtarget t;
   memset(&t, 0, sizeof(t));
   t.img = make_image(c, rgba, VW, VW, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &t.mem);
   t.view = make_view(c, t.img, rgba);
   void *map;
   t.rb = host_buffer(c, VW * VW * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &map,
                      &t.rbmem);
   t.map = map;

   VkDescriptorSetLayoutBinding lb[3] = {
      { 0, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
      { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
      { 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
   };
   VkDescriptorSetLayout vdsl[3];
   VkPipelineLayout vpl[3];
   VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4 };
   for (int i = 0; i < 3; i++) {
      VkDescriptorSetLayoutCreateInfo li = {
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
      li.bindingCount = 1;
      li.pBindings = &lb[i];
      CHECK(vkCreateDescriptorSetLayout(c->dev, &li, NULL, &vdsl[i]));
      VkPipelineLayoutCreateInfo pli = {
         VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
      pli.setLayoutCount = 1;
      pli.pSetLayouts = &vdsl[i];
      pli.pushConstantRangeCount = i == 2;
      pli.pPushConstantRanges = &pcr;
      CHECK(vkCreatePipelineLayout(c->dev, &pli, NULL, &vpl[i]));
   }
   VkDescriptorPoolSize ps[2] = {
      { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 16 },
      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 16 },
   };
   VkDescriptorPoolCreateInfo dpi = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
   dpi.maxSets = 32;
   dpi.poolSizeCount = 2;
   dpi.pPoolSizes = ps;
   VkDescriptorPool vpool;
   CHECK(vkCreateDescriptorPool(c->dev, &dpi, NULL, &vpool));

   VkShaderModule vs = make_shader(c, fsq_spv, sizeof(fsq_spv));
   VkShaderModule fs_ia = make_shader(c, via_spv, sizeof(via_spv));
   VkShaderModule fs_cube = make_shader(c, vcube_spv, sizeof(vcube_spv));
   VkShaderModule fs_vol = make_shader(c, vvol_spv, sizeof(vvol_spv));
   VkShaderModule fs_layer = make_shader(c, vlayer_spv, sizeof(vlayer_spv));
   VkRenderPass rp_ia = vrp_ia(c);
   VkPipeline p_ia = vpipe(c, rp_ia, vpl[0], vs, fs_ia, VW, VW);
   VkPipeline p_cube = vpipe(c, c->rp, vpl[1], vs, fs_cube, VW, VW);
   VkPipeline p_vol = vpipe(c, c->rp, vpl[2], vs, fs_vol, VW, VW);
   VkPipeline p_layer = vpipe(c, c->rp, vpl[1], vs, fs_layer, VW, VW);
   VkFramebuffer fbs[16];
   int nfb = 0;
   VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
   fi.width = VW;
   fi.height = VW;
   fi.layers = 1;
   fi.renderPass = c->rp;
   fi.attachmentCount = 1;
   fi.pAttachments = &t.view;
   VkFramebuffer fb_t;
   CHECK(vkCreateFramebuffer(c->dev, &fi, NULL, &fb_t));
   fbs[nfb++] = fb_t;

   VkDescriptorSet set;

   /* 2a. Faces of cube-compatible images as input attachments (the 6-layer
    * one has the Gen4 cube layout, the 12-layer one the 2D-array layout).
    */
   printf("views: input attachments\n");
   if (cube6.ok)
      vclear_layers(c, &cube6, 6);
   if (cube12.ok)
      vclear_layers(c, &cube12, 12);
   struct { const struct vimg *img; VkImageView *faces; uint32_t layer; } ia[6] = {
      { &cube6, cube6_face, 0 }, { &cube6, cube6_face, 3 },
      { &cube6, cube6_face, 5 }, { &cube12, cube12_face, 0 },
      { &cube12, cube12_face, 7 }, { &cube12, cube12_face, 11 },
   };
   for (int i = 0; i < 6; i++) {
      if (!ia[i].img->ok)
         continue;
      VkImageView atts[2] = { ia[i].faces[ia[i].layer], t.view };
      fi.renderPass = rp_ia;
      fi.attachmentCount = 2;
      fi.pAttachments = atts;
      VkFramebuffer fb;
      CHECK(vkCreateFramebuffer(c->dev, &fi, NULL, &fb));
      fbs[nfb++] = fb;
      VkDescriptorSetAllocateInfo ai = {
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, vpool, 1,
         &vdsl[0] };
      CHECK(vkAllocateDescriptorSets(c->dev, &ai, &set));
      VkDescriptorImageInfo ii = { VK_NULL_HANDLE, atts[0],
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
      VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL,
                                 set, 0, 0, 1,
                                 VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, &ii, NULL,
                                 NULL };
      vkUpdateDescriptorSets(c->dev, 1, &w, 0, NULL);
      vdraw(c, &t, rp_ia, fb, 2, p_ia, vpl[0], set, -1);
      char what[96];
      snprintf(what, sizeof(what), "%u-layer image, face view of layer %u as "
               "input attachment", ia[i].img == &cube6 ? 6 : 12, ia[i].layer);
      fails += vcheck(&t, vexpect_layer, ia[i].layer, what);
   }

   /* 2b. Cube views sampled at each face's centre. */
   printf("views: cube sampling\n");
   VkSampler samp;
   VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
   sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
   sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
   sci.addressModeU = sci.addressModeV = sci.addressModeW =
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   CHECK(vkCreateSampler(c->dev, &sci, NULL, &samp));
   struct { VkImageView view; int base; const char *what; } cv[2] = {
      { cube6_cube, 0, "cube view of the 6-layer image (has INPUT_ATTACHMENT usage)" },
      { cube12_cube, 6, "cube view of layers 6-11 of the 12-layer image" },
   };
   for (int i = 0; i < 2; i++) {
      if (cv[i].view == VK_NULL_HANDLE)
         continue;
      VkDescriptorSetAllocateInfo ai = {
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, vpool, 1,
         &vdsl[1] };
      CHECK(vkAllocateDescriptorSets(c->dev, &ai, &set));
      VkDescriptorImageInfo ii = { samp, cv[i].view,
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
      VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL,
                                 set, 1, 0, 1,
                                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii,
                                 NULL, NULL };
      vkUpdateDescriptorSets(c->dev, 1, &w, 0, NULL);
      vdraw(c, &t, c->rp, fb_t, 1, p_cube, vpl[1], set, -1);
      fails += vcheck(&t, vexpect_face, cv[i].base, cv[i].what);
   }

   /* 2b'. 2D-array views of faces of the 6-layer image (native cube
    * layout: sampled from its 2D-array shadow, STATUS missing item 7).
    */
   printf("views: 2D-array views of a native cube image\n");
   struct { VkImageView view; int base; const char *what; } av[2] = {
      { cube6_arr[0], 0, "2D-array view of faces 0-5 of the 6-layer image" },
      { cube6_arr[1], 2, "2D-array view of faces 2-4 of the 6-layer image" },
   };
   for (int i = 0; i < 2; i++) {
      if (av[i].view == VK_NULL_HANDLE)
         continue;
      VkDescriptorSetAllocateInfo ai = {
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, vpool, 1,
         &vdsl[1] };
      CHECK(vkAllocateDescriptorSets(c->dev, &ai, &set));
      VkDescriptorImageInfo ii = { samp, av[i].view,
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
      VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL,
                                 set, 1, 0, 1,
                                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii,
                                 NULL, NULL };
      vkUpdateDescriptorSets(c->dev, 1, &w, 0, NULL);
      vdraw(c, &t, c->rp, fb_t, 1, p_layer, vpl[1], set, -1);
      fails += vcheck(&t, av[i].base == 0 ? vexpect_face : vexpect_layer3,
                      av[i].base, av[i].what);
   }

   /* 2c. 3D views sampled per slice. */
   printf("views: 3D sampling\n");
   for (int i = 0; i < 3; i++) {
      if (!vol[i].ok)
         continue;
      const uint32_t d = depths[i];
      void *smap;
      VkDeviceMemory smem;
      VkBuffer stage = host_buffer(c, 4 * 4 * 4 * d,
                                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &smap,
                                   &smem);
      uint8_t *s8 = smap;
      for (uint32_t z = 0; z < d; z++) {
         for (int k = 0; k < 16; k++) {
            uint8_t *p = s8 + 4 * (16 * z + k);
            p[0] = z & 255;
            p[1] = 20 + 40 * (z >> 8);
            p[2] = 77;
            p[3] = 255;
         }
      }
      VkCommandBuffer cb = cmd_begin(c, c->pool, 0);
      img_barrier(cb, vol[i].img, VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      VkBufferImageCopy reg = { 0 };
      reg.imageSubresource = (VkImageSubresourceLayers) {
         VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
      reg.imageExtent = (VkExtent3D) { 4, 4, d };
      vkCmdCopyBufferToImage(cb, stage, vol[i].img,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
      img_barrier(cb, vol[i].img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      CHECK(vkEndCommandBuffer(cb));
      submit_wait(c, cb, VK_NULL_HANDLE);
      vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);
      vkDestroyBuffer(c->dev, stage, NULL);
      vkFreeMemory(c->dev, smem, NULL);

      VkDescriptorSetAllocateInfo ai = {
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, vpool, 1,
         &vdsl[2] };
      CHECK(vkAllocateDescriptorSets(c->dev, &ai, &set));
      VkDescriptorImageInfo ii = { samp, vol_view[i],
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
      VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL,
                                 set, 2, 0, 1,
                                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii,
                                 NULL, NULL };
      vkUpdateDescriptorSets(c->dev, 1, &w, 0, NULL);
      vdraw(c, &t, c->rp, fb_t, 1, p_vol, vpl[2], set, (int32_t)d);
      char what[64];
      snprintf(what, sizeof(what), "3D view 4x4x%u, sampled per slice", d);
      fails += vcheck(&t, vexpect_slice, (int)d, what);
   }

   vkDeviceWaitIdle(c->dev);
   for (int i = 0; i < nfb; i++)
      vkDestroyFramebuffer(c->dev, fbs[i], NULL);
   vkDestroyDescriptorPool(c->dev, vpool, NULL);
   vkDestroySampler(c->dev, samp, NULL);
   vkDestroyPipeline(c->dev, p_ia, NULL);
   vkDestroyPipeline(c->dev, p_cube, NULL);
   vkDestroyPipeline(c->dev, p_vol, NULL);
   vkDestroyPipeline(c->dev, p_layer, NULL);
   vkDestroyRenderPass(c->dev, rp_ia, NULL);
   vkDestroyShaderModule(c->dev, vs, NULL);
   vkDestroyShaderModule(c->dev, fs_ia, NULL);
   vkDestroyShaderModule(c->dev, fs_cube, NULL);
   vkDestroyShaderModule(c->dev, fs_vol, NULL);
   vkDestroyShaderModule(c->dev, fs_layer, NULL);
   for (int i = 0; i < 3; i++) {
      vkDestroyPipelineLayout(c->dev, vpl[i], NULL);
      vkDestroyDescriptorSetLayout(c->dev, vdsl[i], NULL);
   }
   for (int i = 0; i < g_nvviews; i++)
      vkDestroyImageView(c->dev, g_vviews[i], NULL);
   vkDestroyImageView(c->dev, t.view, NULL);
   vkDestroyImage(c->dev, t.img, NULL);
   vkFreeMemory(c->dev, t.mem, NULL);
   vkDestroyBuffer(c->dev, t.rb, NULL);
   vkFreeMemory(c->dev, t.rbmem, NULL);
   struct vimg *all[] = { &cube6, &cube12, &img1d, &img3d, &ds6, &d32c, &bc6,
                          &vol[0], &vol[1], &vol[2] };
   for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++)
      vimg_destroy(c, all[i]);
   printf("views: %d checks failed\n", fails);
   ctx_destroy(c);
   return fails != 0;
}

/* ------------------------------------------------------------ depthfilter */

/* What the sampler returns for LINEAR filters on 32-bit and 24-bit depth
 * (STATUS missing item 9, validator rule M-06): the G45 surface format
 * table lists no "Sampling Engine Filtering" for R32_FLOAT and
 * R24_UNORM_X8_TYPELESS, which the emulated shadow compare of 2D arrays and
 * cube maps samples with the application's filter.  An 8x8 image with a
 * 0/1 column pattern (layer 1 of a 2-layer image, every face of a cube) is
 * sampled plainly at a texel boundary, at the centres of a 1-texel and a
 * 0-texel and a quarter texel off the 1-texel's centre (filtered: 0.5, 1,
 * 0, 0.75; nearest: 0 or 1, 1, 0, 1; anything else is garbage), and
 * through shadow samplers at the boundary with references 0.05 ... 0.95
 * (LESS_OR_EQUAL: the last reference that passes brackets the depth the
 * compare saw), with LINEAR and with NEAREST filters.  A measurement:
 * prints what the hardware returns, exit 0 unless an API call fails.
 */

#define DFW 40

static void
depth_fill(struct ctx *c, const struct vimg *o, VkFormat fmt, uint32_t layers)
{
   const uint32_t n = 64 * layers;
   void *smap;
   VkDeviceMemory smem;
   VkBuffer stage = host_buffer(c, 4 * n, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                &smap, &smem);
   uint32_t *p = smap;
   for (uint32_t i = 0; i < n; i++) {
      const bool one = (i % 8) & 1;
      if (fmt == VK_FORMAT_D32_SFLOAT) {
         const float f = one ? 1.0f : 0.0f;
         memcpy(&p[i], &f, 4);
      } else {
         p[i] = one ? 0xffffff : 0;
      }
   }
   VkCommandBuffer cb = cmd_begin(c, c->pool, 0);
   VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
   b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
   b.image = o->img;
   b.subresourceRange = (VkImageSubresourceRange) {
      VK_IMAGE_ASPECT_DEPTH_BIT |
         (fmt == VK_FORMAT_D24_UNORM_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : 0),
      0, 1, 0, layers };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
                        &b);
   VkBufferImageCopy reg = { 0 };
   reg.imageSubresource = (VkImageSubresourceLayers) {
      VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, layers };
   reg.imageExtent = (VkExtent3D) { 8, 8, 1 };
   vkCmdCopyBufferToImage(cb, stage, o->img,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
   b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
   b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0,
                        NULL, 1, &b);
   CHECK(vkEndCommandBuffer(cb));
   submit_wait(c, cb, VK_NULL_HANDLE);
   vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);
   vkDestroyBuffer(c->dev, stage, NULL);
   vkFreeMemory(c->dev, smem, NULL);
}

static int
test_depthfilter(void)
{
   struct ctx *c = ctx_create(false);
   static const VkFormat fmts[2] = { VK_FORMAT_D32_SFLOAT,
                                     VK_FORMAT_D24_UNORM_S8_UINT };
   static const char *names[2] = { "D32_SFLOAT (R32_FLOAT)",
                                   "D24_UNORM_S8_UINT (R24_UNORM_X8)" };
   const VkFormat tfmt = VK_FORMAT_R32G32B32A32_SFLOAT;

   VkDescriptorSetLayoutBinding lb[4];
   for (int i = 0; i < 4; i++)
      lb[i] = (VkDescriptorSetLayoutBinding) {
         i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
         VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
   VkDescriptorSetLayoutCreateInfo li = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
   li.bindingCount = 4;
   li.pBindings = lb;
   VkDescriptorSetLayout dsl;
   CHECK(vkCreateDescriptorSetLayout(c->dev, &li, NULL, &dsl));
   VkPipelineLayoutCreateInfo pli = {
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
   pli.setLayoutCount = 1;
   pli.pSetLayouts = &dsl;
   VkPipelineLayout pl;
   CHECK(vkCreatePipelineLayout(c->dev, &pli, NULL, &pl));
   VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8 };
   VkDescriptorPoolCreateInfo dpi = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
   dpi.maxSets = 4;
   dpi.poolSizeCount = 1;
   dpi.pPoolSizes = &ps;
   VkDescriptorPool pool;
   CHECK(vkCreateDescriptorPool(c->dev, &dpi, NULL, &pool));

   VkSampler plains[2], shadows[2];
   for (int i = 0; i < 2; i++) {
      VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
      sci.magFilter = sci.minFilter = i ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
      sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
      sci.addressModeU = sci.addressModeV = sci.addressModeW =
         VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      CHECK(vkCreateSampler(c->dev, &sci, NULL, &plains[i]));
      sci.compareEnable = VK_TRUE;
      sci.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
      CHECK(vkCreateSampler(c->dev, &sci, NULL, &shadows[i]));
   }

   /* Target DFW x 1 RGBA32F, render pass as make_rp. */
   VkDeviceMemory tmem, rbmem;
   VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
   ii.imageType = VK_IMAGE_TYPE_2D;
   ii.format = tfmt;
   ii.extent = (VkExtent3D) { DFW, 1, 1 };
   ii.mipLevels = 1;
   ii.arrayLayers = 1;
   ii.samples = VK_SAMPLE_COUNT_1_BIT;
   ii.tiling = VK_IMAGE_TILING_OPTIMAL;
   ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
              VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
   VkImage timg;
   CHECK(vkCreateImage(c->dev, &ii, NULL, &timg));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(c->dev, timg, &req);
   VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL,
                               req.size, mem_type(c, req.memoryTypeBits, 0) };
   CHECK(vkAllocateMemory(c->dev, &ai, NULL, &tmem));
   CHECK(vkBindImageMemory(c->dev, timg, tmem, 0));
   VkImageView tview = make_view(c, timg, tfmt);
   void *map;
   VkBuffer rb = host_buffer(c, DFW * 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             &map, &rbmem);
   VkRenderPass rp = make_rp(c, tfmt, false);
   VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
   fi.renderPass = rp;
   fi.attachmentCount = 1;
   fi.pAttachments = &tview;
   fi.width = DFW;
   fi.height = 1;
   fi.layers = 1;
   VkFramebuffer fb;
   CHECK(vkCreateFramebuffer(c->dev, &fi, NULL, &fb));
   VkShaderModule vs = make_shader(c, fsq_spv, sizeof(fsq_spv));
   VkShaderModule fs = make_shader(c, vdepth_spv, sizeof(vdepth_spv));
   VkPipeline pipe = vpipe(c, rp, pl, vs, fs, DFW, 1);

   for (int run = 0; run < 4; run++) {
      const int fi_ = run >> 1, filt = run & 1;
      const VkFormat fmt = fmts[fi_];
      const VkSampler plain = plains[filt], shadow = shadows[filt];
      const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT |
                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      struct vimg arr, cube;
      vimg_create(c, VK_IMAGE_TYPE_2D, fmt, 8, 8, 1, 2, 0, usage, names[fi_],
                  &arr);
      vimg_create(c, VK_IMAGE_TYPE_2D, fmt, 8, 8, 1, 6,
                  VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, usage, names[fi_],
                  &cube);
      if (!arr.ok || !cube.ok) {
         vimg_destroy(c, &arr);
         vimg_destroy(c, &cube);
         continue;
      }
      depth_fill(c, &arr, fmt, 2);
      depth_fill(c, &cube, fmt, 6);
      const int first = g_nvviews;
      VkImageView av = vview(c, &arr, VK_IMAGE_VIEW_TYPE_2D_ARRAY, fmt,
                             VK_IMAGE_ASPECT_DEPTH_BIT, 0, 2);
      VkImageView cv = vview(c, &cube, VK_IMAGE_VIEW_TYPE_CUBE, fmt,
                             VK_IMAGE_ASPECT_DEPTH_BIT, 0, 6);
      VkDescriptorSetAllocateInfo dai = {
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, pool, 1, &dsl };
      VkDescriptorSet set;
      CHECK(vkAllocateDescriptorSets(c->dev, &dai, &set));
      const VkImageLayout lay = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkDescriptorImageInfo di[4] = {
         { plain, av, lay }, { plain, cv, lay },
         { shadow, av, lay }, { shadow, cv, lay },
      };
      VkWriteDescriptorSet w[4];
      for (int i = 0; i < 4; i++)
         w[i] = (VkWriteDescriptorSet) {
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, i, 0, 1,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di[i], NULL, NULL };
      vkUpdateDescriptorSets(c->dev, 4, w, 0, NULL);

      VkCommandBuffer cb = cmd_begin(c, c->pool, 0);
      VkClearValue clear = { 0 };
      VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
      rbi.renderPass = rp;
      rbi.framebuffer = fb;
      rbi.renderArea = (VkRect2D) { { 0, 0 }, { DFW, 1 } };
      rbi.clearValueCount = 1;
      rbi.pClearValues = &clear;
      vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1,
                              &set, 0, NULL);
      vkCmdDraw(cb, 3, 1, 0, 0);
      vkCmdEndRenderPass(cb);
      VkBufferImageCopy reg = { 0 };
      reg.imageSubresource = (VkImageSubresourceLayers) {
         VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
      reg.imageExtent = (VkExtent3D) { DFW, 1, 1 };
      vkCmdCopyImageToBuffer(cb, timg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb,
                             1, &reg);
      CHECK(vkEndCommandBuffer(cb));
      memset(map, 0, DFW * 16);
      submit_wait(c, cb, VK_NULL_HANDLE);
      vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);

      const float *px = map;
      printf("depthfilter %s, %s filters:\n", names[fi_],
             filt ? "NEAREST" : "LINEAR");
      printf("  plain lookups at u = boundary, 1-texel centre, 0-texel "
             "centre, quarter off (filtered 0.5 1 0 0.75, nearest 0|1 1 0 1)\n"
             "    2D array: %.6f %.6f %.6f %.6f\n"
             "    cube:     %.6f %.6f %.6f %.6f\n",
             px[0], px[4], px[8], px[12], px[1], px[5], px[9], px[13]);
      printf("  shadow LESS_OR_EQUAL at the boundary, reference: ");
      for (int r = 0; r < 10; r++)
         printf(" %.2f", (r + 0.5) / 10);
      printf("\n    2D array:                      ");
      for (int r = 0; r < 10; r++)
         printf(" %4.2f", px[4 * (4 * r) + 2]);
      printf("\n    cube:                          ");
      for (int r = 0; r < 10; r++)
         printf(" %4.2f", px[4 * (4 * r) + 3]);
      printf("\n");
      bool uniform = true;
      for (int x = 4; x < DFW; x++)
         uniform &= px[4 * x] == px[4 * (x % 4)] &&
                    px[4 * x + 1] == px[4 * (x % 4) + 1];
      if (!uniform)
         printf("  (plain lookups differ between pixels of the same u)\n");
      vkDeviceWaitIdle(c->dev);
      vkFreeDescriptorSets(c->dev, pool, 1, &set);
      vkDestroyImageView(c->dev, g_vviews[first], NULL);
      vkDestroyImageView(c->dev, g_vviews[first + 1], NULL);
      g_nvviews = first;
      vimg_destroy(c, &arr);
      vimg_destroy(c, &cube);
   }
   vkDestroyPipeline(c->dev, pipe, NULL);
   vkDestroyShaderModule(c->dev, vs, NULL);
   vkDestroyShaderModule(c->dev, fs, NULL);
   vkDestroyFramebuffer(c->dev, fb, NULL);
   vkDestroyRenderPass(c->dev, rp, NULL);
   vkDestroyImageView(c->dev, tview, NULL);
   vkDestroyImage(c->dev, timg, NULL);
   vkFreeMemory(c->dev, tmem, NULL);
   vkDestroyBuffer(c->dev, rb, NULL);
   vkFreeMemory(c->dev, rbmem, NULL);
   for (int i = 0; i < 2; i++) {
      vkDestroySampler(c->dev, plains[i], NULL);
      vkDestroySampler(c->dev, shadows[i], NULL);
   }
   vkDestroyDescriptorPool(c->dev, pool, NULL);
   vkDestroyPipelineLayout(c->dev, pl, NULL);
   vkDestroyDescriptorSetLayout(c->dev, dsl, NULL);
   ctx_destroy(c);
   return 0;
}

/* ---------------------------------------------------------------- samplers
 *
 * 16 separate samplers used with 2D, 1D, cube, NPOT cube and depth images
 * in one shader (samp_lookups.glsl): more (sampler, lookup class) pairs
 * than the 16 SAMPLER_STATE entries of a Gen4 message's Sampler Index,
 * with the fetch-class entries of the texture emulation (cube lookups,
 * per-texel depth compares) among the high ones.  Once in the FS (pixel
 * k), once in the VS (point k).  Sampler i < 14: minLod = maxLod = i % 4
 * (the level), CLAMP_TO_BORDER on all axes if (i / 4) is odd (else
 * CLAMP_TO_EDGE), border white if i >= 8 (else transparent black), LINEAR
 * filtering, NEAREST mipmapping.  Samplers 14 and 15 compare (LESS,
 * GREATER).  Every level and layer of the colour images is one colour
 * (samp_color) and every layer of the depth images one depth
 * (samp_depth_value), so only the level, the border, the face and the
 * compare decide a result.
 */

#define SW 64
#define SAMP_LOOKUPS 57

static void
samp_color(int kind, int layer, int level, uint8_t out[4])
{
   out[0] = 20 + 50 * level;
   out[1] = 30 + 70 * kind;
   out[2] = 10 + 35 * layer;
   out[3] = 255 - 20 * level;
}

/* Depth of layer @l: 2D array 0.25, 0.75; cube face f 0.1 + 0.15 f. */
static float
samp_depth_value(bool cube, int l)
{
   return cube ? 0.1f + 0.15f * l : (l ? 0.75f : 0.25f);
}

static void
samp_expect(int k, bool fs, uint8_t out[4])
{
   if (k < 42) {
      const int i = k < 14 ? k : k < 28 ? k - 14 : k - 28;
      const int level = i % 4;
      if (k < 14) {
         if ((i / 4) & 1) {
            memset(out, i >= 8 ? 255 : 0, 4);
            return;
         }
         samp_color(0, 0, level, out);
      } else if (k < 28) {
         samp_color(1, 0, level, out);
      } else {
         samp_color(2, i % 6, level, out);
      }
   } else if (k < 48) {
      const int i = k - 42;
      samp_color(3, i, (i % 4 < 2 ? i % 4 : 2), out);   /* 7x7: levels 0..2 */
   } else if (k == 48) {
      samp_color(0, 0, 2, out);
   } else if (k < SAMP_LOOKUPS) {
      const int j = k - 49;
      const bool cube = j >= 4;
      const float d = samp_depth_value(cube, cube ? ((j & 1) ? 4 : 1) : (j & 1));
      const bool less = (j & 2) == 0;
      const bool pass = less ? 0.5f < d : 0.5f > d;
      memset(out, pass ? 255 : 0, 3);
      out[3] = 255;
   } else if (fs) {
      const uint8_t e[4] = { 0, 0, 255, 255 };   /* lookup()'s default */
      memcpy(out, e, 4);
   } else {
      memset(out, 0, 4);                       /* not drawn: the clear */
   }
}

/* A depth image (D32_SFLOAT, one level) of @layers layers, each cleared to
 * samp_depth_value(), and its view of type @vtype.
 */
static VkImageView
samp_depth(struct ctx *c, VkImageViewType vtype, uint32_t w, uint32_t layers,
           VkImage *img, VkDeviceMemory *mem)
{
   const bool cube = vtype == VK_IMAGE_VIEW_TYPE_CUBE;
   VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
   ii.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
   ii.imageType = VK_IMAGE_TYPE_2D;
   ii.format = VK_FORMAT_D32_SFLOAT;
   ii.extent = (VkExtent3D) { w, w, 1 };
   ii.mipLevels = 1;
   ii.arrayLayers = layers;
   ii.samples = VK_SAMPLE_COUNT_1_BIT;
   ii.tiling = VK_IMAGE_TILING_OPTIMAL;
   ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   CHECK(vkCreateImage(c->dev, &ii, NULL, img));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(c->dev, *img, &req);
   VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL,
                               req.size, mem_type(c, req.memoryTypeBits, 0) };
   CHECK(vkAllocateMemory(c->dev, &ai, NULL, mem));
   CHECK(vkBindImageMemory(c->dev, *img, *mem, 0));

   VkCommandBuffer cb = cmd_begin(c, c->pool, 0);
   VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
   b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
   b.image = *img;
   b.subresourceRange = (VkImageSubresourceRange) {
      VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, layers };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
                        &b);
   for (uint32_t l = 0; l < layers; l++) {
      const VkClearDepthStencilValue v = { samp_depth_value(cube, l), 0 };
      const VkImageSubresourceRange r = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, l, 1 };
      vkCmdClearDepthStencilImage(cb, *img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  &v, 1, &r);
   }
   b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
   b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0,
                        NULL, 1, &b);
   CHECK(vkEndCommandBuffer(cb));
   submit_wait(c, cb, VK_NULL_HANDLE);
   vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);

   VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
   vi.image = *img;
   vi.viewType = vtype;
   vi.format = VK_FORMAT_D32_SFLOAT;
   vi.subresourceRange = (VkImageSubresourceRange) {
      VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, layers };
   VkImageView v;
   CHECK(vkCreateImageView(c->dev, &vi, NULL, &v));
   return v;
}
static VkImageView
samp_image(struct ctx *c, VkImageType type, VkImageViewType vtype, uint32_t w,
           uint32_t h, uint32_t layers, int kind, VkImage *img,
           VkDeviceMemory *mem)
{
   uint32_t levels = 1;
   while (levels < 4 && ((w > h ? w : h) >> levels) > 0)
      levels++;
   VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
   ii.flags = vtype == VK_IMAGE_VIEW_TYPE_CUBE ?
              VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
   ii.imageType = type;
   ii.format = VK_FORMAT_R8G8B8A8_UNORM;
   ii.extent = (VkExtent3D) { w, h, 1 };
   ii.mipLevels = levels;
   ii.arrayLayers = layers;
   ii.samples = VK_SAMPLE_COUNT_1_BIT;
   ii.tiling = VK_IMAGE_TILING_OPTIMAL;
   ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   CHECK(vkCreateImage(c->dev, &ii, NULL, img));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(c->dev, *img, &req);
   VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL,
                               req.size, mem_type(c, req.memoryTypeBits, 0) };
   CHECK(vkAllocateMemory(c->dev, &ai, NULL, mem));
   CHECK(vkBindImageMemory(c->dev, *img, *mem, 0));

   VkCommandBuffer cb = cmd_begin(c, c->pool, 0);
   VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
   b.srcAccessMask = 0;
   b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
   b.image = *img;
   b.subresourceRange = (VkImageSubresourceRange) {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, layers };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
                        &b);
   for (uint32_t l = 0; l < layers; l++) {
      for (uint32_t m = 0; m < levels; m++) {
         uint8_t k[4];
         samp_color(kind, l, m, k);
         VkClearColorValue cc = { { k[0] / 255.0f, k[1] / 255.0f,
                                    k[2] / 255.0f, k[3] / 255.0f } };
         VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, m, 1, l, 1 };
         vkCmdClearColorImage(cb, *img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              &cc, 1, &r);
      }
   }
   b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
   b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0,
                        NULL, 1, &b);
   CHECK(vkEndCommandBuffer(cb));
   submit_wait(c, cb, VK_NULL_HANDLE);
   vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);

   VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
   vi.image = *img;
   vi.viewType = vtype;
   vi.format = VK_FORMAT_R8G8B8A8_UNORM;
   vi.subresourceRange = (VkImageSubresourceRange) {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, layers };
   VkImageView v;
   CHECK(vkCreateImageView(c->dev, &vi, NULL, &v));
   return v;
}

static int
test_samplers(void)
{
   struct ctx *c = ctx_create(false);
   const VkFormat rgba = VK_FORMAT_R8G8B8A8_UNORM;

   VkImage img[6];
   VkDeviceMemory mem[6];
   VkImageView view[6] = {
      samp_image(c, VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, 8, 8, 1, 0,
                 &img[0], &mem[0]),
      samp_image(c, VK_IMAGE_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D, 8, 1, 1, 1,
                 &img[1], &mem[1]),
      samp_image(c, VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE, 8, 8, 6, 2,
                 &img[2], &mem[2]),
      samp_image(c, VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_CUBE, 7, 7, 6, 3,
                 &img[3], &mem[3]),
      samp_depth(c, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 4, 2, &img[4], &mem[4]),
      samp_depth(c, VK_IMAGE_VIEW_TYPE_CUBE, 4, 6, &img[5], &mem[5]),
   };

   VkSampler samp[16];
   for (int i = 0; i < 16; i++) {
      VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
      si.magFilter = si.minFilter = VK_FILTER_LINEAR;
      si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
      const VkSamplerAddressMode m = ((i / 4) & 1) ?
         VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER :
         VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      si.addressModeU = si.addressModeV = si.addressModeW = m;
      si.minLod = si.maxLod = (float)(i % 4);
      si.borderColor = i >= 8 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE :
                                VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
      if (i >= 14) {
         si.addressModeU = si.addressModeV = si.addressModeW =
            VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
         si.minLod = si.maxLod = 0.0f;
         si.compareEnable = VK_TRUE;
         si.compareOp = i == 14 ? VK_COMPARE_OP_LESS : VK_COMPARE_OP_GREATER;
      }
      CHECK(vkCreateSampler(c->dev, &si, NULL, &samp[i]));
   }

   const VkShaderStageFlags stages =
      VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
   VkDescriptorSetLayoutBinding lb[7] = {
      { 0, VK_DESCRIPTOR_TYPE_SAMPLER, 16, stages, NULL },
      { 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, stages, NULL },
      { 2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, stages, NULL },
      { 3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, stages, NULL },
      { 4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, stages, NULL },
      { 5, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, stages, NULL },
      { 6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, stages, NULL },
   };
   VkDescriptorSetLayoutCreateInfo li = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
   li.bindingCount = 7;
   li.pBindings = lb;
   VkDescriptorSetLayout dsl;
   CHECK(vkCreateDescriptorSetLayout(c->dev, &li, NULL, &dsl));
   VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
   pli.setLayoutCount = 1;
   pli.pSetLayouts = &dsl;
   VkPipelineLayout pl;
   CHECK(vkCreatePipelineLayout(c->dev, &pli, NULL, &pl));
   VkDescriptorPoolSize ps[2] = {
      { VK_DESCRIPTOR_TYPE_SAMPLER, 16 },
      { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 6 },
   };
   VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
   dpi.maxSets = 1;
   dpi.poolSizeCount = 2;
   dpi.pPoolSizes = ps;
   VkDescriptorPool pool;
   CHECK(vkCreateDescriptorPool(c->dev, &dpi, NULL, &pool));
   VkDescriptorSetAllocateInfo sai = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, pool, 1, &dsl };
   VkDescriptorSet set;
   CHECK(vkAllocateDescriptorSets(c->dev, &sai, &set));
   VkDescriptorImageInfo si[16], ti[6];
   for (int i = 0; i < 16; i++)
      si[i] = (VkDescriptorImageInfo) { samp[i], VK_NULL_HANDLE,
                                        VK_IMAGE_LAYOUT_UNDEFINED };
   for (int i = 0; i < 6; i++)
      ti[i] = (VkDescriptorImageInfo) { VK_NULL_HANDLE, view[i],
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
   VkWriteDescriptorSet w[7] = {
      { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 0, 0, 16,
        VK_DESCRIPTOR_TYPE_SAMPLER, si, NULL, NULL },
      { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 1, 0, 1,
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ti[0], NULL, NULL },
      { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 2, 0, 1,
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ti[1], NULL, NULL },
      { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 3, 0, 1,
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ti[2], NULL, NULL },
      { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 4, 0, 1,
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ti[3], NULL, NULL },
      { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 5, 0, 1,
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ti[4], NULL, NULL },
      { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, set, 6, 0, 1,
        VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ti[5], NULL, NULL },
   };
   vkUpdateDescriptorSets(c->dev, 7, w, 0, NULL);

   VkDeviceMemory tmem, rbmem;
   VkImage timg = make_image(c, rgba, SW, 1,
                             VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                             VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &tmem);
   VkImageView tview = make_view(c, timg, rgba);
   void *map;
   VkBuffer rb = host_buffer(c, SW * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &map,
                             &rbmem);
   VkRenderPass rp = make_rp(c, rgba, false);
   VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
   fi.renderPass = rp;
   fi.attachmentCount = 1;
   fi.pAttachments = &tview;
   fi.width = SW;
   fi.height = 1;
   fi.layers = 1;
   VkFramebuffer fb;
   CHECK(vkCreateFramebuffer(c->dev, &fi, NULL, &fb));

   VkShaderModule fsq = make_shader(c, fsq_spv, sizeof(fsq_spv));
   VkShaderModule fs = make_shader(c, samp_spv, sizeof(samp_spv));
   VkShaderModule vs = make_shader(c, sampv_spv, sizeof(sampv_spv));
   VkShaderModule fsc = make_shader(c, sampc_spv, sizeof(sampc_spv));
   VkPipeline pipe[2] = {
      vpipe_topo(c, rp, pl, fsq, fs, SW, 1, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST),
      vpipe_topo(c, rp, pl, vs, fsc, SW, 1, VK_PRIMITIVE_TOPOLOGY_POINT_LIST),
   };
   printf("samplers: 16 samplers x (2D, 1D, cube, NPOT cube, depth compare) + "
          "texelFetch, pipelines created\n");

   int fails = 0;
   for (int p = 0; p < 2; p++) {
      VkCommandBuffer cb = cmd_begin(c, c->pool, 0);
      VkClearValue clear;
      memset(&clear, 0, sizeof(clear));
      VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
      rbi.renderPass = rp;
      rbi.framebuffer = fb;
      rbi.renderArea = (VkRect2D) { { 0, 0 }, { SW, 1 } };
      rbi.clearValueCount = 1;
      rbi.pClearValues = &clear;
      vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe[p]);
      vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1,
                              &set, 0, NULL);
      vkCmdDraw(cb, p == 0 ? 3 : SAMP_LOOKUPS, 1, 0, 0);
      vkCmdEndRenderPass(cb);
      VkBufferImageCopy reg = { 0 };
      reg.imageSubresource = (VkImageSubresourceLayers) {
         VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
      reg.imageExtent = (VkExtent3D) { SW, 1, 1 };
      vkCmdCopyImageToBuffer(cb, timg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             rb, 1, &reg);
      CHECK(vkEndCommandBuffer(cb));
      memset(map, 0x5a, SW * 4);
      submit_wait(c, cb, VK_NULL_HANDLE);
      vkFreeCommandBuffers(c->dev, c->pool, 1, &cb);

      int bad = 0;
      for (int k = 0; k < SW; k++) {
         uint8_t e[4];
         samp_expect(k, p == 0, e);
         const uint8_t *px = (const uint8_t *)map + 4 * k;
         bool ok = true;
         for (int ch = 0; ch < 4; ch++)
            ok &= abs((int)px[ch] - (int)e[ch]) <= 1;
         if (!ok && bad++ < 8)
            printf("  %s lookup %d: expected %d %d %d %d, got %d %d %d %d\n",
                   p == 0 ? "FS" : "VS", k, e[0], e[1], e[2], e[3], px[0],
                   px[1], px[2], px[3]);
      }
      printf("  %s: %d of %d pixels wrong: %s\n", p == 0 ? "FS" : "VS", bad,
             SW, bad ? "FAIL" : "ok");
      fails += bad != 0;
   }

   for (int p = 0; p < 2; p++)
      vkDestroyPipeline(c->dev, pipe[p], NULL);
   vkDestroyShaderModule(c->dev, fsq, NULL);
   vkDestroyShaderModule(c->dev, fs, NULL);
   vkDestroyShaderModule(c->dev, vs, NULL);
   vkDestroyShaderModule(c->dev, fsc, NULL);
   vkDestroyFramebuffer(c->dev, fb, NULL);
   vkDestroyRenderPass(c->dev, rp, NULL);
   vkDestroyImageView(c->dev, tview, NULL);
   vkDestroyImage(c->dev, timg, NULL);
   vkFreeMemory(c->dev, tmem, NULL);
   vkDestroyBuffer(c->dev, rb, NULL);
   vkFreeMemory(c->dev, rbmem, NULL);
   for (int i = 0; i < 6; i++) {
      vkDestroyImageView(c->dev, view[i], NULL);
      vkDestroyImage(c->dev, img[i], NULL);
      vkFreeMemory(c->dev, mem[i], NULL);
   }
   for (int i = 0; i < 16; i++)
      vkDestroySampler(c->dev, samp[i], NULL);
   vkDestroyDescriptorPool(c->dev, pool, NULL);
   vkDestroyPipelineLayout(c->dev, pl, NULL);
   vkDestroyDescriptorSetLayout(c->dev, dsl, NULL);
   ctx_destroy(c);
   printf("samplers: %s\n", fails ? "FAILED" : "ok");
   return fails ? 1 : 0;
}

/* ------------------------------------------------------------ vbstride */

/* Vertex bindings of stride 2048, one above the 11-bit pitch field
 * (STATUS item 12): the driver repacks them per draw on the CPU.  64 cells
 * of 8x8 pixels in a 64x64 target, drawn by: non-indexed draws (cells
 * 0-15), indexed draws with a first index and vertex offset (16-31), one
 * instanced draw with a per-instance binding of stride 2048 and a first
 * instance (32-39), an indirect draw (40-47), non-indexed draws after the
 * stride-2048 binding was rebound to another buffer at an offset (48-55),
 * an indexed indirect draw (56-63).  Each cell's colour comes from the
 * per-vertex binding (R, G: the attribute at offset 2044, at the end of the
 * stride), a binding of stride 16 (B) and the per-instance binding (A).
 */

#define VBS_STRIDE 2048
#define VBS_CELLS 64
#define VBS_W 64

static uint8_t vbs_r(int buf, int c) { return (uint8_t)(17 + 3 * c + 101 * buf); }
static uint8_t vbs_g(int buf, int c) { return (uint8_t)(250 - 3 * c - 37 * buf); }
static uint8_t vbs_b(int c) { return (uint8_t)(5 + (c * 7) % 241); }
static uint8_t vbs_a(int i) { return (uint8_t)(255 - 19 * i); }

/* The corners of cell @c in NDC. */
static void
vbs_corners(int c, float x[2], float y[2])
{
   const float cw = 2.0f / 8.0f;
   x[0] = -1.0f + cw * (c % 8);
   x[1] = x[0] + cw;
   y[0] = -1.0f + cw * (c / 8);
   y[1] = y[0] + cw;
}

static void
vbs_vertex(uint8_t *base, int index, float px, float py, int buf, int cell)
{
   uint8_t *v = base + (size_t)index * VBS_STRIDE;
   memcpy(v, &px, 4);
   memcpy(v + 4, &py, 4);
   const uint8_t col[4] = { vbs_r(buf, cell), vbs_g(buf, cell), 0x5a, 0xa5 };
   memcpy(v + 2044, col, 4);
}

static int
test_vbstride(void)
{
   struct ctx *c = ctx_create(false);
   struct target *t = target_create(c, VBS_W, VBS_W);

   /* Binding 0: 6 vertices per cell (indices 0-383), then 4 per cell for
    * the indexed draws (384-639); buffer 1 is a second copy with other
    * colours, bound at an offset of two strides.
    */
   const int nv = 6 * VBS_CELLS + 4 * VBS_CELLS;
   void *m0, *m1, *m2, *mi, *mx, *mind;
   VkDeviceMemory mem[6];
   VkBuffer vb0 = host_buffer(c, (VkDeviceSize)nv * VBS_STRIDE,
                              VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &m0, &mem[0]);
   VkBuffer vb0b = host_buffer(c, (VkDeviceSize)(nv + 2) * VBS_STRIDE,
                               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &m1, &mem[1]);
   VkBuffer vinst = host_buffer(c, 16 * VBS_STRIDE,
                                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &mi, &mem[2]);
   VkBuffer vx = host_buffer(c, (VkDeviceSize)nv * 16,
                             VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &mx, &mem[3]);
   VkBuffer ib = host_buffer(c, 6 * VBS_CELLS * 4,
                             VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &m2, &mem[4]);
   VkBuffer indirect = host_buffer(c, 64 * 20, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                                   &mind, &mem[5]);
   memset(m0, 0xcc, (size_t)nv * VBS_STRIDE);
   memset(m1, 0xcc, (size_t)(nv + 2) * VBS_STRIDE);
   memset(mi, 0xcc, 16 * VBS_STRIDE);
   uint8_t *b1 = (uint8_t *)m1 + 2 * VBS_STRIDE;
   for (int cell = 0; cell < VBS_CELLS; cell++) {
      float x[2], y[2];
      vbs_corners(cell, x, y);
      const float tri[6][2] = { { x[0], y[0] }, { x[1], y[0] }, { x[0], y[1] },
                                { x[0], y[1] }, { x[1], y[0] }, { x[1], y[1] } };
      for (int k = 0; k < 6; k++) {
         vbs_vertex(m0, 6 * cell + k, tri[k][0], tri[k][1], 0, cell);
         vbs_vertex(b1, 6 * cell + k, tri[k][0], tri[k][1], 1, cell);
      }
      const float quad[4][2] = { { x[0], y[0] }, { x[1], y[0] },
                                 { x[0], y[1] }, { x[1], y[1] } };
      for (int k = 0; k < 4; k++)
         vbs_vertex(m0, 384 + 4 * cell + k, quad[k][0], quad[k][1], 0, cell);
      static const uint32_t q[6] = { 0, 1, 2, 2, 1, 3 };
      for (int k = 0; k < 6; k++)
         ((uint32_t *)m2)[6 * cell + k] = 4 * cell + q[k];
   }
   for (int v = 0; v < nv; v++) {
      /* One value per cell (the flat input comes from either triangle's
       * provoking vertex), different for the two vertex ranges.
       */
      const int cell = v < 384 ? v / 6 : (v - 384) / 4 + VBS_CELLS;
      const uint8_t e[4] = { 0, 0, vbs_b(cell), 0 };
      memcpy((uint8_t *)mx + 16 * v, e, 4);
   }
   /* Instance i: offset i cells to the right of cell 32 for i in 1..8
    * (instance 0: none), alpha vbs_a(i).
    */
   for (int i = 0; i < 16; i++) {
      uint8_t *p = (uint8_t *)mi + (size_t)i * VBS_STRIDE;
      const float off[2] = { i >= 1 && i <= 8 ? 0.25f * (i - 1) : 0.0f, 0.0f };
      memcpy(p + 8, off, 8);
      const uint8_t a[4] = { 0, 0, 0, vbs_a(i) };
      memcpy(p + 1020, a, 4);
   }
   /* Indirect: 8 VkDrawIndirectCommand for cells 40-47, then 8
    * VkDrawIndexedIndirectCommand for cells 56-63.
    */
   uint32_t *ind = mind;
   for (int k = 0; k < 8; k++) {
      const uint32_t d[4] = { 6, 1, 6 * (40 + k), 0 };
      memcpy(ind + 4 * k, d, 16);
   }
   uint32_t *ind2 = ind + 32;
   for (int k = 0; k < 8; k++) {
      const uint32_t d[5] = { 6, 1, 6 * (56 + k), 384, 0 };
      memcpy(ind2 + 5 * k, d, 20);
   }

   VkShaderModule vs = make_shader(c, vbs_spv, sizeof(vbs_spv));
   VkShaderModule fs = make_shader(c, vbsf_spv, sizeof(vbsf_spv));
   VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
   VkPipelineLayout pl;
   CHECK(vkCreatePipelineLayout(c->dev, &pli, NULL, &pl));
   VkPipelineShaderStageCreateInfo st[2] = {
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
        VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL },
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
        VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL },
   };
   VkVertexInputBindingDescription vbd[3] = {
      { 0, VBS_STRIDE, VK_VERTEX_INPUT_RATE_VERTEX },
      { 1, VBS_STRIDE, VK_VERTEX_INPUT_RATE_INSTANCE },
      { 2, 16, VK_VERTEX_INPUT_RATE_VERTEX },
   };
   VkVertexInputAttributeDescription va[5] = {
      { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 },
      { 1, 0, VK_FORMAT_R8G8B8A8_UNORM, 2044 },
      { 2, 1, VK_FORMAT_R32G32_SFLOAT, 8 },
      { 3, 1, VK_FORMAT_R8G8B8A8_UNORM, 1020 },
      { 4, 2, VK_FORMAT_R8G8B8A8_UNORM, 0 },
   };
   VkPipelineVertexInputStateCreateInfo vi = {
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
   vi.vertexBindingDescriptionCount = 3;
   vi.pVertexBindingDescriptions = vbd;
   vi.vertexAttributeDescriptionCount = 5;
   vi.pVertexAttributeDescriptions = va;
   VkPipelineInputAssemblyStateCreateInfo ia = {
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
   ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
   VkPipelineViewportStateCreateInfo vps = {
      VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
   vps.viewportCount = 1;
   vps.scissorCount = 1;
   VkPipelineRasterizationStateCreateInfo rs = {
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
   rs.polygonMode = VK_POLYGON_MODE_FILL;
   rs.cullMode = VK_CULL_MODE_NONE;
   rs.lineWidth = 1.0f;
   VkPipelineMultisampleStateCreateInfo ms = {
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
   ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
   VkPipelineColorBlendAttachmentState ba = { 0 };
   ba.colorWriteMask = 0xf;
   VkPipelineColorBlendStateCreateInfo cbs = {
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
   cbs.attachmentCount = 1;
   cbs.pAttachments = &ba;
   VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
   VkPipelineDynamicStateCreateInfo dsi = {
      VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
   dsi.dynamicStateCount = 2;
   dsi.pDynamicStates = dyn;
   VkGraphicsPipelineCreateInfo pi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
   pi.stageCount = 2;
   pi.pStages = st;
   pi.pVertexInputState = &vi;
   pi.pInputAssemblyState = &ia;
   pi.pViewportState = &vps;
   pi.pRasterizationState = &rs;
   pi.pMultisampleState = &ms;
   pi.pColorBlendState = &cbs;
   pi.pDynamicState = &dsi;
   pi.layout = pl;
   pi.renderPass = c->rp;
   VkPipeline pipe;
   CHECK(vkCreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1, &pi, NULL, &pipe));

   VkCommandBuffer cb = cmd_begin(c, t->pool, 0);
   VkClearValue clear = { .color = { .float32 = { 0, 0, 0, 0 } } };
   VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
   rbi.renderPass = c->rp;
   rbi.framebuffer = t->fb;
   rbi.renderArea.extent = (VkExtent2D) { VBS_W, VBS_W };
   rbi.clearValueCount = 1;
   rbi.pClearValues = &clear;
   vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
   VkViewport vp = { 0, 0, VBS_W, VBS_W, 0, 1 };
   VkRect2D sc = { { 0, 0 }, { VBS_W, VBS_W } };
   vkCmdSetViewport(cb, 0, 1, &vp);
   vkCmdSetScissor(cb, 0, 1, &sc);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
   VkBuffer bufs[3] = { vb0, vinst, vx };
   VkDeviceSize offs[3] = { 0, 0, 0 };
   vkCmdBindVertexBuffers(cb, 0, 3, bufs, offs);
   vkCmdBindIndexBuffer(cb, ib, 0, VK_INDEX_TYPE_UINT32);
   for (int cell = 0; cell < 16; cell++)
      vkCmdDraw(cb, 6, 1, 6 * cell, 0);
   for (int cell = 16; cell < 32; cell++)
      vkCmdDrawIndexed(cb, 6, 1, 6 * cell, 384, 0);
   vkCmdDraw(cb, 6, 8, 6 * 32, 1);
   vkCmdDrawIndirect(cb, indirect, 0, 8, 16);
   /* Binding 0 rebound: buffer 1 at two strides, the indices unchanged. */
   VkDeviceSize off2 = 2 * VBS_STRIDE;
   vkCmdBindVertexBuffers(cb, 0, 1, &vb0b, &off2);
   for (int cell = 48; cell < 56; cell++)
      vkCmdDraw(cb, 6, 1, 6 * cell, 0);
   vkCmdBindVertexBuffers(cb, 0, 1, &vb0, offs);
   vkCmdDrawIndexedIndirect(cb, indirect, 128, 8, 20);
   vkCmdEndRenderPass(cb);
   VkBufferImageCopy rg = { 0 };
   rg.imageSubresource = (VkImageSubresourceLayers) { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
   rg.imageExtent = (VkExtent3D) { VBS_W, VBS_W, 1 };
   vkCmdCopyImageToBuffer(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->rb,
                          1, &rg);
   CHECK(vkEndCommandBuffer(cb));
   submit_wait(c, cb, VK_NULL_HANDLE);

   int bad = 0;
   for (int y = 0; y < VBS_W; y++) {
      for (int x = 0; x < VBS_W; x++) {
         const int cell = (y / 8) * 8 + x / 8;
         int buf = cell >= 48 && cell < 56 ? 1 : 0;
         int base_cell = cell, inst = 0, vtx;
         if (cell >= 32 && cell < 40) {
            base_cell = 32;
            inst = cell - 32 + 1;
         }
         if ((cell >= 16 && cell < 32) || cell >= 56)
            vtx = cell + VBS_CELLS;     /* the indexed vertex range */
         else
            vtx = base_cell;
         const uint8_t want[4] = { vbs_r(buf, base_cell), vbs_g(buf, base_cell),
                                   vbs_b(vtx), vbs_a(inst) };
         const uint8_t *got = t->rbmap + 4 * (y * VBS_W + x);
         if (memcmp(got, want, 4) != 0) {
            if (bad < 8)
               printf("vbstride: pixel %d,%d (cell %d): got %02x%02x%02x%02x "
                      "want %02x%02x%02x%02x\n", x, y, cell, got[0], got[1],
                      got[2], got[3], want[0], want[1], want[2], want[3]);
            bad++;
         }
      }
   }
   printf("vbstride: %d of %d pixels wrong\n", bad, VBS_W * VBS_W);
   /* Under a no-op shim nothing renders: the image only reports (the
    * repacked contents are checked by G4VK_DEBUG=checkrepack).
    */
   if (getenv("VFY_IGNORE_IMAGE") != NULL && atoi(getenv("VFY_IGNORE_IMAGE")))
      bad = 0;
   vkDestroyPipeline(c->dev, pipe, NULL);
   vkDestroyPipelineLayout(c->dev, pl, NULL);
   vkDestroyShaderModule(c->dev, vs, NULL);
   vkDestroyShaderModule(c->dev, fs, NULL);
   VkBuffer all[6] = { vb0, vb0b, vinst, vx, ib, indirect };
   for (int i = 0; i < 6; i++) {
      vkDestroyBuffer(c->dev, all[i], NULL);
      vkFreeMemory(c->dev, mem[i], NULL);
   }
   target_destroy(t);
   ctx_destroy(c);
   return bad ? 1 : 0;
}
int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IOLBF, 0);
   if (argc >= 4 && !strcmp(argv[1], "ksweep"))
      return test_ksweep(atoi(argv[2]), strtoul(argv[3], NULL, 0),
                         argc > 4 ? atoi(argv[4]) : 16384);
   if (argc == 14 && !strcmp(argv[1], "kone")) {
      struct cfg f = { atoi(argv[2]), 0, atoi(argv[3]), atoi(argv[4]),
                       atoi(argv[5]), atoi(argv[6]), atoi(argv[7]),
                       atoi(argv[8]), strtoul(argv[9], NULL, 0), atoi(argv[10]),
                       atoi(argv[11]), atoi(argv[12]), atoi(argv[13]) };
      f.grid = grid_for(f.N);
      struct ctx *c = ctx_create(false);
      struct target *t = target_create(c, TW, TW);
      int fails = run_cfg(t, &f);
      const char *dump = getenv("VFY_DUMP");
      if (dump) {
         FILE *fp = fopen(dump, "wb");
         fprintf(fp, "P6\n%d %d\n255\n", TW, TW);
         for (int i = 0; i < TW * TW; i++)
            fwrite(t->rbmap + 4 * i, 1, 3, fp);
         fclose(fp);
      }
      printf("kone: %s\n", fails ? "FAILED" : "ok");
      return fails;
   }
   if (argc == 5 && !strcmp(argv[1], "threads"))
      return test_threads(atoi(argv[2]), atoi(argv[3]),
                          strtoul(argv[4], NULL, 0));
   if (argc == 4 && !strcmp(argv[1], "multidev"))
      return test_multidev(atoi(argv[2]), strtoul(argv[3], NULL, 0));
   if (argc == 4 && !strcmp(argv[1], "heapfull"))
      return test_heapfull(atoi(argv[2]), strtoul(argv[3], NULL, 0));
   if (argc == 2 && !strcmp(argv[1], "depthfilter"))
      return test_depthfilter();
   if (argc == 2 && !strcmp(argv[1], "views"))
      return test_views();
   if (argc == 2 && !strcmp(argv[1], "samplers"))
      return test_samplers();
   if (argc == 2 && !strcmp(argv[1], "vbstride"))
      return test_vbstride();
   if (argc == 4 && !strcmp(argv[1], "pingpong"))
      return test_pingpong(atoi(argv[2]), atoi(argv[3]));
   if (argc >= 4 && !strcmp(argv[1], "wsi")) {
      static uint32_t sizes[32][2] = {
         { 300, 300 }, { 333, 217 }, { 641, 479 }, { 127, 93 }, { 1024, 700 },
         { 64, 64 }, { 1280, 800 }, { 511, 513 },
      };
      int n = 8;
      if (argc > 4) {
         n = 0;
         for (int i = 4; i < argc && n < 32; i++, n++)
            sscanf(argv[i], "%ux%u", &sizes[n][0], &sizes[n][1]);
      }
      return test_wsi(atoi(argv[2]), atoi(argv[3]), n,
                      (const uint32_t (*)[2])sizes);
   }
   fprintf(stderr, "usage: see the head of perfvfy.c\n");
   return 2;
}

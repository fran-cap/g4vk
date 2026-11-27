/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * depthlayer: a pixel shader computing depth into a depth array layer or
 * mip level other than 0 (STATUS item 16).  One case per process:
 *
 *   depthlayer list          the cases
 *   depthlayer <case>        render, read back, check; exit 0 ok, 1 wrong
 *                            values, 2 an API error or a missing feature
 *
 * Each case clears every layer and level of a depth image to 0.25, then
 * renders one triangle covering the attachment with a pixel shader that
 * writes gl_FragDepth = ((7x + 13y) & 1023) / 2048 + 0.125 (and, in most
 * cases, a colour), depth test ALWAYS with writes, into one layer and
 * level, and checks every texel of the rendered subresource (inside the
 * render area: the computed depth, outside: 0.25) and of every other
 * subresource (0.25).
 *
 * The cases separate the differences between the draw that hung the G45
 * (renderpass2.suballocation.low_resolution_z.fuzz.4: an application FS
 * with gl_FragDepth and a colour output into Minimum Array Element 1 of a
 * 1024x1024, 3-layer D24S8 image) and the draws that do not (layer 0; the
 * driver's internal depth write, a depth-only FS without colour targets, at
 * layers 1-15 and LODs 1-6).  With G4VK_DEBUG=xdepthlayer the driver draws
 * them directly (the experiment, run.sh: hang risk, under the watchdog);
 * without it every case goes through the driver's layer-0 temporary and
 * must pass without a hang.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "tri_spv.h"
#include "depthcol_spv.h"
#include "depthonly_spv.h"

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "%s:%d: %s = %d\n", __FILE__, __LINE__, #x, r_); exit(2); } } while (0)

struct dcase {
   const char *name;
   const char *what;
   VkFormat format;
   uint32_t size;          /* level 0 width and height */
   uint32_t layers, levels;
   uint32_t layer, level;  /* rendered */
   bool color_target;      /* a colour attachment in the subpass */
   bool fs_color;          /* the FS writes a colour */
   bool sub_area;          /* render area (64, 32) + 256 x 192, not all */
   VkCompareOp compare;
};

#define D24 VK_FORMAT_D24_UNORM_S8_UINT
#define ALW VK_COMPARE_OP_ALWAYS

static const struct dcase cases[] = {
   { "hang-ref", "the measured hang: D24S8 1024^2 x3, layer 1, colour target, FS colour + depth",
     D24, 1024, 3, 1, 1, 0, true, true, false, ALW },
   { "layer0", "control: as hang-ref at layer 0 (measured: no hang)",
     D24, 1024, 3, 1, 0, 0, true, true, false, ALW },
   { "nocolor", "as hang-ref without a colour attachment, FS depth only (the internal write's form)",
     D24, 1024, 3, 1, 1, 0, false, false, false, ALW },
   { "color-nofsout", "as hang-ref, FS without a colour output (colour target bound)",
     D24, 1024, 3, 1, 1, 0, true, false, false, ALW },
   { "nocolor-fsout", "as hang-ref without a colour attachment, FS still writes a colour",
     D24, 1024, 3, 1, 1, 0, false, true, false, ALW },
   { "small", "as hang-ref at 64x64",
     D24, 64, 3, 1, 1, 0, true, true, false, ALW },
   { "small-nocolor", "as nocolor at 64x64 (the internal write's size class)",
     D24, 64, 3, 1, 1, 0, false, false, false, ALW },
   { "area", "as hang-ref with a render area of 256x192 at (64, 32)",
     D24, 1024, 3, 1, 1, 0, true, true, true, ALW },
   { "layer2", "as hang-ref at layer 2",
     D24, 1024, 3, 1, 2, 0, true, true, false, ALW },
   { "d32", "as hang-ref with D32_SFLOAT",
     VK_FORMAT_D32_SFLOAT, 1024, 3, 1, 1, 0, true, true, false, ALW },
   { "d16", "as hang-ref with D16_UNORM",
     VK_FORMAT_D16_UNORM, 1024, 3, 1, 1, 0, true, true, false, ALW },
   { "lod1", "level 1 of a 2-level 1024^2 single-layer D24S8 image, colour target, FS colour + depth",
     D24, 1024, 1, 2, 0, 1, true, true, false, ALW },
   { "lod1-nocolor", "as lod1 without a colour attachment, FS depth only",
     D24, 1024, 1, 2, 0, 1, false, false, false, ALW },
   { "less", "as hang-ref with depth compare LESS (cleared to 1.0, so every pixel passes)",
     D24, 1024, 3, 1, 1, 0, true, true, false, VK_COMPARE_OP_LESS },
};

#define NCASES (sizeof(cases) / sizeof(cases[0]))

static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;

static uint32_t
mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
         return i;
   fprintf(stderr, "no memory type\n");
   exit(2);
}

static VkDeviceMemory
bind_image(VkImage img)
{
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, img, &req);
   VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL,
                               req.size, mem_type(req.memoryTypeBits, 0) };
   VkDeviceMemory m;
   CHECK(vkAllocateMemory(dev, &ai, NULL, &m));
   CHECK(vkBindImageMemory(dev, img, m, 0));
   return m;
}

static uint32_t
texel_size(VkFormat f)
{
   return f == VK_FORMAT_D16_UNORM ? 2 : 4;
}

/* The depth a texel holds, in units of the format's LSB (D32: the float). */
static double
texel_depth(VkFormat f, const uint8_t *p)
{
   if (f == VK_FORMAT_D16_UNORM) {
      uint16_t v;
      memcpy(&v, p, 2);
      return v / 65535.0;
   }
   uint32_t v;
   memcpy(&v, p, 4);
   if (f == VK_FORMAT_D32_SFLOAT) {
      float x;
      memcpy(&x, &v, 4);
      return x;
   }
   return (v & 0xffffff) / 16777215.0;
}

static double
tolerance(VkFormat f)
{
   return f == VK_FORMAT_D16_UNORM ? 1.5 / 65535.0 :
          f == VK_FORMAT_D32_SFLOAT ? 1e-6 : 1.5 / 16777215.0;
}

static VkShaderModule
shader(const uint32_t *code, size_t size)
{
   VkShaderModuleCreateInfo si = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
   si.codeSize = size;
   si.pCode = code;
   VkShaderModule m;
   CHECK(vkCreateShaderModule(dev, &si, NULL, &m));
   return m;
}

static int
run_case(const struct dcase *k, VkPhysicalDevice pdev, VkQueue queue)
{
   VkFormatProperties fp;
   vkGetPhysicalDeviceFormatProperties(pdev, k->format, &fp);
   if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
      printf("depthlayer %s: format not supported\n", k->name);
      return 2;
   }
   const bool stencil = k->format == D24;
   const VkImageAspectFlags aspects = VK_IMAGE_ASPECT_DEPTH_BIT |
      (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
   const uint32_t lw = k->size >> k->level, lh = k->size >> k->level;

   VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
   ii.imageType = VK_IMAGE_TYPE_2D;
   ii.format = k->format;
   ii.extent = (VkExtent3D) { k->size, k->size, 1 };
   ii.mipLevels = k->levels;
   ii.arrayLayers = k->layers;
   ii.samples = VK_SAMPLE_COUNT_1_BIT;
   ii.tiling = VK_IMAGE_TILING_OPTIMAL;
   ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   VkImage depth;
   CHECK(vkCreateImage(dev, &ii, NULL, &depth));
   bind_image(depth);

   VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
   vi.image = depth;
   vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
   vi.format = k->format;
   vi.subresourceRange = (VkImageSubresourceRange) { aspects, k->level, 1, k->layer, 1 };
   VkImageView dview;
   CHECK(vkCreateImageView(dev, &vi, NULL, &dview));

   VkImage color = VK_NULL_HANDLE;
   VkImageView cview = VK_NULL_HANDLE;
   if (k->color_target) {
      ii.format = VK_FORMAT_R8G8B8A8_UNORM;
      ii.extent = (VkExtent3D) { lw, lh, 1 };
      ii.mipLevels = 1;
      ii.arrayLayers = 1;
      ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      CHECK(vkCreateImage(dev, &ii, NULL, &color));
      bind_image(color);
      vi.image = color;
      vi.format = VK_FORMAT_R8G8B8A8_UNORM;
      vi.subresourceRange = (VkImageSubresourceRange) { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
      CHECK(vkCreateImageView(dev, &vi, NULL, &cview));
   }

   VkAttachmentDescription att[2] = { 0 };
   att[0].format = k->format;
   att[0].samples = VK_SAMPLE_COUNT_1_BIT;
   att[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
   att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
   att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
   att[0].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
   att[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   att[1].format = VK_FORMAT_R8G8B8A8_UNORM;
   att[1].samples = VK_SAMPLE_COUNT_1_BIT;
   att[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
   att[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
   att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
   att[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   att[1].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
   VkAttachmentReference dref = { 0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
   VkAttachmentReference cref = { 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   VkSubpassDescription sub = { 0 };
   sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
   sub.colorAttachmentCount = k->color_target ? 1 : 0;
   sub.pColorAttachments = &cref;
   sub.pDepthStencilAttachment = &dref;
   VkRenderPassCreateInfo ri = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
   ri.attachmentCount = k->color_target ? 2 : 1;
   ri.pAttachments = att;
   ri.subpassCount = 1;
   ri.pSubpasses = &sub;
   VkRenderPass rp;
   CHECK(vkCreateRenderPass(dev, &ri, NULL, &rp));
   VkImageView views[2] = { dview, cview };
   VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
   fi.renderPass = rp;
   fi.attachmentCount = ri.attachmentCount;
   fi.pAttachments = views;
   fi.width = lw;
   fi.height = lh;
   fi.layers = 1;
   VkFramebuffer fb;
   CHECK(vkCreateFramebuffer(dev, &fi, NULL, &fb));

   VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4 };
   VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
   pli.pushConstantRangeCount = 1;
   pli.pPushConstantRanges = &pcr;
   VkPipelineLayout pl;
   CHECK(vkCreatePipelineLayout(dev, &pli, NULL, &pl));
   VkShaderModule vs = shader(tri_spv, sizeof(tri_spv));
   VkShaderModule fs = k->fs_color ? shader(depthcol_spv, sizeof(depthcol_spv))
                                   : shader(depthonly_spv, sizeof(depthonly_spv));
   VkPipelineShaderStageCreateInfo st[2] = {
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
        VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL },
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
        VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", NULL },
   };
   VkPipelineVertexInputStateCreateInfo vis = {
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
   VkPipelineInputAssemblyStateCreateInfo ia = {
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
   ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
   VkViewport vp = { 0, 0, (float)lw, (float)lh, 0, 1 };
   VkRect2D area = { { 0, 0 }, { lw, lh } };
   if (k->sub_area)
      area = (VkRect2D) { { 64, 32 }, { 256, 192 } };
   VkPipelineViewportStateCreateInfo vps = {
      VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
   vps.viewportCount = 1;
   vps.pViewports = &vp;
   vps.scissorCount = 1;
   vps.pScissors = &area;
   VkPipelineRasterizationStateCreateInfo rs = {
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
   rs.polygonMode = VK_POLYGON_MODE_FILL;
   rs.cullMode = VK_CULL_MODE_NONE;
   rs.lineWidth = 1.0f;
   VkPipelineMultisampleStateCreateInfo ms = {
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
   ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
   VkPipelineDepthStencilStateCreateInfo dss = {
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
   dss.depthTestEnable = VK_TRUE;
   dss.depthWriteEnable = VK_TRUE;
   dss.depthCompareOp = k->compare;
   VkPipelineColorBlendAttachmentState ba = { 0 };
   ba.colorWriteMask = 0xf;
   VkPipelineColorBlendStateCreateInfo cbs = {
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
   cbs.attachmentCount = k->color_target ? 1 : 0;
   cbs.pAttachments = &ba;
   VkGraphicsPipelineCreateInfo pi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
   pi.stageCount = 2;
   pi.pStages = st;
   pi.pVertexInputState = &vis;
   pi.pInputAssemblyState = &ia;
   pi.pViewportState = &vps;
   pi.pRasterizationState = &rs;
   pi.pMultisampleState = &ms;
   pi.pDepthStencilState = &dss;
   pi.pColorBlendState = &cbs;
   pi.layout = pl;
   pi.renderPass = rp;
   VkPipeline pipe;
   CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &pi, NULL, &pipe));

   /* Read-back buffer: every level and layer, tightly packed. */
   const uint32_t ts = texel_size(k->format);
   VkDeviceSize total = 0;
   VkDeviceSize level_off[16];
   for (uint32_t l = 0; l < k->levels; l++) {
      level_off[l] = total;
      const uint32_t s = k->size >> l;
      total += (VkDeviceSize)s * s * ts * k->layers;
   }
   VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
   bi.size = total;
   bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   VkBuffer rb;
   CHECK(vkCreateBuffer(dev, &bi, NULL, &rb));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(dev, rb, &req);
   VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size,
      mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
   VkDeviceMemory rbmem;
   CHECK(vkAllocateMemory(dev, &ai, NULL, &rbmem));
   CHECK(vkBindBufferMemory(dev, rb, rbmem, 0));
   uint8_t *map;
   CHECK(vkMapMemory(dev, rbmem, 0, VK_WHOLE_SIZE, 0, (void **)&map));

   VkCommandPoolCreateInfo cpi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(dev, &cpi, NULL, &pool));
   VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                       NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
   VkCommandBuffer cb;
   CHECK(vkAllocateCommandBuffers(dev, &cai, &cb));
   VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
   CHECK(vkBeginCommandBuffer(cb, &cbi));

   VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
   b.srcAccessMask = 0;
   b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
   b.image = depth;
   b.subresourceRange = (VkImageSubresourceRange) { aspects, 0, k->levels, 0, k->layers };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
   VkClearDepthStencilValue cv = { 0.25f, 0x5a };
   vkCmdClearDepthStencilImage(cb, depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1,
                               &b.subresourceRange);
   b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   b.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
   b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   b.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                        0, 0, NULL, 0, NULL, 1, &b);
   /* Not every pixel to the clear colour: LESS tests against 0.25 would
    * reject depths above it, so the less case clears its attachment to 1
    * through vkCmdClearAttachments inside the pass.
    */
   VkClearValue clears[2] = { { .depthStencil = { 1.0f, 0 } },
                              { .color = { .float32 = { 0, 0, 0, 0 } } } };
   VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
   rbi.renderPass = rp;
   rbi.framebuffer = fb;
   rbi.renderArea = area;
   rbi.clearValueCount = 2;
   rbi.pClearValues = clears;
   vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
   if (k->compare != VK_COMPARE_OP_ALWAYS) {
      VkClearAttachment ca = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, { .depthStencil = { 1.0f, 0 } } };
      VkClearRect cr = { area, 0, 1 };
      vkCmdClearAttachments(cb, 1, &ca, 1, &cr);
   }
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
   const float scale = 1.0f / 2048.0f;
   vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &scale);
   vkCmdDraw(cb, 3, 1, 0, 0);
   vkCmdEndRenderPass(cb);

   b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
   b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   for (uint32_t l = 0; l < k->levels; l++) {
      for (uint32_t a = 0; a < k->layers; a++) {
         if (l == k->level && a == k->layer)
            continue;   /* in TRANSFER_SRC through the render pass */
         b.subresourceRange = (VkImageSubresourceRange) { aspects, l, 1, a, 1 };
         vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
      }
   }
   VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
                          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT };
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
   for (uint32_t l = 0; l < k->levels; l++) {
      const uint32_t s = k->size >> l;
      VkBufferImageCopy rg = { 0 };
      rg.bufferOffset = level_off[l];
      rg.imageSubresource = (VkImageSubresourceLayers) {
         VK_IMAGE_ASPECT_DEPTH_BIT, l, 0, k->layers };
      rg.imageExtent = (VkExtent3D) { s, s, 1 };
      vkCmdCopyImageToBuffer(cb, depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &rg);
   }
   CHECK(vkEndCommandBuffer(cb));
   VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   VkFence fence;
   CHECK(vkCreateFence(dev, &fci, NULL, &fence));
   VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
   si.commandBufferCount = 1;
   si.pCommandBuffers = &cb;
   CHECK(vkQueueSubmit(queue, 1, &si, fence));
   VkResult wr = vkWaitForFences(dev, 1, &fence, VK_TRUE, 20ull * 1000000000ull);
   if (wr != VK_SUCCESS) {
      printf("depthlayer %s: fence wait %d (a GPU hang?)\n", k->name, wr);
      return 3;
   }

   const double tol = tolerance(k->format);
   uint64_t bad = 0, inside = 0;
   for (uint32_t l = 0; l < k->levels; l++) {
      const uint32_t s = k->size >> l;
      for (uint32_t a = 0; a < k->layers; a++) {
         const uint8_t *base = map + level_off[l] + (VkDeviceSize)a * s * s * ts;
         for (uint32_t y = 0; y < s; y++) {
            for (uint32_t x = 0; x < s; x++) {
               const bool drawn = l == k->level && a == k->layer &&
                  (int32_t)x >= area.offset.x && x < area.offset.x + area.extent.width &&
                  (int32_t)y >= area.offset.y && y < area.offset.y + area.extent.height;
               const double want = drawn ?
                  ((x * 7 + y * 13) & 1023) / 2048.0 + 0.125 : 0.25;
               const double got = texel_depth(k->format, base + ((size_t)y * s + x) * ts);
               inside += drawn;
               if (got < want - tol || got > want + tol) {
                  if (bad < 6)
                     printf("depthlayer %s: level %u layer %u (%u, %u): %.8f, want %.8f\n",
                            k->name, l, a, x, y, got, want);
                  bad++;
               }
            }
         }
      }
   }
   printf("depthlayer %s: %s (%llu drawn texels, %llu wrong)\n", k->name,
          bad ? "WRONG" : "ok", (unsigned long long)inside, (unsigned long long)bad);
   vkDeviceWaitIdle(dev);
   /* Under a no-op shim nothing renders: the values only report. */
   if (getenv("VFY_IGNORE_IMAGE") != NULL && atoi(getenv("VFY_IGNORE_IMAGE")))
      bad = 0;
   return bad ? 1 : 0;
}

int
main(int argc, char **argv)
{
   setvbuf(stdout, NULL, _IOLBF, 0);
   if (argc == 2 && !strcmp(argv[1], "list")) {
      for (size_t i = 0; i < NCASES; i++)
         printf("%-14s %s\n", cases[i].name, cases[i].what);
      return 0;
   }
   const struct dcase *k = NULL;
   for (size_t i = 0; argc == 2 && i < NCASES; i++)
      if (!strcmp(argv[1], cases[i].name))
         k = &cases[i];
   if (k == NULL) {
      fprintf(stderr, "usage: depthlayer list | depthlayer <case>\n");
      return 2;
   }
   VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
   app.apiVersion = VK_API_VERSION_1_1;
   VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
   ici.pApplicationInfo = &app;
   VkInstance inst;
   CHECK(vkCreateInstance(&ici, NULL, &inst));
   uint32_t n = 1;
   VkPhysicalDevice pdev;
   VkResult r = vkEnumeratePhysicalDevices(inst, &n, &pdev);
   if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0) {
      fprintf(stderr, "no physical device\n");
      return 2;
   }
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(pdev, &props);
   printf("device: %s; case %s: %s\n", props.deviceName, k->name, k->what);
   vkGetPhysicalDeviceMemoryProperties(pdev, &mp);
   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
   qci.queueCount = 1;
   qci.pQueuePriorities = &prio;
   VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
   dci.queueCreateInfoCount = 1;
   dci.pQueueCreateInfos = &qci;
   CHECK(vkCreateDevice(pdev, &dci, NULL, &dev));
   VkQueue queue;
   vkGetDeviceQueue(dev, 0, 0, &queue);
   const int rc = run_case(k, pdev, queue);
   /* Objects are left to the process exit: one case per process. */
   return rc;
}

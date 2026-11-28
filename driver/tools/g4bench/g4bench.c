/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 */

/* g4bench: off-screen Vulkan micro-benchmarks for the g4vk performance
 * work, the fixed hand benchmark every package reports against (run with
 * G4VK_PERF=1 for the driver counters).  No window system: every frame is
 * recorded, submitted and waited for (fence), so record / submit / wait
 * times separate cleanly.  Build: build.sh (system gcc, Vulkan headers and
 * loader); shaders/ holds the GLSL of the SPIR-V arrays in *.h.
 *
 *   g4bench draws <N> <variant> [frames]
 *        N small triangles per frame into a 256x256 target.  Variants:
 *        same     no state change between draws
 *        pc       vkCmdPushConstants before every draw
 *        ubo      alternate two descriptor sets (flat shader)
 *        vb       alternate two vertex buffers
 *        pipe     alternate two pipelines (opaque / blended)
 *        texsame  textured pipeline, no state change
 *        tex      textured pipeline, alternate two descriptor sets
 *        all      pipeline + set + push constants + vertex buffer per draw
 *        one      a single vkCmdDraw of all N triangles (GPU yardstick)
 *        rebind   textured pipeline, the same set bound again before
 *                 every draw
 *        G4B_SETS=<K> (2 to 16, default 2): ubo, tex and all cycle through
 *        K descriptor sets, each with its own uniform buffer and texture
 *        (sets 0 and 1 as with K = 2).
 *   g4bench fill <W> <H> <layers> flat|tex|tex4|blur [frames] [uvscale]
 *        <layers> blended full-target triangles; tex samples one 1024x1024
 *        mipmapped trilinear texture, tex4 four of them; blur is vkmark's
 *        effect2d blur (15 lookups of that texture, steps of one target
 *        pixel from the UBO, not blended).
 *   g4bench geom <N> <case> [frames]
 *        One draw of N small triangles per frame (the geometry cost, as
 *        draws one), the VS/FS varying interface or the index use varied:
 *        ubo      b.vert + flat.frag (= draws one): a UBO colour, a texture
 *                 coordinate the FS does not read
 *        pc       gpc.vert + flat.frag: position and colour from push
 *                 constants only (the GL comparison program, gldraws.c)
 *        var8x1   g8.vert (eight interpolated vec4) + an FS reading one
 *        var8x8   the same VS + an FS reading all eight
 *        list     N/2 quads of six vertices each (non-indexed)
 *        indexed  the same quads indexed, rows sharing vertices
 *        offscreen  ubo with every triangle outside the viewport (VS and
 *                 clip test only)
 *        phong    the vkmark shading=phong shaders (shaders/phong.*): a VS
 *                 with twelve constant-offset UBO vec4 loads, an FS with
 *                 one and a pow
 *        vue6     g16c.vert (sixteen vec4 outputs and eight clip
 *                 distances, one clipping) + an FS reading all sixteen:
 *                 a 6-unit VUE
 *        vue6line the same with polygon mode LINE (adds the edge flag)
 *        vue5     g15c.vert (fifteen outputs, eight clip distances): 20
 *                 slots, the largest VUE of 5 units
 *        Compare with G4VK_DEBUG=nourbopt, novarylink, novaryflat,
 *        noubopush.
 *   g4bench mix <N> [frames]
 *        Big draws with a pushable UBO between many small draws with a UBO
 *        each: per frame the phong draw of all N triangles, N/2 flat
 *        one-triangle draws cycling through G4B_SETS sets (default 16 here),
 *        the phong draw again and the other N/2.  For g4vk's adaptive UBO
 *        push (the big draws push, the small ones pull); compare with
 *        G4VK_DEBUG=noubopushadapt and noubopush.
 *   g4bench compute <N> ssbo|img|imgrw [frames] [size]
 *        N dispatches per submit.  ssbo: <size> uints (default 4096) updated
 *        in place; img: imageStore to a <size>x<size> rgba8 image (default
 *        256); imgrw: imageLoad + imageStore.
 *   g4bench toggle <class>|all|progs|samplers|ubos [frames]
 *        The draw state cache test: 256 draws in one command buffer and
 *        render pass, one per 16x16 cell of a 256x256 target (the cell is
 *        selected by firstVertex / vertexOffset, so nothing else changes),
 *        toggling one state class between draws with a visible effect per
 *        value.  <class> fills all 16 rows with that class, "all" gives
 *        each class one row (each row starts from the same base state).
 *        Classes: viewport scissor blendconst bias pc vb ib desc pipe
 *        stencil cull clear indirect descalt descupd redund stencilmask
 *        pcpart placed pipedyn.  Run with G4B_DUMP, again with G4VK_DEBUG=nodirty and
 *        nostatecache (run-toggle.sh) or nobindcache (run-bindcache.sh),
 *        and compare the images: any difference is a missed invalidation,
 *        a missed dirty bit (or a stale compare) in the driver.  redund
 *        sets the whole base state again before every draw (nothing
 *        changes) plus one change in turn; stencilmask cycles a dynamic
 *        stencil compare mask; pcpart updates parts of the push constants,
 *        one of them with the bytes in force; placed submits (and waits
 *        for) a separate command buffer with the base pipeline and state
 *        before the second draw of every row, so that the kernel objects
 *        the recording already refers to get their first placement (a new
 *        presumed offset) between two draws that change nothing, as another
 *        thread's submission would.  descalt cycles a
 *        textured pipeline through four sets, the
 *        last with the same contents as the first; descupd rewrites the
 *        texture of one set with vkUpdateDescriptorSets every other draw
 *        and binds it again.  That update is outside valid usage (a set
 *        bound in a recording command buffer must not be updated; the
 *        command buffer becomes invalid), and a driver that reads
 *        descriptors at execution shows the last update everywhere: the
 *        class only compares g4vk with itself, which reads them when the
 *        draw is recorded.
 *        Sampler classes ("samplers" gives each one row), for the sharing
 *        of sampler arrays by contents: sampswap (one texture, samplers
 *        that differ in the LOD range, and one with the contents of the
 *        first as another object), sampborder (clamp to border with a
 *        white and a black border colour, nothing else differing; clamp
 *        to edge), sampcount (one and four samplers of the same set),
 *        sampimm (immutable samplers in three set layouts, then the same
 *        sampler from a set), sampsep (a combined image sampler, then
 *        separate sampled images and samplers).  descalt already covers
 *        the same sampler with different textures.
 *        Program classes ("progs" gives each one row): between two
 *        consecutive draws one input of the program signature changes
 *        (genX_draw_programs.c), so that a signature missing it reuses
 *        the wrong programs.  stenciltest (test, write mask), depthtest
 *        (test, writes), biasline (bias factors and viewport of unfilled
 *        triangles), polymode, cullfb (FRONT_AND_BACK), cullline (cull
 *        mode and front face, unfilled), flipline (negative viewport
 *        height, unfilled), samplemask (sample mask 0, alpha to
 *        coverage), stats (occlusion query active), prim (triangles,
 *        lines, points), fsswap and vsswap (shaders the descriptor words
 *        do not tell apart), subpass (render target unused, depth and
 *        stencil aspects, 4 samples, depth format, one subpass per draw),
 *        blitswz (blits from a swizzled and an unswizzled source between
 *        application draws), statskill (occlusion query around a
 *        depth-tested draw whose FS kills: alpha to coverage), rtunused
 *        (two colour attachments, the second UNUSED in every other
 *        subpass, an FS writing both), msmask (1x and 4x subpasses with
 *        the same FS and sample mask 0x5), fslink (one VS, FSs that read
 *        different varyings: VS variants with and without an output, and
 *        a draw-uniform input read flat or not).  "progs" has more rows than the
 *        target: the last draws over row 0.  Compare with
 *        G4VK_DEBUG=nostatecache,noprogcache.
 *        UBO classes ("ubos" gives each one row), for the ordering of the
 *        UBO range push of g4vk (genX_draw.c "UBO range push"): b.vert
 *        reads its colour from a dynamic uniform buffer written in another
 *        way before (and, black, after) the draws.  uboupd
 *        (vkCmdUpdateBuffer between every two draws), ubocopy
 *        (vkCmdCopyBuffer before the pass, a black copy after it), ubomap
 *        (the colours written through the map after the draws are
 *        recorded, before the submission), ubodyn (one buffer at several
 *        dynamic offsets), ubocomp (a dispatch writes the slots through a
 *        storage buffer over the same memory before the draws), ubolate
 *        (that storage buffer bound to the memory in the middle of the
 *        recording), ubosec (draws in secondary command buffers, written
 *        through the map after they are recorded).  Compare with
 *        G4VK_DEBUG=noubopush and with another driver.
 *
 *   g4bench uboedge <N>
 *        Not a benchmark: N (1-8) page-sized buffers whose UBO/SSBO ranges
 *        end at the end of their buffer object, read in the VS and FS at
 *        dynamic, unaligned and out-of-range offsets (shaders/edge.*), each
 *        created next to three allocations filled with 0xa5a5a5a5 by the
 *        same command buffer.  Prints whether every value is the buffer's
 *        own (in range), zero or the buffer's (out of range), or a pattern
 *        value (a read past the buffer object).  G4B_CHECK=1 makes that the
 *        exit status (0 pass, 1 pattern, 3 other wrong values); without it
 *        the exit status is 0 (for the validator's shim, which executes
 *        nothing).
 *
 * Output per run: ms per frame (record, submit, wait), CPU time per frame,
 * the cost per draw / dispatch / Mpixel and the rate per second, and a
 * checksum of the final frame.
 *
 * Environment: G4B_WARMUP (frames before timing, default 5); G4B_LINEAR_RT=1
 * (render target with linear tiling); G4B_DEPTH=1 (draws, fill, geom: a
 * D24S8 attachment cleared by the load op, never tested; 2: X8_D24 depth
 * only); G4B_DUMP=<file> writes the final
 * frame of draws and fill as a binary PPM (P6, alpha dropped) for image
 * comparison between drivers or builds.  G4B_RESUBMIT=1 records the command
 * buffer once and submits it again every frame (the record time is then
 * zero after warm-up); G4B_RESUBMIT=2 records it once with
 * SIMULTANEOUS_USE and submits every frame without waiting, waiting only
 * after the last (the per-frame split is then meaningless).
 * Exit 0 = ran, 2 = API error.
 */
#define _GNU_SOURCE
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>
#include <vulkan/vulkan.h>

#include "vs.h"
#include "fs_flat.h"
#include "fs_tex.h"
#include "fs_tex4.h"
#include "fs_blur.h"
#include "fs_texsep.h"
#include "fs_flat2.h"
#include "fs_mrt2.h"
#include "vs2.h"
#include "vs_ps.h"
#include "cs_ssbo.h"
#include "cs_img.h"
#include "cs_imgrw.h"
#include "cs_ubow.h"
#include "vs_phong.h"
#include "fs_phong.h"
#include "vs_edge.h"
#include "fs_edge.h"
#include "vs_gpc.h"
#include "vs_g8.h"
#include "fs_g8x1.h"
#include "fs_g8x8.h"
#include "vs_g16c.h"
#include "fs_g16.h"
#include "vs_g15c.h"
#include "fs_g15.h"
#include "fs_uvcol.h"

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "%s:%d: %s = %d\n", __FILE__, __LINE__, #x, r_); exit(2); } } while (0)

static VkInstance inst;
static VkPhysicalDevice pdev;
static VkDevice dev;
static VkQueue queue;
static VkCommandPool pool;
static VkPhysicalDeviceMemoryProperties memprops;
static VkPhysicalDeviceFeatures enabled_features;
/* Extra usage of the gfx colour target (toggle: blits into it). */
static VkImageUsageFlags rt_extra_usage;

static double
now(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static uint32_t
mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
      if ((bits & (1u << i)) &&
          (memprops.memoryTypes[i].propertyFlags & want) == want)
         return i;
   fprintf(stderr, "no memory type\n");
   exit(2);
}

static void
init(void)
{
   VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
   app.apiVersion = VK_API_VERSION_1_1;
   VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
   ici.pApplicationInfo = &app;
   CHECK(vkCreateInstance(&ici, NULL, &inst));
   uint32_t n = 1;
   VkResult r = vkEnumeratePhysicalDevices(inst, &n, &pdev);
   if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0) {
      fprintf(stderr, "no physical device\n");
      exit(2);
   }
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(pdev, &props);
   printf("device: %s\n", props.deviceName);
   vkGetPhysicalDeviceMemoryProperties(pdev, &memprops);
   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
   qci.queueFamilyIndex = 0;
   qci.queueCount = 1;
   qci.pQueuePriorities = &prio;
   /* depthBiasClamp for the toggle test, when the device has it. */
   VkPhysicalDeviceFeatures have;
   vkGetPhysicalDeviceFeatures(pdev, &have);
   enabled_features.depthBiasClamp = have.depthBiasClamp;
   /* Polygon modes LINE and POINT for the toggle program classes. */
   enabled_features.fillModeNonSolid = have.fillModeNonSolid;
   /* gl_ClipDistance for geom vue6. */
   enabled_features.shaderClipDistance = have.shaderClipDistance;
   VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
   dci.queueCreateInfoCount = 1;
   dci.pQueueCreateInfos = &qci;
   dci.pEnabledFeatures = &enabled_features;
   CHECK(vkCreateDevice(pdev, &dci, NULL, &dev));
   vkGetDeviceQueue(dev, 0, 0, &queue);
   VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
   pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
   CHECK(vkCreateCommandPool(dev, &pci, NULL, &pool));
}

static VkImage
make_image(VkFormat fmt, uint32_t w, uint32_t h, uint32_t levels,
           VkImageUsageFlags usage)
{
   VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
   ii.imageType = VK_IMAGE_TYPE_2D;
   ii.format = fmt;
   ii.extent = (VkExtent3D) { w, h, 1 };
   ii.mipLevels = levels;
   ii.arrayLayers = 1;
   ii.samples = VK_SAMPLE_COUNT_1_BIT;
   ii.tiling = VK_IMAGE_TILING_OPTIMAL;
   ii.usage = usage;
   ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   /* G4B_LINEAR_RT=1: colour attachments with linear tiling, as swapchain
    * images are on g4vk.
    */
   if ((usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && getenv("G4B_LINEAR_RT"))
      ii.tiling = VK_IMAGE_TILING_LINEAR;
   VkImage img;
   CHECK(vkCreateImage(dev, &ii, NULL, &img));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, img, &req);
   VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL,
                               req.size, mem_type(req.memoryTypeBits, 0) };
   VkDeviceMemory m;
   CHECK(vkAllocateMemory(dev, &ai, NULL, &m));
   CHECK(vkBindImageMemory(dev, img, m, 0));
   return img;
}

static VkImageView
make_view(VkImage img, VkFormat fmt, uint32_t levels)
{
   VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
   vi.image = img;
   vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
   vi.format = fmt;
   vi.subresourceRange = (VkImageSubresourceRange) {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1 };
   VkImageView v;
   CHECK(vkCreateImageView(dev, &vi, NULL, &v));
   return v;
}

static VkBuffer
host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, void **map)
{
   VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
   bi.size = size;
   bi.usage = usage;
   VkBuffer b;
   CHECK(vkCreateBuffer(dev, &bi, NULL, &b));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(dev, b, &req);
   VkMemoryAllocateInfo ai = {
      VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size,
      mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
   VkDeviceMemory m;
   CHECK(vkAllocateMemory(dev, &ai, NULL, &m));
   CHECK(vkBindBufferMemory(dev, b, m, 0));
   CHECK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, map));
   return b;
}

static VkCommandBuffer
cmd_alloc(void)
{
   VkCommandBufferAllocateInfo ai = {
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
      VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
   VkCommandBuffer cmd;
   CHECK(vkAllocateCommandBuffers(dev, &ai, &cmd));
   return cmd;
}

static VkCommandBuffer
cmd_begin(void)
{
   VkCommandBuffer cmd = cmd_alloc();
   VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
   CHECK(vkBeginCommandBuffer(cmd, &bi));
   return cmd;
}

static void
cmd_run(VkCommandBuffer cmd)
{
   CHECK(vkEndCommandBuffer(cmd));
   VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
   si.commandBufferCount = 1;
   si.pCommandBuffers = &cmd;
   CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
   CHECK(vkQueueWaitIdle(queue));
   vkFreeCommandBuffers(dev, pool, 1, &cmd);
}

static void
barrier(VkCommandBuffer cmd, VkImage img, uint32_t levels,
        VkImageLayout from, VkImageLayout to)
{
   VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
   b.srcAccessMask = 0x1ffff;
   b.dstAccessMask = 0x1ffff;
   b.oldLayout = from;
   b.newLayout = to;
   b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
   b.image = img;
   b.subresourceRange = (VkImageSubresourceRange) {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1 };
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                        NULL, 1, &b);
}

/* A size x size RGBA8 texture with a full mip chain; every level gets its
 * own pattern (seeded) so that sampling really reads texels.
 */
static VkImageView
make_texture(uint32_t size, uint32_t seed)
{
   /* G4B_TEXSRGB=1: an sRGB texture (vkmark's effect2d texture is
    * R8G8B8A8_SRGB); G4B_NEAREST=1: one level (vkmark's sampler, below).
    */
   const VkFormat tfmt = getenv("G4B_TEXSRGB") ? VK_FORMAT_R8G8B8A8_SRGB
                                               : VK_FORMAT_R8G8B8A8_UNORM;
   uint32_t levels = 0;
   for (uint32_t s = size; s; s >>= 1)
      levels++;
   if (getenv("G4B_NEAREST"))
      levels = 1;
   VkImage img = make_image(tfmt, size, size, levels,
                            VK_IMAGE_USAGE_SAMPLED_BIT |
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   void *map;
   VkBuffer buf = host_buffer((size_t)size * size * 4,
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &map);
   uint8_t *tmp = malloc((size_t)size * size * 4);
   for (uint32_t l = 0; l < levels; l++) {
      const uint32_t s = size >> l;
      uint32_t x = seed * 2654435761u + l;
      for (uint32_t j = 0; j < s; j++) {
         for (uint32_t i = 0; i < s; i++) {
            uint8_t *p = tmp + ((size_t)j * s + i) * 4;
            x = x * 1664525u + 1013904223u;
            const uint8_t chk = ((i >> 3) ^ (j >> 3)) & 1 ? 200 : 60;
            p[0] = chk + ((x >> 24) & 31);
            p[1] = (uint8_t)(i * 255 / s);
            p[2] = (uint8_t)(j * 255 / s) ^ (uint8_t)(seed * 40);
            p[3] = 255;
         }
      }
      memcpy(map, tmp, (size_t)s * s * 4);
      VkCommandBuffer cmd = cmd_begin();
      if (l == 0)
         barrier(cmd, img, levels, VK_IMAGE_LAYOUT_UNDEFINED,
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      VkBufferImageCopy reg = { 0 };
      reg.imageSubresource = (VkImageSubresourceLayers) {
         VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1 };
      reg.imageExtent = (VkExtent3D) { s, s, 1 };
      vkCmdCopyBufferToImage(cmd, buf, img,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
      if (l == levels - 1)
         barrier(cmd, img, levels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      cmd_run(cmd);
   }
   free(tmp);
   return make_view(img, tfmt, levels);
}

static VkShaderModule
module(const uint32_t *code, size_t size)
{
   VkShaderModuleCreateInfo smi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
   smi.codeSize = size;
   smi.pCode = code;
   VkShaderModule m;
   CHECK(vkCreateShaderModule(dev, &smi, NULL, &m));
   return m;
}

/* ------------------------------------------------------------------ */
/* Frame loop                                                          */

typedef void (*record_fn)(VkCommandBuffer cmd, void *ctx);

static void
run_frames(const char *label, int frames, record_fn rec, void *ctx,
           double units, const char *unit)
{
   const char *w = getenv("G4B_WARMUP");
   const int warmup = w ? atoi(w) : 5;
   const char *rs = getenv("G4B_RESUBMIT");
   const int resubmit = rs ? atoi(rs) : 0;
   VkCommandBuffer cmd = cmd_alloc();
   VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   VkFence fence;
   CHECK(vkCreateFence(dev, &fci, NULL, &fence));
   double t_rec = 0, t_sub = 0, t_wait = 0, t_min = 1e9;
   struct rusage ru0, ru1;
   double wall0 = 0;
   for (int f = -warmup; f < frames; f++) {
      if (f == 0) {
         getrusage(RUSAGE_SELF, &ru0);
         wall0 = now();
      }
      const double t0 = now();
      if (resubmit == 0 || f == -warmup) {
         VkCommandBufferBeginInfo bi = {
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
         bi.flags = resubmit == 0 ? VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
                  : resubmit == 2 ? VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT
                                  : 0;
         CHECK(vkBeginCommandBuffer(cmd, &bi));
         rec(cmd, ctx);
         CHECK(vkEndCommandBuffer(cmd));
      }
      const double t1 = now();
      VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
      si.commandBufferCount = 1;
      si.pCommandBuffers = &cmd;
      const bool wait = resubmit != 2 || f == frames - 1;
      CHECK(vkQueueSubmit(queue, 1, &si, wait ? fence : VK_NULL_HANDLE));
      const double t2 = now();
      if (wait) {
         CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
         CHECK(vkResetFences(dev, 1, &fence));
      }
      const double t3 = now();
      if (f >= 0) {
         t_rec += t1 - t0;
         t_sub += t2 - t1;
         t_wait += t3 - t2;
         if (t3 - t0 < t_min)
            t_min = t3 - t0;
      }
   }
   const double wall = now() - wall0;
   getrusage(RUSAGE_SELF, &ru1);
   const double user = (ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec) +
                       (ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec) * 1e-6;
   const double sys = (ru1.ru_stime.tv_sec - ru0.ru_stime.tv_sec) +
                      (ru1.ru_stime.tv_usec - ru0.ru_stime.tv_usec) * 1e-6;
   const double k = 1000.0 / frames;
   printf("%s: %d frames, %.3f ms/frame (record %.3f, submit %.3f, wait %.3f), "
          "min %.3f ms, %.1f fps\n", label, frames, wall * k, t_rec * k,
          t_sub * k, t_wait * k, t_min * 1000.0, frames / wall);
   printf("%s: cpu per frame: user %.3f ms, sys %.3f ms, idle %.3f ms\n",
          label, user * k, sys * k, (wall - user - sys) * k);
   if (units > 0)
      printf("%s: per %s: total %.2f us (record %.2f, submit %.2f, wait %.2f; "
             "user %.2f, sys %.2f)\n", label, unit,
             wall * 1e6 / frames / units, t_rec * 1e6 / frames / units,
             t_sub * 1e6 / frames / units, t_wait * 1e6 / frames / units,
             user * 1e6 / frames / units, sys * 1e6 / frames / units);
   if (units > 0)
      printf("%s: %.1f %s/s\n", label, units * frames / wall, unit);
   fflush(stdout);
   vkDestroyFence(dev, fence, NULL);
}

/* ------------------------------------------------------------------ */
/* Graphics                                                            */

#define G4B_MAX_SETS 16

struct gfx {
   uint32_t w, h;
   int depth;                    /* G4B_DEPTH */
   VkImage rt;
   VkRenderPass rp;
   VkFramebuffer fb;
   VkPipelineLayout layout;
   VkPipeline flat, flat_blend, tex, tex_blend, tex4_blend, blur;
   VkDescriptorSetLayout dsl;
   /* G4B_SETS of them (2 to G4B_MAX_SETS). */
   uint32_t nsets;
   VkDescriptorSet sets[G4B_MAX_SETS];
   VkBuffer vb[2], big;
   float *ubo[G4B_MAX_SETS];
   /* workload */
   uint32_t n;
   int variant;
   VkPipeline fill_pipe;
};

enum { V_SAME, V_PC, V_UBO, V_VB, V_PIPE, V_TEXSAME, V_TEX, V_ALL, V_ONE,
       V_REBIND, V_COUNT };
static const char *const variant_names[V_COUNT] = {
   "same", "pc", "ubo", "vb", "pipe", "texsame", "tex", "all", "one",
   "rebind" };

struct vertex { float x, y, u, v; };

/* Polygon mode of the next make_pipeline (geom vue6line). */
static VkPolygonMode make_pipeline_polygon = VK_POLYGON_MODE_FILL;

static VkPipeline
make_pipeline(struct gfx *g, VkShaderModule vsm, VkShaderModule fsm, int blend)
{
   VkPipelineShaderStageCreateInfo stages[2] = {
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
   };
   stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
   stages[0].module = vsm;
   stages[0].pName = "main";
   stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
   stages[1].module = fsm;
   stages[1].pName = "main";
   const VkVertexInputBindingDescription vbind = {
      0, sizeof(struct vertex), VK_VERTEX_INPUT_RATE_VERTEX };
   const VkVertexInputAttributeDescription vattr[2] = {
      { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 },
      { 1, 0, VK_FORMAT_R32G32_SFLOAT, 8 },
   };
   VkPipelineVertexInputStateCreateInfo vin = {
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
   vin.vertexBindingDescriptionCount = 1;
   vin.pVertexBindingDescriptions = &vbind;
   vin.vertexAttributeDescriptionCount = 2;
   vin.pVertexAttributeDescriptions = vattr;
   VkPipelineInputAssemblyStateCreateInfo ia = {
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
   ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
   const VkViewport vp = { 0, 0, g->w, g->h, 0.0f, 1.0f };
   const VkRect2D sc = { { 0, 0 }, { g->w, g->h } };
   VkPipelineViewportStateCreateInfo vps = {
      VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
   vps.viewportCount = 1;
   vps.pViewports = &vp;
   vps.scissorCount = 1;
   vps.pScissors = &sc;
   VkPipelineRasterizationStateCreateInfo rs = {
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
   rs.polygonMode = make_pipeline_polygon;
   rs.cullMode = VK_CULL_MODE_NONE;
   rs.lineWidth = 1.0f;
   VkPipelineMultisampleStateCreateInfo ms = {
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
   ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
   VkPipelineColorBlendAttachmentState cba = { 0 };
   cba.colorWriteMask = 0xf;
   if (blend) {
      cba.blendEnable = VK_TRUE;
      cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
      cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      cba.colorBlendOp = VK_BLEND_OP_ADD;
      cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
      cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      cba.alphaBlendOp = VK_BLEND_OP_ADD;
   }
   VkPipelineColorBlendStateCreateInfo cb = {
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
   cb.attachmentCount = 1;
   cb.pAttachments = &cba;
   /* No depth test (G4B_DEPTH only adds a cleared depth attachment). */
   const VkPipelineDepthStencilStateCreateInfo dss = {
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
   VkGraphicsPipelineCreateInfo gp = {
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
   gp.stageCount = 2;
   gp.pStages = stages;
   gp.pVertexInputState = &vin;
   gp.pDepthStencilState = &dss;
   gp.pInputAssemblyState = &ia;
   gp.pViewportState = &vps;
   gp.pRasterizationState = &rs;
   gp.pMultisampleState = &ms;
   gp.pColorBlendState = &cb;
   gp.layout = g->layout;
   gp.renderPass = g->rp;
   VkPipeline pipe;
   CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &pipe));
   return pipe;
}

static void
gfx_init(struct gfx *g, uint32_t w, uint32_t h, uint32_t ntri, int need_tex)
{
   g->w = w;
   g->h = h;
   g->rt = make_image(VK_FORMAT_R8G8B8A8_UNORM, w, h, 1,
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | rt_extra_usage);
   VkImageView rtv = make_view(g->rt, VK_FORMAT_R8G8B8A8_UNORM, 1);

   VkAttachmentDescription att = { 0 };
   att.format = VK_FORMAT_R8G8B8A8_UNORM;
   att.samples = VK_SAMPLE_COUNT_1_BIT;
   att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
   att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
   att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
   att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   VkSubpassDescription sub = { 0 };
   sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
   sub.colorAttachmentCount = 1;
   sub.pColorAttachments = &ref;
   /* G4B_DEPTH=1: a D24S8 depth/stencil attachment cleared by the load op
    * next to the colour one and never tested (the frame of an application
    * with a depth buffer: vkmark).  G4B_DEPTH=2: depth only (X8_D24).
    */
   VkAttachmentDescription atts[2] = { att, att };
   VkImageView views[2] = { rtv, VK_NULL_HANDLE };
   const VkAttachmentReference dref = {
      1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
   const char *gd = getenv("G4B_DEPTH");
   g->depth = gd != NULL ? atoi(gd) : 0;
   if (g->depth) {
      const VkFormat df = g->depth == 2 ? VK_FORMAT_X8_D24_UNORM_PACK32 :
                          VK_FORMAT_D24_UNORM_S8_UINT;
      VkImage di = make_image(df, w, h, 1,
                              VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
      VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
      vi.image = di;
      vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.format = df;
      vi.subresourceRange = (VkImageSubresourceRange) {
         VK_IMAGE_ASPECT_DEPTH_BIT |
         (g->depth == 2 ? 0 : VK_IMAGE_ASPECT_STENCIL_BIT), 0, 1, 0, 1 };
      CHECK(vkCreateImageView(dev, &vi, NULL, &views[1]));
      atts[1].format = df;
      atts[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      atts[1].stencilLoadOp = g->depth == 2 ? VK_ATTACHMENT_LOAD_OP_DONT_CARE :
                              VK_ATTACHMENT_LOAD_OP_CLEAR;
      atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      sub.pDepthStencilAttachment = &dref;
   }
   VkRenderPassCreateInfo rpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
   rpi.attachmentCount = g->depth ? 2 : 1;
   rpi.pAttachments = atts;
   rpi.subpassCount = 1;
   rpi.pSubpasses = &sub;
   CHECK(vkCreateRenderPass(dev, &rpi, NULL, &g->rp));
   VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
   fi.renderPass = g->rp;
   fi.attachmentCount = g->depth ? 2 : 1;
   fi.pAttachments = views;
   fi.width = w;
   fi.height = h;
   fi.layers = 1;
   CHECK(vkCreateFramebuffer(dev, &fi, NULL, &g->fb));

   VkDescriptorSetLayoutBinding binds[5] = {
      { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT },
   };
   for (uint32_t i = 1; i < 5; i++)
      binds[i] = (VkDescriptorSetLayoutBinding) {
         i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
         VK_SHADER_STAGE_FRAGMENT_BIT };
   VkDescriptorSetLayoutCreateInfo li = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
   li.bindingCount = 5;
   li.pBindings = binds;
   CHECK(vkCreateDescriptorSetLayout(dev, &li, NULL, &g->dsl));
   const VkDescriptorSetLayout dsl = g->dsl;
   const VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT, 0, 32 };
   VkPipelineLayoutCreateInfo pli = {
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
   pli.setLayoutCount = 1;
   pli.pSetLayouts = &dsl;
   pli.pushConstantRangeCount = 1;
   pli.pPushConstantRanges = &pcr;
   CHECK(vkCreatePipelineLayout(dev, &pli, NULL, &g->layout));

   /* G4B_SETS: the number of descriptor sets ubo, tex and all cycle
    * through.
    */
   const char *ns = getenv("G4B_SETS");
   g->nsets = ns ? (uint32_t)atoi(ns) : 2;
   if (g->nsets < 2 || g->nsets > G4B_MAX_SETS) {
      fprintf(stderr, "G4B_SETS must be 2 to %d\n", G4B_MAX_SETS);
      exit(2);
   }
   const VkDescriptorPoolSize sizes[2] = {
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, g->nsets },
      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * g->nsets },
   };
   VkDescriptorPoolCreateInfo dpi = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
   dpi.maxSets = g->nsets;
   dpi.poolSizeCount = 2;
   dpi.pPoolSizes = sizes;
   VkDescriptorPool dpool;
   CHECK(vkCreateDescriptorPool(dev, &dpi, NULL, &dpool));

   VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
   si.magFilter = si.minFilter = VK_FILTER_LINEAR;
   si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
   si.addressModeU = si.addressModeV = si.addressModeW =
      VK_SAMPLER_ADDRESS_MODE_REPEAT;
   si.maxLod = 1000.0f;
   if (getenv("G4B_NEAREST")) {
      /* vkmark's texture sampler (vkutil texture_builder). */
      si.magFilter = si.minFilter = VK_FILTER_NEAREST;
      si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
      si.maxLod = 0.25f;
   }
   VkSampler samp;
   CHECK(vkCreateSampler(dev, &si, NULL, &samp));

   /* Textures: 4 large ones for the fill test, 2 small ones otherwise. */
   VkImageView tv[4];
   const uint32_t tsize = need_tex == 2 ? 1024 : 64;
   const uint32_t ntex = need_tex == 2 ? 4 : 2;
   for (uint32_t i = 0; i < 4; i++)
      tv[i] = i < ntex ? make_texture(tsize, i + 1) : tv[i % ntex];

   for (uint32_t s = 0; s < g->nsets; s++) {
      VkDescriptorSetAllocateInfo dai = {
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dpool, 1, &dsl };
      CHECK(vkAllocateDescriptorSets(dev, &dai, &g->sets[s]));
      void *map;
      VkBuffer ub = host_buffer(32, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &map);
      g->ubo[s] = map;
      /* Sets 0 and 1 as before G4B_SETS; the others with tints of their
       * own.
       */
      const float u[8] = {
         s < 2 ? 1.0f : 0.4f + 0.04f * s,
         s & 1 ? 0.5f : 1.0f,
         s & 1 ? 1.0f : 0.5f,
         0.5f,
         0.0f, 0.0f, 1.0f, 1.0f };
      memcpy(map, u, sizeof(u));
      /* Binding 1 (the one fs_tex samples): a texture of its own for each
       * set past the first ntex.
       */
      const VkImageView t1 = s < 2 || s < ntex ? tv[s]
                                               : make_texture(tsize, s + 1);
      const VkDescriptorBufferInfo binfo = { ub, 0, 32 };
      VkDescriptorImageInfo iinfo[4];
      VkWriteDescriptorSet wr[5];
      wr[0] = (VkWriteDescriptorSet) { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
      wr[0].dstSet = g->sets[s];
      wr[0].dstBinding = 0;
      wr[0].descriptorCount = 1;
      wr[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      wr[0].pBufferInfo = &binfo;
      for (uint32_t i = 0; i < 4; i++) {
         iinfo[i] = (VkDescriptorImageInfo) {
            samp, i == 0 ? t1 : tv[(i + s) % 4],
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
         wr[1 + i] = (VkWriteDescriptorSet) {
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
         wr[1 + i].dstSet = g->sets[s];
         wr[1 + i].dstBinding = 1 + i;
         wr[1 + i].descriptorCount = 1;
         wr[1 + i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
         wr[1 + i].pImageInfo = &iinfo[i];
      }
      vkUpdateDescriptorSets(dev, 5, wr, 0, NULL);
   }

   VkShaderModule vsm = module(vs_spv, sizeof(vs_spv));
   VkShaderModule flat = module(fs_flat_spv, sizeof(fs_flat_spv));
   VkShaderModule tex = module(fs_tex_spv, sizeof(fs_tex_spv));
   VkShaderModule tex4 = module(fs_tex4_spv, sizeof(fs_tex4_spv));
   g->flat = make_pipeline(g, vsm, flat, 0);
   g->flat_blend = make_pipeline(g, vsm, flat, 1);
   g->tex = make_pipeline(g, vsm, tex, 0);
   g->tex_blend = make_pipeline(g, vsm, tex, 1);
   g->tex4_blend = make_pipeline(g, vsm, tex4, 1);
   g->blur = make_pipeline(g, vsm, module(fs_blur_spv, sizeof(fs_blur_spv)),
                           0);

   /* ntri small triangles on a 64 x 64 grid, in two identical buffers. */
   for (uint32_t b = 0; b < 2; b++) {
      void *map;
      g->vb[b] = host_buffer(sizeof(struct vertex) * 3 * (ntri ? ntri : 1),
                             VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &map);
      struct vertex *v = map;
      const float c = 2.0f / 64.0f;
      for (uint32_t i = 0; i < ntri; i++) {
         const float x = -1.0f + c * (i % 64), y = -1.0f + c * ((i / 64) % 64);
         v[3 * i + 0] = (struct vertex) { x, y, 0, 0 };
         v[3 * i + 1] = (struct vertex) { x + c, y, 1, 0 };
         v[3 * i + 2] = (struct vertex) { x, y + c, 0, 1 };
      }
   }
   void *map;
   g->big = host_buffer(sizeof(struct vertex) * 3,
                        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &map);
   const struct vertex bigv[3] = {
      { -1, -1, 0, 0 }, { 3, -1, 2, 0 }, { -1, 3, 0, 2 } };
   memcpy(map, bigv, sizeof(bigv));
}

static void
begin_pass(struct gfx *g, VkCommandBuffer cmd)
{
   VkClearValue cv[2] = { { { { 0 } } } };
   cv[0].color.float32[3] = 1.0f;
   cv[1].depthStencil.depth = 1.0f;
   VkRenderPassBeginInfo bi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
   bi.renderPass = g->rp;
   bi.framebuffer = g->fb;
   bi.renderArea = (VkRect2D) { { 0, 0 }, { g->w, g->h } };
   bi.clearValueCount = g->depth ? 2 : 1;
   bi.pClearValues = cv;
   vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
}

static void
record_draws(VkCommandBuffer cmd, void *ctx)
{
   struct gfx *g = ctx;
   const int v = g->variant;
   const VkDeviceSize zero = 0;
   float pc[8] = { 1, 1, 0, 0, 1, 1, 1, 1 };
   VkPipeline pipes[2];
   if (v == V_TEX || v == V_TEXSAME || v == V_ALL || v == V_REBIND) {
      pipes[0] = g->tex;
      pipes[1] = g->tex_blend;
   } else {
      pipes[0] = g->flat;
      pipes[1] = g->flat_blend;
   }
   begin_pass(g, cmd);
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[0]);
   vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g->layout, 0,
                           1, &g->sets[0], 0, NULL);
   vkCmdPushConstants(cmd, g->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pc);
   vkCmdBindVertexBuffers(cmd, 0, 1, &g->vb[0], &zero);
   if (v == V_ONE)
      vkCmdDraw(cmd, 3 * g->n, 1, 0, 0);
   for (uint32_t i = 0; v != V_ONE && i < g->n; i++) {
      if (v == V_PIPE || v == V_ALL)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[i & 1]);
      if (v == V_UBO || v == V_TEX || v == V_ALL)
         vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 g->layout, 0, 1, &g->sets[i % g->nsets], 0,
                                 NULL);
      if (v == V_REBIND)
         vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 g->layout, 0, 1, &g->sets[0], 0, NULL);
      if (v == V_PC || v == V_ALL) {
         pc[4] = (i & 7) / 7.0f;
         vkCmdPushConstants(cmd, g->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32,
                            pc);
      }
      if (v == V_VB || v == V_ALL)
         vkCmdBindVertexBuffers(cmd, 0, 1, &g->vb[i & 1], &zero);
      vkCmdDraw(cmd, 3, 1, 3 * i, 0);
   }
   vkCmdEndRenderPass(cmd);
}

static void
record_fill(VkCommandBuffer cmd, void *ctx)
{
   struct gfx *g = ctx;
   const VkDeviceSize zero = 0;
   const float pc[8] = { 1, 1, 0, 0, 1, 1, 1, 1 };
   begin_pass(g, cmd);
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g->fill_pipe);
   vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g->layout, 0,
                           1, &g->sets[0], 0, NULL);
   vkCmdPushConstants(cmd, g->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pc);
   vkCmdBindVertexBuffers(cmd, 0, 1, &g->big, &zero);
   for (uint32_t i = 0; i < g->n; i++)
      vkCmdDraw(cmd, 3, 1, 0, 0);
   vkCmdEndRenderPass(cmd);
}

/* Reads the target back and prints a checksum, so that runs on different
 * drivers can be compared and an empty frame is noticed.
 */
static void
checksum(struct gfx *g)
{
   void *map;
   const size_t size = (size_t)g->w * g->h * 4;
   VkBuffer buf = host_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &map);
   VkCommandBuffer cmd = cmd_begin();
   VkBufferImageCopy reg = { 0 };
   reg.imageSubresource = (VkImageSubresourceLayers) {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
   reg.imageExtent = (VkExtent3D) { g->w, g->h, 1 };
   vkCmdCopyImageToBuffer(cmd, g->rt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf,
                          1, &reg);
   cmd_run(cmd);
   const uint8_t *px = malloc(size);
   memcpy((void *)px, map, size);
   uint64_t sum = 0;
   uint32_t nonblack = 0;
   for (size_t i = 0; i < size; i += 4) {
      sum += px[i] + px[i + 1] * 3 + px[i + 2] * 7;
      nonblack += (px[i] | px[i + 1] | px[i + 2]) != 0;
   }
   const uint8_t *c = px + ((size_t)(g->h / 2) * g->w + g->w / 2) * 4;
   printf("check: sum %llu, non-black pixels %u of %u, centre %u %u %u %u\n",
          (unsigned long long)sum, nonblack, g->w * g->h, c[0], c[1], c[2],
          c[3]);

   const char *dump = getenv("G4B_DUMP");
   if (dump != NULL && dump[0] != '\0') {
      FILE *f = fopen(dump, "wb");
      if (f == NULL) {
         perror(dump);
         exit(2);
      }
      fprintf(f, "P6\n%u %u\n255\n", g->w, g->h);
      for (size_t i = 0; i < size; i += 4)
         fwrite(px + i, 1, 3, f);
      if (fclose(f) != 0) {
         perror(dump);
         exit(2);
      }
      printf("dump: %s\n", dump);
   }
   free((void *)px);
}

/* ------------------------------------------------------------------ */
/* Toggle: one state class changed between draws                       */

/* T_VIEWPORT .. T_PIPEDYN: the draw state classes ("all"; rows from TG_GRID
 * on draw over row 0 again).  T_REDUND .. T_PIPEDYN test the dirty tracking
 * of g4vk (genX_draw.c "Dirty tracking"): state set again to the value in
 * force, inputs no other class changes between draws, and objects the
 * recording refers to placed by another submission.  T_STENCILTEST
 * .. T_BLITSWZ: the program classes ("progs"), one per input of the
 * program signature (genX_draw_programs.c program_signature): between two
 * consecutive draws exactly one input changes, so that a signature that
 * leaves it out reuses the other draw's programs.  T_SAMPSWAP
 * .. T_SAMPSEP: the sampler classes ("samplers"), for the sharing of
 * sampler arrays by contents in g4vk (genX_draw_bindings.c emit_samplers):
 * samplers that differ in one SAMPLER_STATE field, only in the border
 * colour, or not at all (two objects with the same create info); one and
 * four samplers; immutable samplers; separate sampler descriptors.
 */
enum {
   T_VIEWPORT, T_SCISSOR, T_BLENDCONST, T_BIAS, T_PC, T_VB, T_IB, T_DESC,
   T_PIPE, T_STENCIL, T_CULL, T_CLEAR, T_INDIRECT, T_DESCALT, T_DESCUPD,
   T_REDUND, T_STENCILMASK, T_PCPART, T_PLACED, T_PIPEDYN,
   T_STENCILTEST, T_DEPTHTEST, T_BIASLINE, T_POLYMODE, T_CULLFB, T_CULLLINE,
   T_FLIPLINE, T_SAMPLEMASK, T_STATS, T_PRIM, T_FSSWAP, T_VSSWAP,
   T_SUBPASS, T_BLITSWZ, T_STATSKILL, T_RTUNUSED, T_MSMASK, T_FSLINK,
   T_SAMPSWAP, T_SAMPBORDER, T_SAMPCOUNT, T_SAMPIMM, T_SAMPSEP,
   T_UBOUPD, T_UBOCOPY, T_UBOMAP, T_UBODYN, T_UBOCOMP, T_UBOLATE, T_UBOSEC,
   T_COUNT
};
#define T_FIRST_PROG T_STENCILTEST
#define T_FIRST_SAMP T_SAMPSWAP
#define T_FIRST_UBO  T_UBOUPD
static const char *const toggle_names[T_COUNT] = {
   "viewport", "scissor", "blendconst", "bias", "pc", "vb", "ib", "desc",
   "pipe", "stencil", "cull", "clear", "indirect", "descalt", "descupd",
   "redund", "stencilmask", "pcpart", "placed", "pipedyn",
   "stenciltest", "depthtest", "biasline", "polymode", "cullfb", "cullline",
   "flipline", "samplemask", "stats", "prim", "fsswap", "vsswap",
   "subpass", "blitswz", "statskill", "rtunused", "msmask", "fslink",
   "sampswap", "sampborder", "sampcount", "sampimm", "sampsep",
   "uboupd", "ubocopy", "ubomap", "ubodyn", "ubocomp", "ubolate", "ubosec" };

#define TG_GRID  16                       /* cells per row and column */
#define TG_CELLS (TG_GRID * TG_GRID)
#define TG_SIZE  256                      /* target size in pixels */
/* Region B of a vertex buffer (the triangle shapes) starts here. */
#define TG_REGION_B ((VkDeviceSize)TG_CELLS * 6 * sizeof(struct vertex))

#define TG_SUBPASSES TG_GRID             /* subpass class: one per draw */

/* Cell of draw @k in @row.  "progs" has more rows than the target: rows
 * from TG_GRID on draw over row 0 again (only classes without occlusion
 * queries are that far down the list).
 */
#define TG_CELL(row, k) ((((row) * TG_GRID) + (k)) % TG_CELLS)

/* A render pass of TG_SUBPASSES subpasses that alternate between two
 * attachment configurations (rtunused, msmask), one pipeline per subpass,
 * one draw each.  ok false: an attachment property is missing.
 */
struct altpass {
   int ok;
   VkRenderPass rp;
   VkFramebuffer fb;
   VkPipeline pipe[TG_SUBPASSES];
};

struct toggle {
   struct gfx g;                 /* layout, sets, colour target */
   /* T_*, or -1: the state classes, -3: the program classes, one row
    * each.
    */
   int cls;
   int has_stencil, nonsolid;
   float clear_depth, bias_on, bias_clamp;
   VkRenderPass rp, rp_load;     /* rp_load: rp continued (LOAD) */
   VkPipelineCache pcache;       /* shared by every toggle pipeline */
   VkFramebuffer fb;
   VkPipeline base, blendc, bias, stencil, tex, cull_ccw, cull_cw;
   VkPipeline stencil_mask;      /* stencil with a dynamic compare mask */
   /* Program classes. */
   VkPipeline st_fail, st_write, dt_fail, dt_write, dt_probe, biasline, cull_fab;
   VkPipeline cull_line[5], poly[3], prim[3], smask0, a2c, flat2, vs2, uvcol;
   VkQueryPool queries;          /* stats: an occlusion query per cell */
   /* subpass: TG_SUBPASSES subpasses of different attachments, a pipeline
    * for each (sub_ok false: a format or sample count is missing).
    */
   int sub_ok;
   VkRenderPass rp_sub;
   VkFramebuffer fb_sub;
   VkPipeline sub_pipe[TG_SUBPASSES];
   /* blitswz: blits from an unswizzled and a swizzled source. */
   int blit_ok;
   VkImage blit_src[2];
   /* statskill: alpha to coverage (a killing FS) with the depth test, every
    * other draw inside an occlusion query.
    */
   VkPipeline a2c_depth;
   /* rtunused: two colour attachments, the second UNUSED in odd subpasses,
    * an FS writing both; msmask: 1x and 4x subpasses with the same FS and
    * a partial sample mask.
    */
   struct altpass rtunused, msmask;
   VkBuffer vb[2], ib16, ib32, indirect;
   /* descalt: four sets, textures A B C A; descupd: one set whose texture
    * is rewritten, from upd_tex.
    */
   VkDescriptorSet alt[4], upd;
   VkImageView upd_tex[3];
   VkSampler samp;
   /* Sampler classes (toggle_init_samplers): sets of texture and sampler
    * per class, the four-texture pipeline, pipelines with immutable
    * samplers and with a separate sampler, and their layouts.
    */
   VkDescriptorSet ss_swap[4], ss_border[4], ss_count[2], ss_imm[3], ss_sep[3];
   VkPipeline tex4, imm[3], sep;
   VkPipelineLayout imm_layout[3], sep_layout;
   /* UBO classes (toggle_init_ubo): b.vert + flat.frag over a set layout
    * with a dynamic uniform buffer, one buffer of TU_SLOTS slots per class
    * and the compute pipeline that writes slots through a storage buffer.
    */
   VkDescriptorSetLayout dyn_dsl, cs_dsl;
   VkPipelineLayout dyn_layout, cs_layout;
   VkPipeline dyn_pipe, cs_pipe;
   VkDescriptorPool ubo_pool;
   VkBuffer upd_buf, copy_buf, copy_src, copy_wipe, map_buf, dyn_buf, comp_u,
            comp_s, sec_buf;
   float *map_ptr, *sec_ptr;
   VkDescriptorSet upd_set, copy_set, map_set, dyn_set, comp_set, comp_cset,
                   sec_set;
   /* ubolate: per row, memory with a uniform-only buffer, and a storage
    * buffer bound to the same memory in the middle of the row; replaced at
    * every recording.
    */
   uint32_t ubo_mem_type;
   VkDeviceMemory late_mem[TG_GRID];
   VkBuffer late_u[TG_GRID], late_s[TG_GRID];
   VkDescriptorSet late_set[TG_GRID], late_cset[TG_GRID];
   /* ubosec: the secondaries of the last recording. */
   VkCommandBuffer sec[2 * TG_GRID];
   uint32_t sec_count;
};

/* UBO classes: slots of b.vert's block U, TU_STRIDE bytes apart. */
#define TU_SLOTS  TG_GRID
#define TU_STRIDE 256u
#define TU_SIZE   ((VkDeviceSize)TU_SLOTS * TU_STRIDE)

struct tpipe_opts {
   VkShaderModule fs;
   VkShaderModule vs;            /* 0: b.vert */
   int blend_const, depth_bias, stencil;
   VkCullModeFlags cull;
   VkFrontFace front;
   /* Program classes; zero is the state of every other pipeline. */
   VkPrimitiveTopology topology; /* 0: triangle list */
   VkPolygonMode polygon;
   int depth;                    /* 1: test with depth_op, depth_write */
   VkCompareOp depth_op;
   int depth_write;
   VkCompareOp stencil_op;       /* with stencil: 0 = EQUAL */
   uint32_t stencil_write;       /* write mask */
   VkStencilOp stencil_pass;     /* 0 = KEEP */
   int sample_mask_zero, alpha_to_coverage;
   uint32_t sample_mask;         /* nonzero: pSampleMask (unless zero mask) */
   uint32_t rt_count;            /* colour attachments, 0: 1 */
   VkSampleCountFlagBits samples;   /* 0: 1 sample */
   VkRenderPass rp;              /* 0: the toggle render pass */
   uint32_t subpass;
   int dyn_compare_mask;         /* VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK */
   VkPipelineLayout layout;      /* 0: the gfx layout */
};

/* Every pipeline has the viewport, scissor, blend constants, depth bias and
 * stencil reference dynamic, so those toggle without a pipeline change.
 */
static VkPipeline
make_toggle_pipeline(struct toggle *t, VkShaderModule vsm,
                     const struct tpipe_opts *o)
{
   VkPipelineShaderStageCreateInfo stages[2] = {
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
   };
   stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
   stages[0].module = o->vs ? o->vs : vsm;
   stages[0].pName = "main";
   stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
   stages[1].module = o->fs;
   stages[1].pName = "main";
   const VkVertexInputBindingDescription vbind = {
      0, sizeof(struct vertex), VK_VERTEX_INPUT_RATE_VERTEX };
   const VkVertexInputAttributeDescription vattr[2] = {
      { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 },
      { 1, 0, VK_FORMAT_R32G32_SFLOAT, 8 },
   };
   VkPipelineVertexInputStateCreateInfo vin = {
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
   vin.vertexBindingDescriptionCount = 1;
   vin.pVertexBindingDescriptions = &vbind;
   vin.vertexAttributeDescriptionCount = 2;
   vin.pVertexAttributeDescriptions = vattr;
   VkPipelineInputAssemblyStateCreateInfo ia = {
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
   ia.topology = o->topology ? o->topology : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
   VkPipelineViewportStateCreateInfo vps = {
      VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
   vps.viewportCount = 1;
   vps.scissorCount = 1;
   VkPipelineRasterizationStateCreateInfo rs = {
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
   rs.polygonMode = o->polygon;   /* VK_POLYGON_MODE_FILL is 0 */
   rs.cullMode = o->cull;
   rs.frontFace = o->front;
   rs.depthBiasEnable = o->depth_bias;
   rs.lineWidth = 1.0f;
   VkPipelineMultisampleStateCreateInfo ms = {
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
   ms.rasterizationSamples = o->samples ? o->samples : VK_SAMPLE_COUNT_1_BIT;
   const VkSampleMask zero_mask = 0;
   const VkSampleMask part_mask = o->sample_mask;
   if (o->sample_mask_zero)
      ms.pSampleMask = &zero_mask;
   else if (o->sample_mask)
      ms.pSampleMask = &part_mask;
   ms.alphaToCoverageEnable = o->alpha_to_coverage ? VK_TRUE : VK_FALSE;
   VkPipelineDepthStencilStateCreateInfo dss = {
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
   if (o->depth_bias) {
      /* z = 0 passes LESS against the cleared depth unless biased past it. */
      dss.depthTestEnable = VK_TRUE;
      dss.depthWriteEnable = VK_FALSE;
      dss.depthCompareOp = VK_COMPARE_OP_LESS;
   }
   if (o->depth) {
      dss.depthTestEnable = VK_TRUE;
      dss.depthWriteEnable = o->depth_write ? VK_TRUE : VK_FALSE;
      dss.depthCompareOp = o->depth_op;
   }
   if (o->stencil) {
      const VkStencilOpState st = {
         VK_STENCIL_OP_KEEP, o->stencil_pass, VK_STENCIL_OP_KEEP,
         o->stencil_op ? o->stencil_op : VK_COMPARE_OP_EQUAL, 0xff,
         o->stencil_write, 0 };
      dss.stencilTestEnable = VK_TRUE;
      dss.front = st;
      dss.back = st;
   }
   VkPipelineColorBlendAttachmentState cba[2] = { { 0 }, { 0 } };
   cba[0].colorWriteMask = 0xf;
   if (o->blend_const) {
      cba[0].blendEnable = VK_TRUE;
      cba[0].srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
      cba[0].dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
      cba[0].colorBlendOp = VK_BLEND_OP_ADD;
      cba[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
      cba[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
      cba[0].alphaBlendOp = VK_BLEND_OP_ADD;
   }
   cba[1] = cba[0];
   VkPipelineColorBlendStateCreateInfo cb = {
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
   cb.attachmentCount = o->rt_count == 2 ? 2 : 1;
   cb.pAttachments = cba;
   const VkDynamicState dyn[] = {
      VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
      VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS,
      VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
   };
   VkPipelineDynamicStateCreateInfo dy = {
      VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
   dy.dynamicStateCount = sizeof(dyn) / sizeof(dyn[0]) -
                          (o->dyn_compare_mask ? 0 : 1);
   dy.pDynamicStates = dyn;
   VkGraphicsPipelineCreateInfo gp = {
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
   gp.stageCount = 2;
   gp.pStages = stages;
   gp.pVertexInputState = &vin;
   gp.pInputAssemblyState = &ia;
   gp.pViewportState = &vps;
   gp.pRasterizationState = &rs;
   gp.pMultisampleState = &ms;
   gp.pDepthStencilState = &dss;
   gp.pColorBlendState = &cb;
   gp.pDynamicState = &dy;
   gp.layout = o->layout ? o->layout : t->g.layout;
   gp.renderPass = o->rp ? o->rp : t->rp;
   gp.subpass = o->subpass;
   /* One pipeline cache for every toggle pipeline: the Vulkan runtime
    * then hands pipelines with the same shaders the same shader objects
    * (vk_pipeline.c; g4vk has no device-internal cache), as an application
    * with a pipeline cache gets them.  Without it each pipeline has its own
    * shader objects, which the program signature tells apart by pointer, so
    * no two pipelines would ever share an entry of the program cache.
    * G4B_NOPCACHE=1: no pipeline cache.
    */
   const char *nopc = getenv("G4B_NOPCACHE");
   if (t->pcache == VK_NULL_HANDLE && !(nopc != NULL && atoi(nopc) != 0)) {
      VkPipelineCacheCreateInfo pci = {
         VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
      CHECK(vkCreatePipelineCache(dev, &pci, NULL, &t->pcache));
   }
   VkPipeline pipe;
   CHECK(vkCreateGraphicsPipelines(dev, t->pcache, 1, &gp, NULL, &pipe));
   return pipe;
}

/* One quad (6 vertices) per cell in region A, one triangle plus a
 * degenerate one per cell in region B; @inset shrinks the shapes.
 */
static VkBuffer
toggle_vb(float inset)
{
   void *map;
   VkBuffer b = host_buffer(2 * TG_REGION_B, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                            &map);
   struct vertex *v = map;
   const float cell = 2.0f / TG_GRID;
   for (uint32_t c = 0; c < TG_CELLS; c++) {
      const float x0 = -1.0f + cell * (c % TG_GRID) + cell * inset;
      const float y0 = -1.0f + cell * (c / TG_GRID) + cell * inset;
      const float x1 = x0 + cell * (1.0f - 2.0f * inset);
      const float y1 = y0 + cell * (1.0f - 2.0f * inset);
      const struct vertex q[6] = {
         { x0, y0, 0, 0 }, { x1, y0, 1, 0 }, { x0, y1, 0, 1 },
         { x0, y1, 0, 1 }, { x1, y0, 1, 0 }, { x1, y1, 1, 1 },
      };
      memcpy(&v[c * 6], q, sizeof(q));
      struct vertex *tri = &v[TG_CELLS * 6 + c * 6];
      tri[0] = q[0];
      tri[1] = q[1];
      tri[2] = q[2];
      tri[3] = tri[4] = tri[5] = q[0];
   }
   return b;
}

/* Points binding 1 of @set (the texture fs_tex samples) at @view. */
static void
toggle_write_tex(struct toggle *t, VkDescriptorSet set, VkImageView view)
{
   const VkDescriptorImageInfo ii = {
      t->samp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
   VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
   wr.dstSet = set;
   wr.dstBinding = 1;
   wr.descriptorCount = 1;
   wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   wr.pImageInfo = &ii;
   vkUpdateDescriptorSets(dev, 1, &wr, 0, NULL);
}

/* A set of the gfx layout: an untinted uniform buffer @ub and @view at
 * every image binding.
 */
static VkDescriptorSet
toggle_set(struct toggle *t, VkDescriptorPool dpool, VkBuffer ub,
           VkImageView view)
{
   VkDescriptorSetAllocateInfo dai = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dpool, 1,
      &t->g.dsl };
   VkDescriptorSet set;
   CHECK(vkAllocateDescriptorSets(dev, &dai, &set));
   const VkDescriptorBufferInfo bi = { ub, 0, 32 };
   VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
   wr.dstSet = set;
   wr.dstBinding = 0;
   wr.descriptorCount = 1;
   wr.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
   wr.pBufferInfo = &bi;
   vkUpdateDescriptorSets(dev, 1, &wr, 0, NULL);
   for (uint32_t b = 1; b < 5; b++) {
      const VkDescriptorImageInfo ii = {
         t->samp, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
      VkWriteDescriptorSet wi = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
      wi.dstSet = set;
      wi.dstBinding = b;
      wi.descriptorCount = 1;
      wi.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      wi.pImageInfo = &ii;
      vkUpdateDescriptorSets(dev, 1, &wi, 0, NULL);
   }
   return set;
}

/* The descalt and descupd sets: textures A, B, C (seeds of their own). */
static void
toggle_init_sets(struct toggle *t)
{
   VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
   si.magFilter = si.minFilter = VK_FILTER_NEAREST;
   si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
   si.addressModeU = si.addressModeV = si.addressModeW =
      VK_SAMPLER_ADDRESS_MODE_REPEAT;
   si.maxLod = 1000.0f;
   CHECK(vkCreateSampler(dev, &si, NULL, &t->samp));

   for (uint32_t i = 0; i < 3; i++)
      t->upd_tex[i] = make_texture(64, 11 + i);
   void *map;
   VkBuffer ub = host_buffer(32, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &map);
   const float u[8] = { 1, 1, 1, 1, 0, 0, 1, 1 };
   memcpy(map, u, sizeof(u));

   const VkDescriptorPoolSize sizes[2] = {
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 5 },
      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 20 },
   };
   VkDescriptorPoolCreateInfo dpi = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
   dpi.maxSets = 5;
   dpi.poolSizeCount = 2;
   dpi.pPoolSizes = sizes;
   VkDescriptorPool dpool;
   CHECK(vkCreateDescriptorPool(dev, &dpi, NULL, &dpool));
   /* A B C A: the last set has the contents of the first. */
   for (uint32_t i = 0; i < 4; i++)
      t->alt[i] = toggle_set(t, dpool, ub, t->upd_tex[i % 3]);
   t->upd = toggle_set(t, dpool, ub, t->upd_tex[0]);
}

/* Sampler classes: a nearest-filtered sampler with @mode on every axis,
 * @border and the LOD range [@min_lod, @max_lod].
 */
static VkSampler
toggle_sampler(VkSamplerAddressMode mode, VkBorderColor border, float min_lod,
               float max_lod)
{
   VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
   si.magFilter = si.minFilter = VK_FILTER_NEAREST;
   si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
   si.addressModeU = si.addressModeV = si.addressModeW = mode;
   si.borderColor = border;
   si.minLod = min_lod;
   si.maxLod = max_lod;
   VkSampler s;
   CHECK(vkCreateSampler(dev, &si, NULL, &s));
   return s;
}

/* A set of @dsl: uniform buffer @ub at binding 0, then @n image bindings
 * of @type from 1 on with @views and @samps (a separate sampler binding
 * takes samps[i] alone, a sampled image views[i] alone).
 */
static VkDescriptorSet
samp_set(VkDescriptorPool dpool, VkDescriptorSetLayout dsl, VkBuffer ub,
         uint32_t n, const VkDescriptorType *type, const VkImageView *views,
         const VkSampler *samps)
{
   VkDescriptorSetAllocateInfo dai = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dpool, 1, &dsl };
   VkDescriptorSet set;
   CHECK(vkAllocateDescriptorSets(dev, &dai, &set));
   const VkDescriptorBufferInfo bi = { ub, 0, 32 };
   VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
   wr.dstSet = set;
   wr.dstBinding = 0;
   wr.descriptorCount = 1;
   wr.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
   wr.pBufferInfo = &bi;
   vkUpdateDescriptorSets(dev, 1, &wr, 0, NULL);
   for (uint32_t i = 0; i < n; i++) {
      const VkDescriptorImageInfo ii = {
         type[i] == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ? VK_NULL_HANDLE : samps[i],
         type[i] == VK_DESCRIPTOR_TYPE_SAMPLER ? VK_NULL_HANDLE : views[i],
         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
      VkWriteDescriptorSet wi = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
      wi.dstSet = set;
      wi.dstBinding = 1 + i;
      wi.descriptorCount = 1;
      wi.descriptorType = type[i];
      wi.pImageInfo = &ii;
      vkUpdateDescriptorSets(dev, 1, &wi, 0, NULL);
   }
   return set;
}

/* A pipeline layout like the gfx layout (push constants 0..31 to the VS)
 * over a set layout of a uniform buffer and the @n image bindings @b.
 */
static VkPipelineLayout
samp_layout(uint32_t n, const VkDescriptorSetLayoutBinding *b,
            VkDescriptorSetLayout *dsl_out)
{
   VkDescriptorSetLayoutBinding binds[5] = {
      { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1,
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT },
   };
   for (uint32_t i = 0; i < n; i++)
      binds[1 + i] = b[i];
   VkDescriptorSetLayoutCreateInfo li = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
   li.bindingCount = 1 + n;
   li.pBindings = binds;
   CHECK(vkCreateDescriptorSetLayout(dev, &li, NULL, dsl_out));
   const VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT, 0, 32 };
   VkPipelineLayoutCreateInfo pli = {
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
   pli.setLayoutCount = 1;
   pli.pSetLayouts = dsl_out;
   pli.pushConstantRangeCount = 1;
   pli.pPushConstantRanges = &pcr;
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(dev, &pli, NULL, &layout));
   return layout;
}

/* The sampler classes' samplers, sets and pipelines.  Samplers: A (as
 * t->samp: nearest, repeat, every level), A2 (A's create info, another
 * object), L0 and L4 (levels 0 and 4 only), BW and BW2 (clamp to an opaque
 * white border, two objects), BB (opaque black border), E (clamp to edge).
 * The 64x64 texture is drawn into 16x16 cells, so A reads level 2; the
 * border sets scale the coordinates by 2, so three quarters of the cell
 * are border.
 */
static void
toggle_init_samplers(struct toggle *t, VkShaderModule vsm, VkShaderModule tex)
{
   const VkSamplerAddressMode rep = VK_SAMPLER_ADDRESS_MODE_REPEAT;
   const VkSamplerAddressMode brd = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
   const VkBorderColor tblack = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
   const VkSampler s_a = toggle_sampler(rep, tblack, 0.0f, 1000.0f);
   const VkSampler s_a2 = toggle_sampler(rep, tblack, 0.0f, 1000.0f);
   const VkSampler s_l0 = toggle_sampler(rep, tblack, 0.0f, 0.0f);
   const VkSampler s_l4 = toggle_sampler(rep, tblack, 4.0f, 4.0f);
   const VkSampler s_bw =
      toggle_sampler(brd, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE, 0.0f, 1000.0f);
   const VkSampler s_bw2 =
      toggle_sampler(brd, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE, 0.0f, 1000.0f);
   const VkSampler s_bb =
      toggle_sampler(brd, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK, 0.0f, 1000.0f);
   const VkSampler s_e = toggle_sampler(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                        tblack, 0.0f, 1000.0f);
   const VkImageView ta = t->upd_tex[0], tb = t->upd_tex[1];

   void *map;
   VkBuffer ub = host_buffer(32, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &map);
   const float u[8] = { 1, 1, 1, 1, 0, 0, 1, 1 };
   memcpy(map, u, sizeof(u));
   VkBuffer ub2 = host_buffer(32, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &map);
   const float u2[8] = { 1, 1, 1, 1, 0, 0, 2, 2 };
   memcpy(map, u2, sizeof(u2));

   const VkDescriptorPoolSize sizes[4] = {
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16 },
      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 48 },
      { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4 },
      { VK_DESCRIPTOR_TYPE_SAMPLER, 4 },
   };
   VkDescriptorPoolCreateInfo dpi = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
   dpi.maxSets = 16;
   dpi.poolSizeCount = 4;
   dpi.pPoolSizes = sizes;
   VkDescriptorPool dpool;
   CHECK(vkCreateDescriptorPool(dev, &dpi, NULL, &dpool));

   const VkDescriptorType comb[4] = {
      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER };
   const VkImageView va[4] = { ta, ta, ta, ta };
   /* sampswap: texture A with A, L0, L4, A2. */
   const VkSampler swap[4] = { s_a, s_l0, s_l4, s_a2 };
   for (uint32_t i = 0; i < 4; i++) {
      const VkSampler s4[4] = { swap[i], swap[i], swap[i], swap[i] };
      t->ss_swap[i] = samp_set(dpool, t->g.dsl, ub, 4, comb, va, s4);
   }
   /* sampborder: coordinates 0..2 with BW, BB, E, BW2. */
   const VkSampler border[4] = { s_bw, s_bb, s_e, s_bw2 };
   for (uint32_t i = 0; i < 4; i++) {
      const VkSampler s4[4] = { border[i], border[i], border[i], border[i] };
      t->ss_border[i] = samp_set(dpool, t->g.dsl, ub2, 4, comb, va, s4);
   }
   /* sampcount: one or four samplers of the same set. */
   const VkSampler c0[4] = { s_a, s_l0, s_l4, s_a };
   const VkSampler c1[4] = { s_l4, s_a, s_a2, s_l0 };
   t->ss_count[0] = samp_set(dpool, t->g.dsl, ub, 4, comb, va, c0);
   t->ss_count[1] = samp_set(dpool, t->g.dsl, ub, 4, comb, va, c1);
   t->tex4 = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = module(fs_tex4_spv, sizeof(fs_tex4_spv)),
      .front = VK_FRONT_FACE_COUNTER_CLOCKWISE });

   /* sampimm: immutable A, L4, A2 (the sampler written is ignored). */
   const VkSampler imm[3] = { s_a, s_l4, s_a2 };
   for (uint32_t i = 0; i < 3; i++) {
      const VkDescriptorSetLayoutBinding b = {
         1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
         VK_SHADER_STAGE_FRAGMENT_BIT, &imm[i] };
      VkDescriptorSetLayout dsl;
      t->imm_layout[i] = samp_layout(1, &b, &dsl);
      const VkSampler ignored = s_e;
      t->ss_imm[i] = samp_set(dpool, dsl, ub, 1, comb, va, &ignored);
      t->imm[i] = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
         .fs = tex, .front = VK_FRONT_FACE_COUNTER_CLOCKWISE,
         .layout = t->imm_layout[i] });
   }

   /* sampsep: a sampled image and a sampler: (A, A), (B, L0), (A, A2). */
   const VkDescriptorSetLayoutBinding sb[2] = {
      { 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT },
      { 2, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT },
   };
   VkDescriptorSetLayout sep_dsl;
   t->sep_layout = samp_layout(2, sb, &sep_dsl);
   const VkDescriptorType sept[2] = { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                      VK_DESCRIPTOR_TYPE_SAMPLER };
   const VkImageView sv[3][2] = { { ta, ta }, { tb, tb }, { ta, ta } };
   const VkSampler ssm[3][2] = { { s_a, s_a }, { s_l0, s_l0 }, { s_a2, s_a2 } };
   for (uint32_t i = 0; i < 3; i++)
      t->ss_sep[i] = samp_set(dpool, sep_dsl, ub, 2, sept, sv[i], ssm[i]);
   t->sep = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = module(fs_texsep_spv, sizeof(fs_texsep_spv)),
      .front = VK_FRONT_FACE_COUNTER_CLOCKWISE, .layout = t->sep_layout });
}

static int
format_has(VkFormat f, VkFormatFeatureFlags want)
{
   VkFormatProperties fp;
   vkGetPhysicalDeviceFormatProperties(pdev, f, &fp);
   return (fp.optimalTilingFeatures & want) == want;
}

/* Attachments of the subpass class. */
enum { SA_RT, SA_DS, SA_D24, SA_D16, SA_MS, SA_COUNT };

/* The subpass class: TG_SUBPASSES subpasses whose attachments differ in
 * one property from the previous subpass's (the render-target, depth and
 * stencil and sample-count inputs of the program signature), with a
 * pipeline for each.  The cycle, two times over the 16 draws of a row:
 *
 *    A   colour, @dfmt depth/stencil      depth LESS + stencil EQUAL
 *    B   no colour (UNUSED), @dfmt        rt_valid
 *    A
 *    C   colour, X8_D24 (no stencil)      has_stencil
 *    D   colour, no depth/stencil         has_depth
 *    E   4x colour, no depth/stencil      samples (not resolved: drawn
 *                                         into its own image, invisible)
 *    Cl  colour, X8_D24, polygon mode LINE with depth bias
 *    Fl  colour, D16, the same            ds_format
 */
static void
toggle_init_subpass(struct toggle *t, VkShaderModule vsm, VkShaderModule flat,
                    VkFormat dfmt)
{
   const VkFormatFeatureFlags dsa = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(pdev, &props);
   const int have_ms = (props.limits.framebufferColorSampleCounts &
                        VK_SAMPLE_COUNT_4_BIT) != 0;
   const int have_x8 = format_has(VK_FORMAT_X8_D24_UNORM_PACK32, dsa);
   if (!t->has_stencil || !format_has(VK_FORMAT_D16_UNORM, dsa)) {
      printf("toggle: no stencil or D16 attachment: subpass skipped\n");
      return;
   }
   if (!have_ms || !have_x8 || !t->nonsolid)
      printf("toggle: subpass with %s%s%s\n", have_ms ? "" : "1 sample for E ",
             have_x8 ? "" : "D16 for C and Cl ",
             t->nonsolid ? "" : "FILL for Cl and Fl");
   const VkFormat fmt[SA_COUNT] = {
      VK_FORMAT_R8G8B8A8_UNORM, dfmt,
      have_x8 ? VK_FORMAT_X8_D24_UNORM_PACK32 : VK_FORMAT_D16_UNORM,
      VK_FORMAT_D16_UNORM, VK_FORMAT_R8G8B8A8_UNORM };
   const VkSampleCountFlagBits ms = have_ms ? VK_SAMPLE_COUNT_4_BIT
                                            : VK_SAMPLE_COUNT_1_BIT;
   VkAttachmentDescription att[SA_COUNT];
   memset(att, 0, sizeof(att));
   VkImageView views[SA_COUNT];
   for (uint32_t a = 0; a < SA_COUNT; a++) {
      att[a].format = fmt[a];
      att[a].samples = a == SA_MS ? ms : VK_SAMPLE_COUNT_1_BIT;
      att[a].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      att[a].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      att[a].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      att[a].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      att[a].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      att[a].finalLayout = a == SA_RT || a == SA_MS ?
         VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL :
         VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      if (a == SA_RT) {
         views[a] = make_view(t->g.rt, fmt[a], 1);
         continue;
      }
      VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
      ii.imageType = VK_IMAGE_TYPE_2D;
      ii.format = fmt[a];
      ii.extent = (VkExtent3D) { TG_SIZE, TG_SIZE, 1 };
      ii.mipLevels = 1;
      ii.arrayLayers = 1;
      ii.samples = att[a].samples;
      ii.tiling = VK_IMAGE_TILING_OPTIMAL;
      ii.usage = a == SA_MS ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT :
                              VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
      VkImage img;
      CHECK(vkCreateImage(dev, &ii, NULL, &img));
      VkMemoryRequirements req;
      vkGetImageMemoryRequirements(dev, img, &req);
      VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL,
                                  req.size, mem_type(req.memoryTypeBits, 0) };
      VkDeviceMemory m;
      CHECK(vkAllocateMemory(dev, &ai, NULL, &m));
      CHECK(vkBindImageMemory(dev, img, m, 0));
      VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
      vi.image = img;
      vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.format = fmt[a];
      vi.subresourceRange = (VkImageSubresourceRange) {
         a == SA_MS ? VK_IMAGE_ASPECT_COLOR_BIT :
         a == SA_DS ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT :
                      VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
      CHECK(vkCreateImageView(dev, &vi, NULL, &views[a]));
   }
   /* The colour target continues from the toggle render pass. */
   att[SA_RT].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
   att[SA_RT].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   att[SA_RT].initialLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   att[SA_RT].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

   enum { A, B, C, D, E, CL, FL };
   static const int cycle[8] = { A, B, A, C, D, E, CL, FL };
   static const struct { int color, ds; } cfg[7] = {
      [A] = { SA_RT, SA_DS }, [B] = { -1, SA_DS }, [C] = { SA_RT, SA_D24 },
      [D] = { SA_RT, -1 }, [E] = { SA_MS, -1 }, [CL] = { SA_RT, SA_D24 },
      [FL] = { SA_RT, SA_D16 },
   };
   VkSubpassDescription sub[TG_SUBPASSES];
   VkAttachmentReference cref[TG_SUBPASSES], dref[TG_SUBPASSES];
   uint32_t preserve[TG_SUBPASSES][SA_COUNT];
   VkSubpassDependency dep[TG_SUBPASSES];
   memset(sub, 0, sizeof(sub));
   memset(dep, 0, sizeof(dep));
   for (uint32_t k = 0; k < TG_SUBPASSES; k++) {
      const int c = cycle[k % 8];
      cref[k] = (VkAttachmentReference) {
         cfg[c].color < 0 ? VK_ATTACHMENT_UNUSED : (uint32_t)cfg[c].color,
         VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
      dref[k] = (VkAttachmentReference) {
         cfg[c].ds < 0 ? VK_ATTACHMENT_UNUSED : (uint32_t)cfg[c].ds,
         VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
      sub[k].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
      sub[k].colorAttachmentCount = 1;
      sub[k].pColorAttachments = &cref[k];
      if (cfg[c].ds >= 0)
         sub[k].pDepthStencilAttachment = &dref[k];
      uint32_t np = 0;
      for (uint32_t a = 0; a < SA_COUNT; a++) {
         if ((int)a != cfg[c].color && (int)a != cfg[c].ds)
            preserve[k][np++] = a;
      }
      sub[k].preserveAttachmentCount = np;
      sub[k].pPreserveAttachments = preserve[k];
      dep[k].srcSubpass = k == 0 ? VK_SUBPASS_EXTERNAL : k - 1;
      dep[k].dstSubpass = k;
      dep[k].srcStageMask = k == 0 ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT :
         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
         VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
      dep[k].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
      dep[k].srcAccessMask = k == 0 ? VK_ACCESS_MEMORY_WRITE_BIT :
         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
      dep[k].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
   }
   VkRenderPassCreateInfo rpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
   rpi.attachmentCount = SA_COUNT;
   rpi.pAttachments = att;
   rpi.subpassCount = TG_SUBPASSES;
   rpi.pSubpasses = sub;
   rpi.dependencyCount = TG_SUBPASSES;
   rpi.pDependencies = dep;
   CHECK(vkCreateRenderPass(dev, &rpi, NULL, &t->rp_sub));
   VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
   fi.renderPass = t->rp_sub;
   fi.attachmentCount = SA_COUNT;
   fi.pAttachments = views;
   fi.width = TG_SIZE;
   fi.height = TG_SIZE;
   fi.layers = 1;
   CHECK(vkCreateFramebuffer(dev, &fi, NULL, &t->fb_sub));

   for (uint32_t k = 0; k < TG_SUBPASSES; k++) {
      const int c = cycle[k % 8];
      const int line = (c == CL || c == FL) && t->nonsolid;
      t->sub_pipe[k] = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
         .fs = flat, .front = VK_FRONT_FACE_COUNTER_CLOCKWISE,
         .rp = t->rp_sub, .subpass = k,
         .samples = c == E ? ms : VK_SAMPLE_COUNT_1_BIT,
         .polygon = line ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL,
         .depth_bias = line, .depth = !line, .depth_op = VK_COMPARE_OP_LESS,
         .stencil = !line });
   }
   t->sub_ok = 1;
}

/* A TG_SIZE square colour attachment of its own (never sampled or read). */
static VkImageView
alt_image(VkFormat fmt, VkSampleCountFlagBits samples)
{
   VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
   ii.imageType = VK_IMAGE_TYPE_2D;
   ii.format = fmt;
   ii.extent = (VkExtent3D) { TG_SIZE, TG_SIZE, 1 };
   ii.mipLevels = 1;
   ii.arrayLayers = 1;
   ii.samples = samples;
   ii.tiling = VK_IMAGE_TILING_OPTIMAL;
   ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   VkImage img;
   CHECK(vkCreateImage(dev, &ii, NULL, &img));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, img, &req);
   VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL,
                               req.size, mem_type(req.memoryTypeBits, 0) };
   VkDeviceMemory m;
   CHECK(vkAllocateMemory(dev, &ai, NULL, &m));
   CHECK(vkBindImageMemory(dev, img, m, 0));
   VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
   vi.image = img;
   vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
   vi.format = fmt;
   vi.subresourceRange = (VkImageSubresourceRange) {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
   VkImageView view;
   CHECK(vkCreateImageView(dev, &vi, NULL, &view));
   return view;
}

/* An altpass over the toggle colour target (attachment 0, continued from
 * the toggle pass) and attachment 1 of its own (@samples1 samples).  Even
 * subpasses use the colour references @even[0..count), odd ones @odd
 * (VK_ATTACHMENT_UNUSED allowed); attachments a subpass does not use are
 * preserved.  @pe / @po: the pipelines of even / odd subpasses (render
 * pass and subpass filled in here).
 */
static void
toggle_init_altpass(struct toggle *t, struct altpass *a,
                    VkSampleCountFlagBits samples1, uint32_t count,
                    const uint32_t *even, const uint32_t *odd,
                    VkShaderModule vsm, struct tpipe_opts pe,
                    struct tpipe_opts po)
{
   VkAttachmentDescription att[2];
   memset(att, 0, sizeof(att));
   for (uint32_t i = 0; i < 2; i++) {
      att[i].format = VK_FORMAT_R8G8B8A8_UNORM;
      att[i].samples = i == 0 ? VK_SAMPLE_COUNT_1_BIT : samples1;
      att[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      att[i].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      att[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      att[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      att[i].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      att[i].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
   }
   /* The colour target continues from the toggle render pass. */
   att[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
   att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   att[0].initialLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   att[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   const VkImageView views[2] = {
      make_view(t->g.rt, VK_FORMAT_R8G8B8A8_UNORM, 1),
      alt_image(VK_FORMAT_R8G8B8A8_UNORM, samples1) };

   VkSubpassDescription sub[TG_SUBPASSES];
   VkAttachmentReference cref[TG_SUBPASSES][2];
   uint32_t preserve[TG_SUBPASSES][2];
   VkSubpassDependency dep[TG_SUBPASSES];
   memset(sub, 0, sizeof(sub));
   memset(dep, 0, sizeof(dep));
   for (uint32_t k = 0; k < TG_SUBPASSES; k++) {
      const uint32_t *refs = (k & 1) ? odd : even;
      uint32_t used = 0, np = 0;
      for (uint32_t i = 0; i < count; i++) {
         cref[k][i] = (VkAttachmentReference) {
            refs[i], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
         if (refs[i] != VK_ATTACHMENT_UNUSED)
            used |= 1u << refs[i];
      }
      for (uint32_t i = 0; i < 2; i++) {
         if (!(used & (1u << i)))
            preserve[k][np++] = i;
      }
      sub[k].pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
      sub[k].colorAttachmentCount = count;
      sub[k].pColorAttachments = cref[k];
      sub[k].preserveAttachmentCount = np;
      sub[k].pPreserveAttachments = preserve[k];
      dep[k].srcSubpass = k == 0 ? VK_SUBPASS_EXTERNAL : k - 1;
      dep[k].dstSubpass = k;
      dep[k].srcStageMask = k == 0 ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT :
         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
      dep[k].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
      dep[k].srcAccessMask = k == 0 ? VK_ACCESS_MEMORY_WRITE_BIT :
         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      dep[k].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
   }
   VkRenderPassCreateInfo rpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
   rpi.attachmentCount = 2;
   rpi.pAttachments = att;
   rpi.subpassCount = TG_SUBPASSES;
   rpi.pSubpasses = sub;
   rpi.dependencyCount = TG_SUBPASSES;
   rpi.pDependencies = dep;
   CHECK(vkCreateRenderPass(dev, &rpi, NULL, &a->rp));
   VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
   fi.renderPass = a->rp;
   fi.attachmentCount = 2;
   fi.pAttachments = views;
   fi.width = TG_SIZE;
   fi.height = TG_SIZE;
   fi.layers = 1;
   CHECK(vkCreateFramebuffer(dev, &fi, NULL, &a->fb));
   for (uint32_t k = 0; k < TG_SUBPASSES; k++) {
      struct tpipe_opts o = (k & 1) ? po : pe;
      o.rp = a->rp;
      o.subpass = k;
      a->pipe[k] = make_toggle_pipeline(t, vsm, &o);
   }
   a->ok = 1;
}

/* The rtunused and msmask classes (program signature fields rt_valid and
 * samples, faults 21 and 27 of the validator's differential mode).
 */
static void
toggle_init_alt(struct toggle *t, VkShaderModule vsm, VkShaderModule flat,
                VkShaderModule mrt2)
{
   const VkFrontFace ccw = VK_FRONT_FACE_COUNTER_CLOCKWISE;
   /* rtunused: colour attachments {target, own} and {target, UNUSED}: the
    * FS writes both locations, the valid render-target mask is 3 and 1.
    */
   const uint32_t both[2] = { 0, 1 }, first[2] = { 0, VK_ATTACHMENT_UNUSED };
   const struct tpipe_opts two = { .fs = mrt2, .front = ccw, .rt_count = 2 };
   toggle_init_altpass(t, &t->rtunused, VK_SAMPLE_COUNT_1_BIT, 2, both, first,
                       vsm, two, two);

   /* msmask: the target (1x) and a 4x attachment of its own (invisible),
    * both drawn with sample mask 0x5: a partial mask at 4x (discards
    * samples in the FS), the full mask of one sample at 1x.
    */
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(pdev, &props);
   if (!(props.limits.framebufferColorSampleCounts & VK_SAMPLE_COUNT_4_BIT)) {
      printf("toggle: no 4x colour attachments: msmask skipped\n");
      return;
   }
   const uint32_t one[1] = { 0 }, four[1] = { 1 };
   const struct tpipe_opts m1 = { .fs = flat, .front = ccw, .sample_mask = 0x5 };
   struct tpipe_opts m4 = m1;
   m4.samples = VK_SAMPLE_COUNT_4_BIT;
   toggle_init_altpass(t, &t->msmask, VK_SAMPLE_COUNT_4_BIT, 1, one, four,
                       vsm, m1, m4);
}

static void toggle_base_state(struct toggle *t, VkCommandBuffer cmd);
static void toggle_begin_pass(struct toggle *t, VkCommandBuffer cmd, int load);

/* rtunused, msmask: one draw per subpass of @a (outside the toggle pass). */
static void
toggle_alt_row(struct toggle *t, const struct altpass *a, VkCommandBuffer cmd,
               uint32_t row)
{
   VkClearValue cv[2];
   memset(cv, 0, sizeof(cv));
   cv[1].color.float32[3] = 1.0f;
   VkRenderPassBeginInfo bi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
   bi.renderPass = a->rp;
   bi.framebuffer = a->fb;
   bi.renderArea = (VkRect2D) { { 0, 0 }, { TG_SIZE, TG_SIZE } };
   bi.clearValueCount = 2;
   bi.pClearValues = cv;
   vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
   toggle_base_state(t, cmd);
   for (uint32_t k = 0; k < TG_SUBPASSES; k++) {
      if (k > 0)
         vkCmdNextSubpass(cmd, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, a->pipe[k]);
      vkCmdDraw(cmd, 6, 1, TG_CELL(row, k) * 6, 0);
   }
   vkCmdEndRenderPass(cmd);
}

/* The blitswz class: two 16x16 blit sources, R8G8B8A8_UNORM (no shader
 * swizzle) and B4G4R4A4_UNORM_PACK16 (sampled through a swizzle in the
 * blit program's key, g4vk_formats.c sfmt).
 */
static void
toggle_init_blit(struct toggle *t)
{
   static const VkFormat fmt[2] = {
      VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B4G4R4A4_UNORM_PACK16 };
   const uint32_t px = TG_SIZE / TG_GRID;
   const VkFormatFeatureFlags src_feat = VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                                         VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
   if (!format_has(fmt[0], src_feat) || !format_has(fmt[1], src_feat) ||
       !format_has(VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
      printf("toggle: no BLIT_SRC for the blitswz sources: blitswz skipped\n");
      return;
   }
   for (uint32_t i = 0; i < 2; i++) {
      t->blit_src[i] = make_image(fmt[i], px, px, 1,
                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT);
      void *map;
      const uint32_t bpp = i == 0 ? 4 : 2;
      VkBuffer buf = host_buffer((VkDeviceSize)px * px * bpp,
                                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &map);
      for (uint32_t p = 0; p < px * px; p++) {
         if (i == 0) {
            const uint8_t c[4] = { 255, (uint8_t)(p * 255 / (px * px)), 40, 255 };
            memcpy((uint8_t *)map + 4 * p, c, 4);
         } else {
            /* B 15:12, G 11:8, R 7:4, A 3:0: green-blue with a ramp. */
            const uint16_t c = (uint16_t)(0x0f0f | ((p * 15 / (px * px)) << 12));
            memcpy((uint8_t *)map + 2 * p, &c, 2);
         }
      }
      VkCommandBuffer cmd = cmd_begin();
      barrier(cmd, t->blit_src[i], 1, VK_IMAGE_LAYOUT_UNDEFINED,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      VkBufferImageCopy reg = { 0 };
      reg.imageSubresource = (VkImageSubresourceLayers) {
         VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
      reg.imageExtent = (VkExtent3D) { px, px, 1 };
      vkCmdCopyBufferToImage(cmd, buf, t->blit_src[i],
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
      barrier(cmd, t->blit_src[i], 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      cmd_run(cmd);
   }
   t->blit_ok = 1;
}

/* UBO classes: slot @k of a TU_SLOTS buffer, as block U of b.vert: a
 * colour of its own (@alt: another one, @black: black), no offset.
 */
static void
ubo_slot(float *base, uint32_t k, int alt, int black)
{
   float *d = base + k * (TU_STRIDE / 4);
   const float r = 0.2f + 0.05f * k, b = (k & 2) ? 0.85f : 0.25f;
   d[0] = black ? 0.0f : alt ? b : r;
   d[1] = black ? 0.0f : (k & 1) ? 0.9f : 0.3f;
   d[2] = black ? 0.0f : alt ? r : b;
   d[3] = 1.0f;
   d[4] = 0.0f;
   d[5] = 0.0f;
   d[6] = 1.0f;
   d[7] = 1.0f;
}

static void
ubo_fill(float *base, int alt, int black)
{
   for (uint32_t k = 0; k < TU_SLOTS; k++)
      ubo_slot(base, k, alt, black);
}

/* A TU_SIZE buffer with @usage in host-visible coherent memory of its own,
 * mapped, filled with ubo_fill(@alt, @black).
 */
static VkBuffer
ubo_buffer(VkBufferUsageFlags usage, int alt, int black, float **map_out)
{
   void *map;
   VkBuffer b = host_buffer(TU_SIZE, usage, &map);
   ubo_fill(map, alt, black);
   if (map_out != NULL)
      *map_out = map;
   return b;
}

/* Points binding 0 of @set at @buf (a dynamic uniform buffer of one slot,
 * or a storage buffer of all of them).
 */
static void
ubo_write_set(VkDescriptorSet set, VkBuffer buf, int storage)
{
   const VkDescriptorBufferInfo bi = { buf, 0, storage ? TU_SIZE : 32 };
   VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
   wr.dstSet = set;
   wr.dstBinding = 0;
   wr.descriptorCount = 1;
   wr.descriptorType = storage ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER :
                                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
   wr.pBufferInfo = &bi;
   vkUpdateDescriptorSets(dev, 1, &wr, 0, NULL);
}

static VkDescriptorSet
ubo_alloc_set(struct toggle *t, VkDescriptorSetLayout dsl)
{
   VkDescriptorSetAllocateInfo dai = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, t->ubo_pool, 1,
      &dsl };
   VkDescriptorSet set;
   CHECK(vkAllocateDescriptorSets(dev, &dai, &set));
   return set;
}

/* The UBO classes' objects (see the header: uboupd .. ubosec). */
static void
toggle_init_ubo(struct toggle *t, VkShaderModule vsm, VkShaderModule flat)
{
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(pdev, &props);
   if (props.limits.minUniformBufferOffsetAlignment > TU_STRIDE ||
       props.limits.minStorageBufferOffsetAlignment > TU_STRIDE) {
      fprintf(stderr, "ubo classes: offset alignment above %u\n", TU_STRIDE);
      exit(2);
   }
   const VkDescriptorSetLayoutBinding ub = {
      0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1,
      VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT };
   VkDescriptorSetLayoutCreateInfo li = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
   li.bindingCount = 1;
   li.pBindings = &ub;
   CHECK(vkCreateDescriptorSetLayout(dev, &li, NULL, &t->dyn_dsl));
   const VkDescriptorSetLayoutBinding sb = {
      0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT };
   li.pBindings = &sb;
   CHECK(vkCreateDescriptorSetLayout(dev, &li, NULL, &t->cs_dsl));

   /* The push constant range of the gfx layout: compatible for push
    * constants, so toggle_base_state's stay valid.
    */
   const VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT, 0, 32 };
   VkPipelineLayoutCreateInfo pli = {
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
   pli.setLayoutCount = 1;
   pli.pSetLayouts = &t->dyn_dsl;
   pli.pushConstantRangeCount = 1;
   pli.pPushConstantRanges = &pcr;
   CHECK(vkCreatePipelineLayout(dev, &pli, NULL, &t->dyn_layout));
   const VkPushConstantRange cpcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 32 };
   pli.pSetLayouts = &t->cs_dsl;
   pli.pPushConstantRanges = &cpcr;
   CHECK(vkCreatePipelineLayout(dev, &pli, NULL, &t->cs_layout));

   t->dyn_pipe = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .front = VK_FRONT_FACE_COUNTER_CLOCKWISE,
      .layout = t->dyn_layout });
   VkComputePipelineCreateInfo cpi = {
      VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
   cpi.stage = (VkPipelineShaderStageCreateInfo) {
      VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
   cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
   cpi.stage.module = module(cs_ubow_spv, sizeof(cs_ubow_spv));
   cpi.stage.pName = "main";
   cpi.layout = t->cs_layout;
   CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, NULL,
                                  &t->cs_pipe));

   const VkDescriptorPoolSize sizes[2] = {
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 8 + TG_GRID },
      { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 + TG_GRID },
   };
   VkDescriptorPoolCreateInfo dpi = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
   dpi.maxSets = 10 + 2 * TG_GRID;
   dpi.poolSizeCount = 2;
   dpi.pPoolSizes = sizes;
   CHECK(vkCreateDescriptorPool(dev, &dpi, NULL, &t->ubo_pool));

   const VkBufferUsageFlags u = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
   const VkBufferUsageFlags dst = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   /* uboupd: every slot black until vkCmdUpdateBuffer writes slot 0. */
   t->upd_buf = ubo_buffer(u | dst, 0, 1, NULL);
   /* ubocopy: black until the copy from copy_src; copy_wipe (black) is
    * copied over it after the row's draws.
    */
   t->copy_buf = ubo_buffer(u | dst, 0, 1, NULL);
   t->copy_src = ubo_buffer(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0, 0, NULL);
   t->copy_wipe = ubo_buffer(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 0, 1, NULL);
   t->map_buf = ubo_buffer(u, 0, 1, &t->map_ptr);
   t->dyn_buf = ubo_buffer(u, 0, 0, NULL);
   t->sec_buf = ubo_buffer(u, 1, 1, &t->sec_ptr);
   t->upd_set = ubo_alloc_set(t, t->dyn_dsl);
   t->copy_set = ubo_alloc_set(t, t->dyn_dsl);
   t->map_set = ubo_alloc_set(t, t->dyn_dsl);
   t->dyn_set = ubo_alloc_set(t, t->dyn_dsl);
   t->sec_set = ubo_alloc_set(t, t->dyn_dsl);
   ubo_write_set(t->upd_set, t->upd_buf, 0);
   ubo_write_set(t->copy_set, t->copy_buf, 0);
   ubo_write_set(t->map_set, t->map_buf, 0);
   ubo_write_set(t->dyn_set, t->dyn_buf, 0);
   ubo_write_set(t->sec_set, t->sec_buf, 0);

   /* ubocomp: a uniform-only buffer and a storage buffer over the same
    * memory, both bound before any recording; black.
    */
   VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
   bi.size = TU_SIZE;
   bi.usage = u;
   CHECK(vkCreateBuffer(dev, &bi, NULL, &t->comp_u));
   bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
   CHECK(vkCreateBuffer(dev, &bi, NULL, &t->comp_s));
   VkMemoryRequirements ru, rs;
   vkGetBufferMemoryRequirements(dev, t->comp_u, &ru);
   vkGetBufferMemoryRequirements(dev, t->comp_s, &rs);
   t->ubo_mem_type = mem_type(ru.memoryTypeBits & rs.memoryTypeBits,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                              VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   VkMemoryAllocateInfo ai = {
      VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL,
      ru.size > rs.size ? ru.size : rs.size, t->ubo_mem_type };
   VkDeviceMemory m;
   CHECK(vkAllocateMemory(dev, &ai, NULL, &m));
   CHECK(vkBindBufferMemory(dev, t->comp_u, m, 0));
   CHECK(vkBindBufferMemory(dev, t->comp_s, m, 0));
   void *map;
   CHECK(vkMapMemory(dev, m, 0, VK_WHOLE_SIZE, 0, &map));
   ubo_fill(map, 0, 1);
   t->comp_set = ubo_alloc_set(t, t->dyn_dsl);
   t->comp_cset = ubo_alloc_set(t, t->cs_dsl);
   ubo_write_set(t->comp_set, t->comp_u, 0);
   ubo_write_set(t->comp_cset, t->comp_s, 1);

   for (uint32_t r = 0; r < TG_GRID; r++) {
      t->late_set[r] = ubo_alloc_set(t, t->dyn_dsl);
      t->late_cset[r] = ubo_alloc_set(t, t->cs_dsl);
   }
}

static void
toggle_init(struct toggle *t)
{
   struct gfx *g = &t->g;
   gfx_init(g, TG_SIZE, TG_SIZE, 0, 1);
   VkImageView rtv = make_view(g->rt, VK_FORMAT_R8G8B8A8_UNORM, 1);

   /* Depth/stencil: D24S8 if it can be an attachment, else D32S8, else
    * D16 without the stencil class.
    */
   static const VkFormat cand[3] = {
      VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT,
      VK_FORMAT_D16_UNORM };
   VkFormat dfmt = VK_FORMAT_UNDEFINED;
   for (uint32_t i = 0; i < 3 && dfmt == VK_FORMAT_UNDEFINED; i++) {
      VkFormatProperties fp;
      vkGetPhysicalDeviceFormatProperties(pdev, cand[i], &fp);
      if (fp.optimalTilingFeatures &
          VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
         dfmt = cand[i];
   }
   if (dfmt == VK_FORMAT_UNDEFINED) {
      fprintf(stderr, "no depth/stencil attachment format\n");
      exit(2);
   }
   t->has_stencil = dfmt != VK_FORMAT_D16_UNORM;
   /* Depth bias: the cleared depth is 0.01; the constant factor is in
    * units of the minimum resolvable difference r (2^-24 for D24, 2^-16
    * for D16; for D32_SFLOAT r depends on the primitive's exponent, which
    * at z = 0 is not useful, so the factor is a plain large number).  "on"
    * moves z = 0 to about 0.02 (fails LESS), the clamp holds it at 0.005
    * (passes).
    */
   const float r = dfmt == VK_FORMAT_D24_UNORM_S8_UINT ? 1.0f / 16777216.0f :
                   dfmt == VK_FORMAT_D16_UNORM ? 1.0f / 65536.0f :
                   1.0f / 8388608.0f;
   t->clear_depth = 0.01f;
   t->bias_on = 0.02f / r;
   t->bias_clamp = enabled_features.depthBiasClamp ? 0.005f : 0.0f;
   VkImage dimg = make_image(dfmt, TG_SIZE, TG_SIZE, 1,
                             VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
   VkImageViewCreateInfo dvi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
   dvi.image = dimg;
   dvi.viewType = VK_IMAGE_VIEW_TYPE_2D;
   dvi.format = dfmt;
   dvi.subresourceRange = (VkImageSubresourceRange) {
      VK_IMAGE_ASPECT_DEPTH_BIT |
         (t->has_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0), 0, 1, 0, 1 };
   VkImageView dv;
   CHECK(vkCreateImageView(dev, &dvi, NULL, &dv));
   printf("toggle: depth/stencil format %d%s, depth bias %g, clamp %g\n",
          dfmt, t->has_stencil ? "" : " (no stencil: stencil class skipped)",
          t->bias_on, t->bias_clamp);

   VkAttachmentDescription att[2] = { { 0 }, { 0 } };
   att[0].format = VK_FORMAT_R8G8B8A8_UNORM;
   att[0].samples = VK_SAMPLE_COUNT_1_BIT;
   att[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
   att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
   att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
   att[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   att[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   att[1].format = dfmt;
   att[1].samples = VK_SAMPLE_COUNT_1_BIT;
   att[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
   /* Stored: the subpass and blitswz rows end the pass and continue in
    * rp_load.
    */
   att[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
   att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
   att[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   att[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
   const VkAttachmentReference cref = {
      0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   const VkAttachmentReference dref = {
      1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
   VkSubpassDescription sub = { 0 };
   sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
   sub.colorAttachmentCount = 1;
   sub.pColorAttachments = &cref;
   sub.pDepthStencilAttachment = &dref;
   VkRenderPassCreateInfo rpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
   rpi.attachmentCount = 2;
   rpi.pAttachments = att;
   rpi.subpassCount = 1;
   rpi.pSubpasses = &sub;
   CHECK(vkCreateRenderPass(dev, &rpi, NULL, &t->rp));
   /* The same pass continuing where an earlier instance stopped. */
   att[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
   att[0].initialLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   att[1].loadOp = att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
   att[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
   CHECK(vkCreateRenderPass(dev, &rpi, NULL, &t->rp_load));
   const VkImageView views[2] = { rtv, dv };
   VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
   fi.renderPass = t->rp;
   fi.attachmentCount = 2;
   fi.pAttachments = views;
   fi.width = TG_SIZE;
   fi.height = TG_SIZE;
   fi.layers = 1;
   CHECK(vkCreateFramebuffer(dev, &fi, NULL, &t->fb));

   VkShaderModule vsm = module(vs_spv, sizeof(vs_spv));
   VkShaderModule flat = module(fs_flat_spv, sizeof(fs_flat_spv));
   VkShaderModule tex = module(fs_tex_spv, sizeof(fs_tex_spv));
   const VkFrontFace ccw = VK_FRONT_FACE_COUNTER_CLOCKWISE;
   t->base = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .front = ccw });
   t->blendc = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .blend_const = 1, .front = ccw });
   t->bias = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .depth_bias = 1, .front = ccw });
   t->stencil = t->has_stencil ?
      make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
         .fs = flat, .stencil = 1, .front = ccw }) : VK_NULL_HANDLE;
   t->stencil_mask = t->has_stencil ?
      make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
         .fs = flat, .stencil = 1, .front = ccw, .dyn_compare_mask = 1 }) :
      VK_NULL_HANDLE;
   t->tex = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = tex, .front = ccw });
   t->cull_ccw = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .cull = VK_CULL_MODE_BACK_BIT, .front = ccw });
   t->cull_cw = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .cull = VK_CULL_MODE_BACK_BIT,
      .front = VK_FRONT_FACE_CLOCKWISE });

   /* Program classes: each pipeline differs from its neighbour in the
    * class's cycle in one signature input.
    */
   VkShaderModule vps_m = module(vs_ps_spv, sizeof(vs_ps_spv));
   VkShaderModule vs2_m = module(vs2_spv, sizeof(vs2_spv));
   VkShaderModule flat2_m = module(fs_flat2_spv, sizeof(fs_flat2_spv));
   /* stenciltest: reference 6 in the row against the cleared 5, so EQUAL
    * fails, NOT_EQUAL passes; base, test (write mask 0), test (write mask
    * 0xff, REPLACE).  The write is made visible by a probe draw of the
    * same cell with the EQUAL pipeline in another colour (toggle_draw):
    * it passes only where 6 was written.
    */
   if (t->has_stencil) {
      t->st_fail = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
         .fs = flat, .front = ccw, .stencil = 1 });
      t->st_write = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
         .fs = flat, .front = ccw, .stencil = 1,
         .stencil_op = VK_COMPARE_OP_NOT_EQUAL, .stencil_write = 0xff,
         .stencil_pass = VK_STENCIL_OP_REPLACE });
   }
   /* depthtest: base, test GREATER (fails against 0.01), test ALWAYS with
    * depth writes (drawn), and a probe of the written cell with
    * GREATER_OR_EQUAL (passes only where 0 was written over 0.01).
    */
   t->dt_fail = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .front = ccw, .depth = 1,
      .depth_op = VK_COMPARE_OP_GREATER });
   t->dt_write = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .front = ccw, .depth = 1,
      .depth_op = VK_COMPARE_OP_ALWAYS, .depth_write = 1 });
   t->dt_probe = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .front = ccw, .depth = 1,
      .depth_op = VK_COMPARE_OP_GREATER_OR_EQUAL });
   t->cull_fab = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .front = ccw, .cull = VK_CULL_MODE_FRONT_AND_BACK });
   t->smask0 = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .front = ccw, .sample_mask_zero = 1 });
   t->a2c = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .front = ccw, .alpha_to_coverage = 1 });
   /* statskill: z = 0 passes LESS against the cleared 0.01. */
   t->a2c_depth = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .front = ccw, .alpha_to_coverage = 1, .depth = 1,
      .depth_op = VK_COMPARE_OP_LESS });
   t->flat2 = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat2_m, .front = ccw });
   t->vs2 = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = flat, .vs = vs2_m, .front = ccw });
   t->uvcol = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
      .fs = module(fs_uvcol_spv, sizeof(fs_uvcol_spv)), .front = ccw });
   static const VkPrimitiveTopology topo[3] = {
      VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
      VK_PRIMITIVE_TOPOLOGY_POINT_LIST };
   for (uint32_t i = 0; i < 3; i++)
      t->prim[i] = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
         .fs = flat, .vs = vps_m, .front = ccw, .topology = topo[i] });
   t->nonsolid = enabled_features.fillModeNonSolid;
   if (t->nonsolid) {
      static const VkPolygonMode pm[3] = {
         VK_POLYGON_MODE_FILL, VK_POLYGON_MODE_LINE, VK_POLYGON_MODE_POINT };
      for (uint32_t i = 0; i < 3; i++)
         t->poly[i] = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
            .fs = flat, .vs = vps_m, .front = ccw, .polygon = pm[i] });
      /* Unfilled triangles go through the CLIP kernel, which culls by
       * winding and applies the depth bias itself.
       */
      t->biasline = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
         .fs = flat, .front = ccw, .polygon = VK_POLYGON_MODE_LINE,
         .depth_bias = 1 });
      static const struct { VkCullModeFlags cull; VkFrontFace front; } cl[5] = {
         { VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE },
         { VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_COUNTER_CLOCKWISE },
         { VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_CLOCKWISE },
         { VK_CULL_MODE_FRONT_BIT, VK_FRONT_FACE_CLOCKWISE },
         { VK_CULL_MODE_FRONT_AND_BACK, VK_FRONT_FACE_CLOCKWISE },
      };
      for (uint32_t i = 0; i < 5; i++)
         t->cull_line[i] = make_toggle_pipeline(t, vsm, &(struct tpipe_opts) {
            .fs = flat, .polygon = VK_POLYGON_MODE_LINE, .cull = cl[i].cull,
            .front = cl[i].front });
   } else {
      printf("toggle: no fillModeNonSolid: polymode, biasline, cullline, "
             "flipline skipped\n");
   }
   VkQueryPoolCreateInfo qpi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
   qpi.queryType = VK_QUERY_TYPE_OCCLUSION;
   qpi.queryCount = TG_CELLS;
   CHECK(vkCreateQueryPool(dev, &qpi, NULL, &t->queries));
   toggle_init_subpass(t, vsm, flat, dfmt);
   toggle_init_blit(t);
   toggle_init_alt(t, vsm, flat, module(fs_mrt2_spv, sizeof(fs_mrt2_spv)));

   t->vb[0] = toggle_vb(0.1f);
   t->vb[1] = toggle_vb(0.25f);
   void *map;
   /* uint16: the quad at offset 0, the first triangle at offset 12. */
   t->ib16 = host_buffer(24, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &map);
   const uint16_t i16[12] = { 0, 1, 2, 3, 4, 5, 0, 1, 2, 0, 0, 0 };
   memcpy(map, i16, sizeof(i16));
   /* uint32: the second triangle. */
   t->ib32 = host_buffer(24, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &map);
   const uint32_t i32[6] = { 3, 4, 5, 3, 4, 5 };
   memcpy(map, i32, sizeof(i32));
   t->indirect = host_buffer(TG_CELLS * sizeof(VkDrawIndirectCommand),
                             VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, &map);
   VkDrawIndirectCommand *ic = map;
   for (uint32_t c = 0; c < TG_CELLS; c++)
      ic[c] = (VkDrawIndirectCommand) { 6, 1, c * 6, 0 };
   toggle_init_sets(t);
   toggle_init_samplers(t, vsm, tex);
   toggle_init_ubo(t, vsm, flat);
}

static void
toggle_base_state(struct toggle *t, VkCommandBuffer cmd)
{
   const VkDeviceSize zero = 0;
   const VkViewport vp = { 0, 0, TG_SIZE, TG_SIZE, 0.0f, 1.0f };
   const VkRect2D sc = { { 0, 0 }, { TG_SIZE, TG_SIZE } };
   const float white[4] = { 1, 1, 1, 1 };
   const float pc[8] = { 1, 1, 0, 0, 1, 1, 1, 1 };
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->base);
   vkCmdSetViewport(cmd, 0, 1, &vp);
   vkCmdSetScissor(cmd, 0, 1, &sc);
   vkCmdSetBlendConstants(cmd, white);
   vkCmdSetDepthBias(cmd, 0.0f, 0.0f, 0.0f);
   vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 5);
   vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->g.layout,
                           0, 1, &t->g.sets[0], 0, NULL);
   vkCmdPushConstants(cmd, t->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pc);
   vkCmdBindVertexBuffers(cmd, 0, 1, &t->vb[0], &zero);
}

/* Draw @k of a row of class @cls into cell @cell: the class's state for
 * value k (cycling), then the draw.
 */
static void
toggle_draw(struct toggle *t, VkCommandBuffer cmd, int cls, uint32_t k,
            uint32_t cell)
{
   const uint32_t first = cell * 6;
   int indexed = 0, indirect = 0, query = 0;
   switch (cls) {
   case T_VIEWPORT: {
      const VkViewport vps[3] = {
         { 0, 0, TG_SIZE, TG_SIZE, 0.0f, 1.0f },
         { 16, 16, TG_SIZE - 32, TG_SIZE - 32, 0.0f, 1.0f },
         { 0, TG_SIZE, TG_SIZE, -(float)TG_SIZE, 0.0f, 1.0f },   /* flip */
      };
      vkCmdSetViewport(cmd, 0, 1, &vps[k % 3]);
      break;
   }
   case T_SCISSOR: {
      const VkRect2D scs[3] = {
         { { 0, 0 }, { TG_SIZE, TG_SIZE } },
         { { 0, 0 }, { TG_SIZE / 2, TG_SIZE } },
         { { 0, 0 }, { TG_SIZE, TG_SIZE / 4 } },
      };
      vkCmdSetScissor(cmd, 0, 1, &scs[k % 3]);
      break;
   }
   case T_BLENDCONST: {
      const float cs[3][4] = {
         { 1, 0.2f, 0.2f, 1 }, { 0.2f, 1, 0.2f, 1 }, { 0.2f, 0.2f, 1, 1 } };
      if (k == 0)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->blendc);
      vkCmdSetBlendConstants(cmd, cs[k % 3]);
      break;
   }
   case T_BIAS: {
      /* off (drawn), on (fails the depth test), on and clamped (drawn if
       * depthBiasClamp is supported).
       */
      if (k == 0)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->bias);
      const uint32_t m = k % 3;
      vkCmdSetDepthBias(cmd, m == 0 ? 0.0f : t->bias_on,
                        m == 2 ? t->bias_clamp : 0.0f, 0.0f);
      break;
   }
   case T_PC: {
      float pc[8] = { 1, 1, 0, 0, 1, 1, 1, 1 };
      pc[4 + k % 3] = 0.2f;
      vkCmdPushConstants(cmd, t->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32,
                         pc);
      break;
   }
   case T_VB: {
      /* (buffer, offset): quad, triangle, inset quad, inset triangle. */
      const VkDeviceSize off = (k & 1) ? TG_REGION_B : 0;
      vkCmdBindVertexBuffers(cmd, 0, 1, &t->vb[(k >> 1) & 1], &off);
      break;
   }
   case T_IB:
      switch (k % 3) {
      case 0: vkCmdBindIndexBuffer(cmd, t->ib16, 0, VK_INDEX_TYPE_UINT16); break;
      case 1: vkCmdBindIndexBuffer(cmd, t->ib16, 12, VK_INDEX_TYPE_UINT16); break;
      default: vkCmdBindIndexBuffer(cmd, t->ib32, 0, VK_INDEX_TYPE_UINT32); break;
      }
      indexed = 1;
      break;
   case T_DESC:
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              t->g.layout, 0, 1, &t->g.sets[k & 1], 0, NULL);
      break;
   case T_PIPE:
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                        (k & 1) ? t->tex : t->base);
      break;
   case T_STENCIL:
      /* Stencil cleared to 5, test EQUAL: 5 drawn, 6 not. */
      if (t->stencil == VK_NULL_HANDLE)
         break;
      if (k == 0)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->stencil);
      vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                               (k & 1) ? 6 : 5);
      break;
   case T_CULL: {
      /* No culling, back faces with CCW front, back faces with CW front:
       * exactly one of the last two culls the cell.
       */
      const VkPipeline p[3] = { t->base, t->cull_ccw, t->cull_cw };
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p[k % 3]);
      break;
   }
   case T_CLEAR:
      /* Every other draw: an internal clear draw of the cell first. */
      if (k & 1) {
         const uint32_t cx = cell % TG_GRID, cy = cell / TG_GRID;
         const uint32_t px = TG_SIZE / TG_GRID;
         const VkClearAttachment ca = {
            VK_IMAGE_ASPECT_COLOR_BIT, 0,
            { .color = { .float32 = { (k & 2) ? 1.0f : 0.0f, 0.5f,
                                      (k & 2) ? 0.0f : 1.0f, 1.0f } } } };
         const VkClearRect cr = {
            { { cx * px, cy * px }, { px, px } }, 0, 1 };
         vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
      }
      break;
   case T_INDIRECT: {
      /* Every other draw indirect (a new execbuf segment in g4vk), and the
       * tint changes with every draw.
       */
      float pc[8] = { 1, 1, 0, 0, 1, 1, 1, 1 };
      pc[4 + k % 3] = 0.3f;
      vkCmdPushConstants(cmd, t->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32,
                         pc);
      indirect = k & 1;
      break;
   }
   case T_DESCALT:
      /* Textures A B C A: sets 0 and 3 differ in identity only. */
      if (k == 0)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->tex);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              t->g.layout, 0, 1, &t->alt[k % 4], 0, NULL);
      break;
   case T_DESCUPD:
      /* Outside valid usage (see the header): the set was bound earlier
       * in this recording.  Even draws rewrite its texture (A, B, C in
       * turn), odd draws only bind it again.
       */
      if (k == 0)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->tex);
      if ((k & 1) == 0)
         toggle_write_tex(t, t->upd, t->upd_tex[(k / 2) % 3]);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              t->g.layout, 0, 1, &t->upd, 0, NULL);
      break;
   case T_REDUND: {
      /* Every state of the base set again (pipeline, dynamic state, set,
       * push constants, vertex buffer: nothing changes), then one change
       * every fourth draw, in turn: the tint, an inset viewport, region B
       * of the vertex buffer.  The next draw's base state undoes it; the
       * two draws after that change nothing.
       */
      toggle_base_state(t, cmd);
      switch (k % 4 != 3 ? 0 : 1 + (k / 4) % 3) {
      case 1: {
         const float tint[4] = { 1, 0.3f, 0.3f, 1 };
         vkCmdPushConstants(cmd, t->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 16,
                            16, tint);
         break;
      }
      case 2: {
         const VkViewport vp = { 16, 16, TG_SIZE - 32, TG_SIZE - 32, 0, 1 };
         vkCmdSetViewport(cmd, 0, 1, &vp);
         break;
      }
      case 3: {
         const VkDeviceSize off = TG_REGION_B;
         vkCmdBindVertexBuffers(cmd, 0, 1, &t->vb[0], &off);
         break;
      }
      default:
         break;
      }
      break;
   }
   case T_STENCILMASK: {
      /* Stencil cleared to 5, reference 6, test EQUAL under a dynamic
       * compare mask: 0xff fails, 0x04 passes (both 4), 0x01 fails.
       */
      if (t->stencil_mask == VK_NULL_HANDLE)
         break;
      if (k == 0) {
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                           t->stencil_mask);
         vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 6);
      }
      static const uint32_t masks[3] = { 0xff, 0x04, 0x01 };
      vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                                 masks[k % 3]);
      break;
   }
   case T_PCPART: {
      /* Partial push constant updates: a tint channel, two at once, the
       * scale again unchanged (bytes 0..7), the whole tint back.
       */
      switch (k % 4) {
      case 0: {
         const float r = 0.25f;
         vkCmdPushConstants(cmd, t->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 16,
                            4, &r);
         break;
      }
      case 1: {
         const float gb[2] = { 0.5f, 0.25f };
         vkCmdPushConstants(cmd, t->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 20,
                            8, gb);
         break;
      }
      case 2: {
         const float scale[2] = { 1, 1 };
         vkCmdPushConstants(cmd, t->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 0,
                            8, scale);
         break;
      }
      default: {
         const float white[4] = { 1, 1, 1, 1 };
         vkCmdPushConstants(cmd, t->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 16,
                            16, white);
         break;
      }
      }
      break;
   }
   case T_PLACED:
      /* Before the second draw of the row: the row's first draw (base
       * state) is recorded with its program and kernel objects at their
       * presumed offsets; a separate command buffer with the same pipeline
       * and state, executed now, places them, so this draw (nothing
       * changed) follows state packed with addresses that are no longer
       * the objects' latest.  That command buffer clears the target and
       * draws cell 0; this one clears it again when it executes.
       */
      if (k == 1) {
         VkCommandBuffer side = cmd_begin();
         toggle_begin_pass(t, side, 0);
         toggle_base_state(t, side);
         vkCmdDraw(side, 6, 1, 0, 0);
         vkCmdEndRenderPass(side);
         cmd_run(side);
      }
      break;

   case T_PIPEDYN:
      /* Pipeline binds against dynamic state set in between (g4vk skips
       * or narrows the copy of a pipeline's static state when it is in
       * force).  Stencil cleared to 5, reference 6, test EQUAL.  Even
       * draws: the pipeline with a dynamic compare mask, mask 0x04
       * (passes, drawn).  Odd draws: the same, then the pipeline with the
       * static mask 0xff bound again without a draw in between (fails:
       * its static mask is in force again).
       */
      if (t->stencil_mask == VK_NULL_HANDLE)
         break;
      if (k == 0)
         vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 6);
      if (k & 1)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->stencil);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->stencil_mask);
      vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0x04);
      if (k & 1)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->stencil);
      break;

   /* Program classes. */
   case T_STENCILTEST: {
      /* Reference 6: base drawn, EQUAL fails, NOT_EQUAL (writing) drawn. */
      if (!t->has_stencil)
         break;
      if (k == 0)
         vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 6);
      const VkPipeline p[3] = { t->base, t->st_fail, t->st_write };
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p[k % 3]);
      break;
   }
   case T_DEPTHTEST: {
      /* Base drawn, test GREATER fails, test ALWAYS with writes drawn. */
      const VkPipeline p[3] = { t->base, t->dt_fail, t->dt_write };
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p[k % 3]);
      break;
   }
   case T_BIASLINE: {
      /* Unfilled triangles with depth bias: the CLIP kernel adds the
       * offset, from the bias factors and the viewport.  Each step
       * changes one of them.
       */
      if (!t->nonsolid)
         break;
      if (k == 0)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->biasline);
      const uint32_t s = k % 8;
      vkCmdSetDepthBias(cmd, s >= 1 ? t->bias_on : 0.0f,
                        s >= 2 ? t->bias_clamp : 0.0f, s >= 3 ? 1.0f : 0.0f);
      VkViewport vp = { 0, 0, TG_SIZE, TG_SIZE, 0.0f, 1.0f };
      if (s >= 4)
         vp.maxDepth = 0.5f;
      if (s >= 5)
         vp.minDepth = 0.25f;
      if (s >= 6)
         vp.width = TG_SIZE / 2;
      if (s >= 7)
         vp.height = TG_SIZE / 2;
      vkCmdSetViewport(cmd, 0, 1, &vp);
      break;
   }
   case T_POLYMODE:
      if (t->nonsolid)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->poly[k % 3]);
      break;
   case T_CULLFB:
      /* No culling, then FRONT_AND_BACK (the CLIP kernel rejects all). */
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                        (k & 1) ? t->cull_fab : t->base);
      break;
   case T_CULLLINE:
      /* Unfilled: cull none, back (CCW front), back (CW front), front,
       * front and back: one input per step.
       */
      if (t->nonsolid)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                           t->cull_line[k % 5]);
      break;
   case T_FLIPLINE: {
      /* Unfilled, back faces culled; a negative viewport height flips the
       * winding the CLIP kernel sees.
       */
      if (!t->nonsolid)
         break;
      if (k == 0)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                           t->cull_line[1]);
      const VkViewport vps[2] = {
         { 0, 0, TG_SIZE, TG_SIZE, 0.0f, 1.0f },
         { 0, TG_SIZE, TG_SIZE, -(float)TG_SIZE, 0.0f, 1.0f },
      };
      vkCmdSetViewport(cmd, 0, 1, &vps[k & 1]);
      break;
   }
   case T_SAMPLEMASK: {
      /* Alpha 0.3: base drawn, sample mask 0 drawn nowhere, base, alpha to
       * coverage drawn nowhere (one sample, alpha below one half).
       */
      if (k == 0) {
         const float pc[8] = { 1, 1, 0, 0, 1, 1, 1, 0.3f };
         vkCmdPushConstants(cmd, t->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 0,
                            32, pc);
      }
      const VkPipeline p[4] = { t->base, t->smask0, t->base, t->a2c };
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p[k % 4]);
      break;
   }
   case T_STATS:
      /* Every other draw inside an occlusion query (the WM statistics
       * workaround in the FS key).  No visible effect.
       */
      query = k & 1;
      break;
   case T_STATSKILL:
      /* As stats, with an FS that kills (alpha to coverage, alpha 0.6:
       * drawn) under the depth test: the windower statistics workaround
       * of a promoted early-depth kill (elk_fs_thread_payload.cpp) is then
       * in the WM kernel, so the occlusion query selects another program.
       */
      if (k == 0) {
         const float pc[8] = { 1, 1, 0, 0, 1, 1, 1, 0.6f };
         vkCmdPushConstants(cmd, t->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 0,
                            32, pc);
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->a2c_depth);
      }
      query = k & 1;
      break;
   case T_PRIM:
      /* Triangles, lines, points of the same six vertices. */
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->prim[k % 3]);
      break;
   case T_FSSWAP:
      /* Two fragment shaders without descriptors (colour channels
       * rotated).
       */
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                        (k & 1) ? t->flat2 : t->base);
      break;
   case T_VSSWAP:
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                        (k & 1) ? t->vs2 : t->base);
      break;
   case T_FSLINK:
      /* b.vert with flat.frag (vcol only) and uvcol.frag (vuv and vcol):
       * on g4vk the VS variant drops vuv for the first only; vcol is
       * draw-uniform (UBO * push constants) and read flat by both.
       */
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                        (k & 1) ? t->uvcol : t->base);
      break;

   /* Sampler classes (toggle_init_samplers). */
   case T_SAMPSWAP:
      /* Texture A with samplers A, L0, L4, A2 (A2 has A's contents). */
      if (k == 0)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->tex);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              t->g.layout, 0, 1, &t->ss_swap[k % 4], 0, NULL);
      break;
   case T_SAMPBORDER:
      /* White border, black border, clamp to edge, white border (another
       * object): the second differs from the first in the border colour
       * alone.
       */
      if (k == 0)
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->tex);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              t->g.layout, 0, 1, &t->ss_border[k % 4], 0,
                              NULL);
      break;
   case T_SAMPCOUNT:
      /* One sampler (fs_tex), four (fs_tex4), over two sets whose first
       * samplers differ.
       */
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                        (k & 1) ? t->tex4 : t->tex);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              t->g.layout, 0, 1, &t->ss_count[(k >> 1) & 1], 0,
                              NULL);
      break;
   case T_SAMPIMM:
      /* Immutable A, L4, A2, then A from the set. */
      if (k % 4 == 3) {
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->tex);
         vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 t->g.layout, 0, 1, &t->ss_swap[0], 0, NULL);
      } else {
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                           t->imm[k % 4]);
         vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 t->imm_layout[k % 4], 0, 1,
                                 &t->ss_imm[k % 4], 0, NULL);
      }
      break;
   case T_SAMPSEP:
      /* Combined (A, A), then separate (A, A), (B, L0), (A, A2). */
      if (k % 4 == 0) {
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->tex);
         vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 t->g.layout, 0, 1, &t->ss_swap[0], 0, NULL);
      } else {
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->sep);
         vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 t->sep_layout, 0, 1, &t->ss_sep[k % 4 - 1], 0,
                                 NULL);
      }
      break;
   default:
      break;
   }
   if (query)
      vkCmdBeginQuery(cmd, t->queries, cell, 0);
   if (indexed)
      vkCmdDrawIndexed(cmd, 6, 1, 0, (int32_t)first, 0);
   else if (indirect)
      vkCmdDrawIndirect(cmd, t->indirect,
                        cell * sizeof(VkDrawIndirectCommand), 1,
                        sizeof(VkDrawIndirectCommand));
   else
      vkCmdDraw(cmd, 6, 1, first, 0);
   if (query)
      vkCmdEndQuery(cmd, t->queries, cell);

   /* The probe of a stencil or depth write: the same cell again, green,
    * drawn only where the write happened.
    */
   VkPipeline probe = VK_NULL_HANDLE;
   if (cls == T_STENCILTEST && t->has_stencil && k % 3 == 2)
      probe = t->st_fail;
   if (cls == T_DEPTHTEST && k % 3 == 2)
      probe = t->dt_probe;
   if (probe != VK_NULL_HANDLE) {
      const float green[4] = { 0.3f, 1.0f, 0.3f, 1.0f }, white[4] = { 1, 1, 1, 1 };
      vkCmdPushConstants(cmd, t->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 16, 16,
                         green);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, probe);
      vkCmdDraw(cmd, 6, 1, first, 0);
      vkCmdPushConstants(cmd, t->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 16, 16,
                         white);
   }
}

/* The toggle render pass, clearing (@load 0) or continuing (@load 1). */
static void
toggle_begin_pass(struct toggle *t, VkCommandBuffer cmd, int load)
{
   VkClearValue cv[2];
   memset(cv, 0, sizeof(cv));
   cv[0].color.float32[0] = cv[0].color.float32[1] =
      cv[0].color.float32[2] = 0.1f;
   cv[0].color.float32[3] = 1.0f;
   cv[1].depthStencil.depth = t->clear_depth;
   cv[1].depthStencil.stencil = 5;
   VkRenderPassBeginInfo bi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
   bi.renderPass = load ? t->rp_load : t->rp;
   bi.framebuffer = t->fb;
   bi.renderArea = (VkRect2D) { { 0, 0 }, { TG_SIZE, TG_SIZE } };
   bi.clearValueCount = 2;
   bi.pClearValues = cv;
   vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
}

/* subpass: one draw per subpass of rp_sub (outside the toggle pass). */
static void
toggle_subpass_row(struct toggle *t, VkCommandBuffer cmd, uint32_t row)
{
   VkClearValue cv[SA_COUNT];
   memset(cv, 0, sizeof(cv));
   for (uint32_t a = 0; a < SA_COUNT; a++) {
      cv[a].depthStencil.depth = t->clear_depth;
      cv[a].depthStencil.stencil = 5;
   }
   cv[SA_MS].color.float32[3] = 1.0f;
   VkRenderPassBeginInfo bi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
   bi.renderPass = t->rp_sub;
   bi.framebuffer = t->fb_sub;
   bi.renderArea = (VkRect2D) { { 0, 0 }, { TG_SIZE, TG_SIZE } };
   bi.clearValueCount = SA_COUNT;
   bi.pClearValues = cv;
   vkCmdBeginRenderPass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
   toggle_base_state(t, cmd);
   /* Small enough that biased lines still pass LESS with D24. */
   vkCmdSetDepthBias(cmd, 4.0f, 0.0f, 0.0f);
   for (uint32_t k = 0; k < TG_SUBPASSES; k++) {
      if (k > 0)
         vkCmdNextSubpass(cmd, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->sub_pipe[k]);
      vkCmdDraw(cmd, 6, 1, (row * TG_GRID + k) * 6, 0);
   }
   vkCmdEndRenderPass(cmd);
}

/* blitswz: application draws (even cells) and blits from the two sources
 * in turn (odd cells), each blit an internal textured draw of g4vk.
 */
static void
toggle_blit_row(struct toggle *t, VkCommandBuffer cmd, uint32_t row)
{
   const int32_t px = TG_SIZE / TG_GRID;
   for (uint32_t k = 0; k < TG_GRID; k++) {
      const uint32_t cell = row * TG_GRID + k;
      if ((k & 1) == 0) {
         toggle_begin_pass(t, cmd, 1);
         toggle_base_state(t, cmd);
         vkCmdDraw(cmd, 6, 1, cell * 6, 0);
         vkCmdEndRenderPass(cmd);
         continue;
      }
      barrier(cmd, t->g.rt, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      /* The cell in the target: y up in NDC is y down in the image. */
      const int32_t x0 = (int32_t)(cell % TG_GRID) * px;
      const int32_t y0 = (int32_t)(cell / TG_GRID) * px;
      VkImageBlit b = { 0 };
      b.srcSubresource = (VkImageSubresourceLayers) {
         VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
      b.srcOffsets[1] = (VkOffset3D) { px, px, 1 };
      b.dstSubresource = b.srcSubresource;
      b.dstOffsets[0] = (VkOffset3D) { x0 + 2, y0 + 2, 0 };
      b.dstOffsets[1] = (VkOffset3D) { x0 + px - 2, y0 + px - 2, 1 };
      vkCmdBlitImage(cmd, t->blit_src[(k / 2) & 1],
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->g.rt,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                     VK_FILTER_NEAREST);
      barrier(cmd, t->g.rt, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   }
}

/* UBO classes: every earlier access before every later one (outside a
 * render pass).
 */
static void
ubo_barrier(VkCommandBuffer cmd)
{
   VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
   mb.srcAccessMask = 0x1ffff;
   mb.dstAccessMask = 0x1ffff;
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL,
                        0, NULL);
}

/* The compute pipeline writes @count slots from @slot: colour @rgb (green
 * scaled by the slot), or black.
 */
static void
ubo_compute(struct toggle *t, VkCommandBuffer cmd, VkDescriptorSet cset,
            uint32_t slot, uint32_t count, float r, float g, float b)
{
   const struct { float color[4]; uint32_t slot, pad[3]; } pc = {
      { r, g, b, 1.0f }, slot, { 0, 0, 0 } };
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, t->cs_pipe);
   vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, t->cs_layout, 0,
                           1, &cset, 0, NULL);
   vkCmdPushConstants(cmd, t->cs_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                      sizeof(pc), &pc);
   vkCmdDispatch(cmd, count, 1, 1);
}

/* Draw @k of a UBO row: b.vert's block U at slot @slot of @set. */
static void
ubo_draw(struct toggle *t, VkCommandBuffer cmd, VkDescriptorSet set,
         uint32_t slot, uint32_t cell)
{
   const uint32_t off = slot * TU_STRIDE;
   vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->dyn_layout,
                           0, 1, &set, 1, &off);
   vkCmdDraw(cmd, 6, 1, cell * 6, 0);
}

/* A row of a UBO class (the toggle pass is active on entry and exit).
 * Each class reads b.vert's block U from a dynamic uniform buffer of
 * TU_SLOTS slots whose contents are written in another way, ordered
 * before or after the draws by the class; a draw reading the bytes before
 * a write it follows, or after one it precedes, shows black (or the
 * other colour) in its cell.  The pass is ended where a transfer or a
 * dispatch has to run.
 */
static void
toggle_ubo_row(struct toggle *t, VkCommandBuffer cmd, int cls, uint32_t row)
{
   toggle_base_state(t, cmd);
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->dyn_pipe);
   switch (cls) {
   case T_UBOUPD: {
      /* vkCmdUpdateBuffer of slot 0 between every two draws (each draw
       * reads the value written just before it).
       */
      for (uint32_t k = 0; k < TG_GRID; k++) {
         float d[TU_STRIDE / 4];
         ubo_slot(d, 0, k & 1, 0);
         d[0] = 0.2f + 0.05f * k;
         vkCmdEndRenderPass(cmd);
         ubo_barrier(cmd);
         vkCmdUpdateBuffer(cmd, t->upd_buf, 0, 32, d);
         ubo_barrier(cmd);
         toggle_begin_pass(t, cmd, 1);
         ubo_draw(t, cmd, t->upd_set, 0, TG_CELL(row, k));
      }
      break;
   }
   case T_UBOCOPY:
      /* vkCmdCopyBuffer of every slot before the pass, a black copy over
       * them after the row.
       */
      vkCmdEndRenderPass(cmd);
      ubo_barrier(cmd);
      {
         const VkBufferCopy c = { 0, 0, TU_SIZE };
         vkCmdCopyBuffer(cmd, t->copy_src, t->copy_buf, 1, &c);
      }
      ubo_barrier(cmd);
      toggle_begin_pass(t, cmd, 1);
      for (uint32_t k = 0; k < TG_GRID; k++)
         ubo_draw(t, cmd, t->copy_set, k, TG_CELL(row, k));
      vkCmdEndRenderPass(cmd);
      ubo_barrier(cmd);
      {
         const VkBufferCopy c = { 0, 0, TU_SIZE };
         vkCmdCopyBuffer(cmd, t->copy_wipe, t->copy_buf, 1, &c);
      }
      ubo_barrier(cmd);
      toggle_begin_pass(t, cmd, 1);
      break;
   case T_UBOMAP:
      /* Black when the draws are recorded, the colours written through the
       * map after them, before the submission.
       */
      ubo_fill(t->map_ptr, 0, 1);
      for (uint32_t k = 0; k < TG_GRID; k++)
         ubo_draw(t, cmd, t->map_set, k, TG_CELL(row, k));
      ubo_fill(t->map_ptr, 0, 0);
      break;
   case T_UBODYN:
      /* One buffer at dynamic offsets 0, 1, 0, 2, ... slots: equal
       * contents never, the same slot again every other draw.
       */
      for (uint32_t k = 0; k < TG_GRID; k++)
         ubo_draw(t, cmd, t->dyn_set, (k & 1) ? 1 + (k / 2) % 3 : 0,
                  TG_CELL(row, k));
      break;
   case T_UBOCOMP:
      /* A dispatch writes every slot through the storage buffer over the
       * uniform buffer's memory before the draws, another one black after
       * them.
       */
      vkCmdEndRenderPass(cmd);
      ubo_barrier(cmd);
      ubo_compute(t, cmd, t->comp_cset, 0, TU_SLOTS, 0.9f, 0.8f, 0.3f);
      ubo_barrier(cmd);
      toggle_begin_pass(t, cmd, 1);
      /* The graphics state again: some drivers keep one push constant
       * block for every bind point.
       */
      toggle_base_state(t, cmd);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->dyn_pipe);
      for (uint32_t k = 0; k < TG_GRID; k++)
         ubo_draw(t, cmd, t->comp_set, k, TG_CELL(row, k));
      vkCmdEndRenderPass(cmd);
      ubo_barrier(cmd);
      ubo_compute(t, cmd, t->comp_cset, 0, TU_SLOTS, 0.0f, 0.0f, 0.0f);
      ubo_barrier(cmd);
      toggle_begin_pass(t, cmd, 1);
      break;
   case T_UBOLATE: {
      /* Memory of its own with a uniform-only buffer (filled by the host
       * now); after draw 7 a storage buffer is created and bound over the
       * same memory, and a dispatch writes slots 0-7 black and 8-15 in
       * other colours: draws 0-7 show the host's colours, 8-15 the
       * dispatch's.
       */
      if (t->late_mem[row] != VK_NULL_HANDLE) {
         vkDestroyBuffer(dev, t->late_u[row], NULL);
         vkDestroyBuffer(dev, t->late_s[row], NULL);
         vkFreeMemory(dev, t->late_mem[row], NULL);
      }
      VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
      bi.size = TU_SIZE;
      bi.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
      CHECK(vkCreateBuffer(dev, &bi, NULL, &t->late_u[row]));
      bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
      CHECK(vkCreateBuffer(dev, &bi, NULL, &t->late_s[row]));
      VkMemoryRequirements ru, rs;
      vkGetBufferMemoryRequirements(dev, t->late_u[row], &ru);
      vkGetBufferMemoryRequirements(dev, t->late_s[row], &rs);
      VkMemoryAllocateInfo ai = {
         VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL,
         ru.size > rs.size ? ru.size : rs.size, t->ubo_mem_type };
      CHECK(vkAllocateMemory(dev, &ai, NULL, &t->late_mem[row]));
      CHECK(vkBindBufferMemory(dev, t->late_u[row], t->late_mem[row], 0));
      void *map;
      CHECK(vkMapMemory(dev, t->late_mem[row], 0, VK_WHOLE_SIZE, 0, &map));
      ubo_fill(map, 0, 0);
      vkUnmapMemory(dev, t->late_mem[row]);
      ubo_write_set(t->late_set[row], t->late_u[row], 0);
      for (uint32_t k = 0; k < TG_GRID / 2; k++)
         ubo_draw(t, cmd, t->late_set[row], k, TG_CELL(row, k));
      CHECK(vkBindBufferMemory(dev, t->late_s[row], t->late_mem[row], 0));
      ubo_write_set(t->late_cset[row], t->late_s[row], 1);
      vkCmdEndRenderPass(cmd);
      ubo_barrier(cmd);
      ubo_compute(t, cmd, t->late_cset[row], 0, TU_SLOTS / 2, 0, 0, 0);
      ubo_compute(t, cmd, t->late_cset[row], TU_SLOTS / 2, TU_SLOTS / 2,
                  0.3f, 0.9f, 0.9f);
      ubo_barrier(cmd);
      toggle_begin_pass(t, cmd, 1);
      /* The graphics state again: some drivers keep one push constant
       * block for every bind point.
       */
      toggle_base_state(t, cmd);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, t->dyn_pipe);
      for (uint32_t k = TG_GRID / 2; k < TG_GRID; k++)
         ubo_draw(t, cmd, t->late_set[row], k, TG_CELL(row, k));
      break;
   }
   case T_UBOSEC: {
      /* Two secondary command buffers of eight draws each (their own
       * state), executed in a pass with secondary contents; the colours
       * written through the map after they are recorded.
       */
      ubo_fill(t->sec_ptr, 1, 1);
      VkCommandBufferAllocateInfo cai = {
         VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
         VK_COMMAND_BUFFER_LEVEL_SECONDARY, 2 };
      VkCommandBuffer *sec = &t->sec[t->sec_count];
      CHECK(vkAllocateCommandBuffers(dev, &cai, sec));
      t->sec_count += 2;
      VkCommandBufferInheritanceInfo inh = {
         VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO };
      inh.renderPass = t->rp_load;
      inh.subpass = 0;
      inh.framebuffer = t->fb;
      VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
      bi.flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
      bi.pInheritanceInfo = &inh;
      for (uint32_t s = 0; s < 2; s++) {
         CHECK(vkBeginCommandBuffer(sec[s], &bi));
         toggle_base_state(t, sec[s]);
         vkCmdBindPipeline(sec[s], VK_PIPELINE_BIND_POINT_GRAPHICS, t->dyn_pipe);
         for (uint32_t k = s * TG_GRID / 2; k < (s + 1) * TG_GRID / 2; k++)
            ubo_draw(t, sec[s], t->sec_set, k, TG_CELL(row, k));
         CHECK(vkEndCommandBuffer(sec[s]));
      }
      vkCmdEndRenderPass(cmd);
      VkClearValue cv[2];
      memset(cv, 0, sizeof(cv));
      VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
      rbi.renderPass = t->rp_load;
      rbi.framebuffer = t->fb;
      rbi.renderArea = (VkRect2D) { { 0, 0 }, { TG_SIZE, TG_SIZE } };
      rbi.clearValueCount = 2;
      rbi.pClearValues = cv;
      vkCmdBeginRenderPass(cmd, &rbi,
                           VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
      vkCmdExecuteCommands(cmd, 2, sec);
      vkCmdEndRenderPass(cmd);
      toggle_begin_pass(t, cmd, 1);
      ubo_fill(t->sec_ptr, 1, 0);
      break;
   }
   default:
      break;
   }
}

/* The class of @row, or -1: no row. */
static int
toggle_row_class(const struct toggle *t, uint32_t row)
{
   if (t->cls >= 0)
      return row < TG_GRID ? t->cls : -1;
   const int first = t->cls == -1 ? 0 :
                     t->cls == -3 ? T_FIRST_PROG :
                     t->cls == -4 ? T_FIRST_SAMP : T_FIRST_UBO;
   const int end = t->cls == -1 ? T_FIRST_PROG :
                   t->cls == -3 ? T_FIRST_SAMP :
                   t->cls == -4 ? T_FIRST_UBO : T_COUNT;
   return first + (int)row < end ? first + (int)row : -1;
}

/* Rows of the run: TG_GRID for one class, one per class for all / progs /
 * samplers / ubos.
 */
static uint32_t
toggle_rows(const struct toggle *t)
{
   return t->cls == -1 ? T_FIRST_PROG :
          t->cls == -3 ? T_FIRST_SAMP - T_FIRST_PROG :
          t->cls == -4 ? T_FIRST_UBO - T_FIRST_SAMP :
          t->cls == -5 ? T_COUNT - T_FIRST_UBO : TG_GRID;
}

static void
record_toggle(VkCommandBuffer cmd, void *ctx)
{
   struct toggle *t = ctx;
   /* ubosec: the previous recording's secondaries (it has completed, or
    * this is the only recording).
    */
   if (t->sec_count > 0) {
      vkFreeCommandBuffers(dev, pool, t->sec_count, t->sec);
      t->sec_count = 0;
   }
   if (t->cls == T_STATS || t->cls == T_STATSKILL || t->cls == -3)
      vkCmdResetQueryPool(cmd, t->queries, 0, TG_CELLS);
   toggle_begin_pass(t, cmd, 0);
   for (uint32_t row = 0; row < toggle_rows(t); row++) {
      const int cls = toggle_row_class(t, row);
      if (cls < 0)
         break;
      if (cls >= T_FIRST_UBO) {
         toggle_ubo_row(t, cmd, cls, row);
         continue;
      }
      if (cls == T_SUBPASS || cls == T_BLITSWZ || cls == T_RTUNUSED ||
          cls == T_MSMASK) {
         const struct altpass *a = cls == T_RTUNUSED ? &t->rtunused :
                                   cls == T_MSMASK ? &t->msmask : NULL;
         if (cls == T_SUBPASS ? !t->sub_ok : cls == T_BLITSWZ ? !t->blit_ok :
             !a->ok)
            continue;
         vkCmdEndRenderPass(cmd);
         if (cls == T_SUBPASS)
            toggle_subpass_row(t, cmd, row);
         else if (cls == T_BLITSWZ)
            toggle_blit_row(t, cmd, row);
         else
            toggle_alt_row(t, a, cmd, row);
         toggle_begin_pass(t, cmd, 1);
         continue;
      }
      toggle_base_state(t, cmd);
      for (uint32_t k = 0; k < TG_GRID; k++)
         toggle_draw(t, cmd, cls, k, TG_CELL(row, k));
   }
   vkCmdEndRenderPass(cmd);
}

static int
run_toggle(const char *cls, int frames)
{
   struct toggle t;
   memset(&t, 0, sizeof(t));
   t.cls = -2;
   if (strcmp(cls, "all") == 0)
      t.cls = -1;
   if (strcmp(cls, "progs") == 0)
      t.cls = -3;
   if (strcmp(cls, "samplers") == 0)
      t.cls = -4;
   if (strcmp(cls, "ubos") == 0)
      t.cls = -5;
   for (int i = 0; i < T_COUNT; i++)
      if (strcmp(cls, toggle_names[i]) == 0)
         t.cls = i;
   if (t.cls == -2) {
      fprintf(stderr, "unknown class %s\n", cls);
      return 2;
   }
   /* blitswz blits into the colour target. */
   rt_extra_usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   toggle_init(&t);
   char label[96];
   snprintf(label, sizeof(label), "toggle %s", cls);
   run_frames(label, frames, record_toggle, &t, toggle_rows(&t) * TG_GRID,
              "draw");
   checksum(&t.g);
   return 0;
}

/* ------------------------------------------------------------------ */
/* Compute                                                             */

struct comp {
   VkPipelineLayout layout;
   VkPipeline pipe;
   VkDescriptorSet set;
   uint32_t n, gx, gy, size;
   VkImage img;
};

static void
record_compute(VkCommandBuffer cmd, void *ctx)
{
   struct comp *c = ctx;
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c->pipe);
   vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c->layout, 0,
                           1, &c->set, 0, NULL);
   for (uint32_t i = 0; i < c->n; i++) {
      const uint32_t pc = c->img ? i : c->size;
      vkCmdPushConstants(cmd, c->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4,
                         &pc);
      vkCmdDispatch(cmd, c->gx, c->gy, 1);
   }
}

static int
run_compute(uint32_t n, const char *variant, int frames, uint32_t size)
{
   struct comp c = { 0 };
   const int is_img = strcmp(variant, "ssbo") != 0;
   const int rw = strcmp(variant, "imgrw") == 0;
   c.n = n;
   if (size == 0)
      size = is_img ? 256 : 4096;
   c.size = size;

   const VkDescriptorSetLayoutBinding bind = {
      0, is_img ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      1, VK_SHADER_STAGE_COMPUTE_BIT };
   VkDescriptorSetLayoutCreateInfo li = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
   li.bindingCount = 1;
   li.pBindings = &bind;
   VkDescriptorSetLayout dsl;
   CHECK(vkCreateDescriptorSetLayout(dev, &li, NULL, &dsl));
   const VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 };
   VkPipelineLayoutCreateInfo pli = {
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
   pli.setLayoutCount = 1;
   pli.pSetLayouts = &dsl;
   pli.pushConstantRangeCount = 1;
   pli.pPushConstantRanges = &pcr;
   CHECK(vkCreatePipelineLayout(dev, &pli, NULL, &c.layout));
   const VkDescriptorPoolSize psize = { bind.descriptorType, 1 };
   VkDescriptorPoolCreateInfo dpi = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
   dpi.maxSets = 1;
   dpi.poolSizeCount = 1;
   dpi.pPoolSizes = &psize;
   VkDescriptorPool dpool;
   CHECK(vkCreateDescriptorPool(dev, &dpi, NULL, &dpool));
   VkDescriptorSetAllocateInfo dai = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dpool, 1, &dsl };
   CHECK(vkAllocateDescriptorSets(dev, &dai, &c.set));

   uint32_t *data = NULL;
   VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
   w.dstSet = c.set;
   w.descriptorCount = 1;
   w.descriptorType = bind.descriptorType;
   VkDescriptorBufferInfo binfo;
   VkDescriptorImageInfo iinfo;
   if (is_img) {
      c.img = make_image(VK_FORMAT_R8G8B8A8_UNORM, size, size, 1,
                         VK_IMAGE_USAGE_STORAGE_BIT |
                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                         VK_IMAGE_USAGE_TRANSFER_DST_BIT);
      VkCommandBuffer cmd = cmd_begin();
      barrier(cmd, c.img, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      const VkClearColorValue zero = { { 0 } };
      const VkImageSubresourceRange range = {
         VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
      vkCmdClearColorImage(cmd, c.img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1,
                           &range);
      cmd_run(cmd);
      iinfo = (VkDescriptorImageInfo) {
         VK_NULL_HANDLE, make_view(c.img, VK_FORMAT_R8G8B8A8_UNORM, 1),
         VK_IMAGE_LAYOUT_GENERAL };
      w.pImageInfo = &iinfo;
      c.gx = c.gy = (size + 7) / 8;
   } else {
      void *map;
      VkBuffer buf = host_buffer((VkDeviceSize)size * 4,
                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &map);
      data = map;
      for (uint32_t i = 0; i < size; i++)
         data[i] = i;
      binfo = (VkDescriptorBufferInfo) { buf, 0, VK_WHOLE_SIZE };
      w.pBufferInfo = &binfo;
      c.gx = (size + 63) / 64;
      c.gy = 1;
   }
   vkUpdateDescriptorSets(dev, 1, &w, 0, NULL);

   VkComputePipelineCreateInfo cpi = {
      VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
   cpi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
   cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
   cpi.stage.module = !is_img ? module(cs_ssbo_spv, sizeof(cs_ssbo_spv))
                      : rw ? module(cs_imgrw_spv, sizeof(cs_imgrw_spv))
                           : module(cs_img_spv, sizeof(cs_img_spv));
   cpi.stage.pName = "main";
   cpi.layout = c.layout;
   const double t0 = now();
   CHECK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, NULL, &c.pipe));
   printf("compute pipeline creation: %.1f ms\n", (now() - t0) * 1000.0);

   char label[96];
   snprintf(label, sizeof(label), "compute %s n=%u size=%u", variant, n, size);
   run_frames(label, frames, record_compute, &c, n, "dispatch");
   if (data)
      printf("check: d[0] %u d[1] %u d[%u] %u\n", data[0], data[1], size - 1,
             data[size - 1]);
   return 0;
}

/* Destroys the command pool (its command buffers' BOs go back to the
 * driver), the device and the instance, so that the driver prints its
 * G4VK_PERF totals.  The other objects are left to process exit.
 */
/* ------------------------------------------------------------------ */
/* uboedge: buffer reads at the end of a buffer object                 */

#define EDGE_W        32
#define EDGE_ROWS     8      /* rows per edge buffer */
#define EDGE_SIZE     4096   /* one page: buffer, memory and BO end together */
#define EDGE_PATTERN  0xa5a5a5a5u
#define EDGE_PAD      3      /* pattern allocations after each edge buffer */

/* Row r of an edge buffer: (mode, base index); see shaders/edge.*. */
static const int edge_rows[EDGE_ROWS][2] = {
   { 3, 240 },  /* FS, u.v[240 + x]: std140 vec4, from index 256 out of range */
   { 4, 224 },  /* FS, s.v[224 + x]: scalar vec4 at 4 + 16 i, v[255] straddles */
   { 5, 0 },    /* FS, u.v[300]: constant offset past the range */
   { 6, 1000 }, /* FS, b.f[1000 + x]: std430 float, from index 1024 out of range */
   { 1, 240 },  /* VS, u.v[240 + x] */
   { 2, 224 },  /* VS, s.v[224 + x] */
   { 0, 0 },    /* zero */
   { 0, 0 },
};

/* Byte offset in the edge buffer of component @c read by row @r at pixel @x,
 * or -1 for a constant zero.
 */
static int64_t
edge_offset(uint32_t r, uint32_t x, uint32_t c)
{
   const int mode = edge_rows[r][0], i = edge_rows[r][1] + (int)x;
   switch (mode) {
   case 1: case 3: return 16 * i + 4 * c;
   case 2: case 4: return 4 + 16 * i + 4 * c;
   case 5: return 16 * 300 + 4 * c;
   case 6: return c == 0 ? 4 * i : -1;
   default: return -1;
   }
}

static uint32_t
edge_value(uint32_t k, uint32_t dword)
{
   return 0x0e000000u | k << 16 | dword;
}

/* Exit status with G4B_CHECK=1: 0 every value as allowed, 1 a pattern value
 * of another allocation (a read past the buffer object), 3 another wrong
 * value.  Without G4B_CHECK (the validator's shim executes nothing) the
 * verdict is printed and the exit status is 0.
 */
static int
run_uboedge(uint32_t nedge)
{
   if (nedge < 1 || nedge > 8)
      return 2;
   const VkFormat fmt = VK_FORMAT_R32G32B32A32_UINT;
   VkFormatProperties fp;
   vkGetPhysicalDeviceFormatProperties(pdev, fmt, &fp);
   if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
      fprintf(stderr, "uboedge: no R32G32B32A32_UINT colour attachment\n");
      return 2;
   }
   const uint32_t h = EDGE_ROWS * nedge;

   /* Edge buffers, each followed (in creation order) by pattern
    * allocations; all of them are referenced by the one command buffer, so
    * that they are bound to the GTT for the same execbuf.
    */
   VkBuffer edge[8], pad[8][EDGE_PAD];
   for (uint32_t k = 0; k < nedge; k++) {
      void *map;
      edge[k] = host_buffer(EDGE_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &map);
      for (uint32_t d = 0; d < EDGE_SIZE / 4; d++)
         ((uint32_t *)map)[d] = edge_value(k, d);
      for (uint32_t p = 0; p < EDGE_PAD; p++) {
         pad[k][p] = host_buffer(EDGE_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                            VK_BUFFER_USAGE_TRANSFER_DST_BIT, &map);
         memset(map, 0xa5, EDGE_SIZE);
      }
   }

   VkImage img = make_image(fmt, EDGE_W, h, 1,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   VkImageView view = make_view(img, fmt, 1);
   void *out_map;
   VkBuffer out = host_buffer((VkDeviceSize)EDGE_W * h * 16,
                              VK_BUFFER_USAGE_TRANSFER_DST_BIT, &out_map);
   memset(out_map, 0, (size_t)EDGE_W * h * 16);

   VkAttachmentDescription att = { 0 };
   att.format = fmt;
   att.samples = VK_SAMPLE_COUNT_1_BIT;
   att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
   att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
   att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
   att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   VkSubpassDescription sub = { 0 };
   sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
   sub.colorAttachmentCount = 1;
   sub.pColorAttachments = &ref;
   VkRenderPassCreateInfo rpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
   rpi.attachmentCount = 1;
   rpi.pAttachments = &att;
   rpi.subpassCount = 1;
   rpi.pSubpasses = &sub;
   VkRenderPass rp;
   CHECK(vkCreateRenderPass(dev, &rpi, NULL, &rp));
   VkFramebufferCreateInfo fbi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
   fbi.renderPass = rp;
   fbi.attachmentCount = 1;
   fbi.pAttachments = &view;
   fbi.width = EDGE_W;
   fbi.height = h;
   fbi.layers = 1;
   VkFramebuffer fb;
   CHECK(vkCreateFramebuffer(dev, &fbi, NULL, &fb));

   const VkShaderStageFlags st = VK_SHADER_STAGE_VERTEX_BIT |
                                 VK_SHADER_STAGE_FRAGMENT_BIT;
   const VkDescriptorSetLayoutBinding bind[3] = {
      { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, st, NULL },
      { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, st, NULL },
      { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
   };
   VkDescriptorSetLayoutCreateInfo dli = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
   dli.bindingCount = 3;
   dli.pBindings = bind;
   VkDescriptorSetLayout dsl;
   CHECK(vkCreateDescriptorSetLayout(dev, &dli, NULL, &dsl));
   const VkPushConstantRange pcr = { st, 0, 12 };
   VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
   pli.setLayoutCount = 1;
   pli.pSetLayouts = &dsl;
   pli.pushConstantRangeCount = 1;
   pli.pPushConstantRanges = &pcr;
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(dev, &pli, NULL, &layout));

   const VkDescriptorPoolSize ps[2] = {
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * nedge },
      { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nedge },
   };
   VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
   dpi.maxSets = nedge;
   dpi.poolSizeCount = 2;
   dpi.pPoolSizes = ps;
   VkDescriptorPool dpool;
   CHECK(vkCreateDescriptorPool(dev, &dpi, NULL, &dpool));
   VkDescriptorSet set[8];
   for (uint32_t k = 0; k < nedge; k++) {
      VkDescriptorSetAllocateInfo ai = {
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dpool, 1, &dsl };
      CHECK(vkAllocateDescriptorSets(dev, &ai, &set[k]));
      const VkDescriptorBufferInfo bi = { edge[k], 0, VK_WHOLE_SIZE };
      VkWriteDescriptorSet w[3];
      for (uint32_t b = 0; b < 3; b++) {
         w[b] = (VkWriteDescriptorSet) { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
         w[b].dstSet = set[k];
         w[b].dstBinding = b;
         w[b].descriptorCount = 1;
         w[b].descriptorType = bind[b].descriptorType;
         w[b].pBufferInfo = &bi;
      }
      vkUpdateDescriptorSets(dev, 3, w, 0, NULL);
   }

   VkShaderModule vsm = module(vs_edge_spv, sizeof(vs_edge_spv));
   VkShaderModule fsm = module(fs_edge_spv, sizeof(fs_edge_spv));
   VkPipelineShaderStageCreateInfo stages[2] = {
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
        VK_SHADER_STAGE_VERTEX_BIT, vsm, "main", NULL },
      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
        VK_SHADER_STAGE_FRAGMENT_BIT, fsm, "main", NULL },
   };
   VkPipelineVertexInputStateCreateInfo vi = {
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
   VkPipelineInputAssemblyStateCreateInfo ia = {
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
   ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
   const VkViewport vp = { 0, 0, EDGE_W, (float)h, 0, 1 };
   const VkRect2D sc = { { 0, 0 }, { EDGE_W, h } };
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
   VkPipelineColorBlendAttachmentState cba = { 0 };
   cba.colorWriteMask = 0xf;
   VkPipelineColorBlendStateCreateInfo cb = {
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
   cb.attachmentCount = 1;
   cb.pAttachments = &cba;
   VkGraphicsPipelineCreateInfo gpi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
   gpi.stageCount = 2;
   gpi.pStages = stages;
   gpi.pVertexInputState = &vi;
   gpi.pInputAssemblyState = &ia;
   gpi.pViewportState = &vps;
   gpi.pRasterizationState = &rs;
   gpi.pMultisampleState = &ms;
   gpi.pColorBlendState = &cb;
   gpi.layout = layout;
   gpi.renderPass = rp;
   VkPipeline pipe;
   CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpi, NULL, &pipe));

   VkCommandBuffer cmd = cmd_begin();
   /* The pattern allocations are written by the GPU too, so that they are
    * part of the execbuf that draws.
    */
   for (uint32_t k = 0; k < nedge; k++)
      for (uint32_t p = 0; p < EDGE_PAD; p++)
         vkCmdFillBuffer(cmd, pad[k][p], 0, VK_WHOLE_SIZE, EDGE_PATTERN);
   VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
                          VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT };
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                        0, 1, &mb, 0, NULL, 0, NULL);
   VkClearValue clear = { 0 };
   VkRenderPassBeginInfo rbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
   rbi.renderPass = rp;
   rbi.framebuffer = fb;
   rbi.renderArea = sc;
   rbi.clearValueCount = 1;
   rbi.pClearValues = &clear;
   vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
   for (uint32_t k = 0; k < nedge; k++) {
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0,
                              1, &set[k], 0, NULL);
      for (uint32_t r = 0; r < EDGE_ROWS; r++) {
         const int32_t pc[3] = { (int32_t)(k * EDGE_ROWS + r),
                                 edge_rows[r][1], edge_rows[r][0] };
         vkCmdPushConstants(cmd, layout, st, 0, sizeof(pc), pc);
         vkCmdDraw(cmd, EDGE_W, 1, 0, 0);
      }
   }
   vkCmdEndRenderPass(cmd);
   VkBufferImageCopy reg = { 0 };
   reg.imageSubresource = (VkImageSubresourceLayers) {
      VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
   reg.imageExtent = (VkExtent3D) { EDGE_W, h, 1 };
   vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out,
                          1, &reg);
   cmd_run(cmd);

   /* In range: the buffer's own value.  Out of range: zero or a value of
    * this buffer (robustBufferAccess).  A pattern value is a read past the
    * buffer object.
    */
   const uint32_t *res = out_map;
   uint32_t leaks = 0, wrong = 0, shown = 0;
   for (uint32_t k = 0; k < nedge; k++) {
      for (uint32_t r = 0; r < EDGE_ROWS; r++) {
         for (uint32_t x = 0; x < EDGE_W; x++) {
            for (uint32_t c = 0; c < 4; c++) {
               const uint32_t v = res[((k * EDGE_ROWS + r) * EDGE_W + x) * 4 + c];
               const int64_t off = edge_offset(r, x, c);
               bool ok;
               if (off < 0)
                  ok = v == 0;
               else if (off + 4 <= EDGE_SIZE)
                  ok = v == edge_value(k, (uint32_t)off / 4);
               else
                  ok = v == 0 || (v & 0xffff0000u) == edge_value(k, 0);
               if (ok)
                  continue;
               const bool leak = v == EDGE_PATTERN;
               leaks += leak;
               wrong += !leak;
               if (shown++ < 16)
                  printf("uboedge: buffer %u mode %d x %u comp %u (offset %lld): "
                         "0x%08x%s\n", k, edge_rows[r][0], x, c, (long long)off,
                         v, leak ? " (pattern of another allocation)" : "");
            }
         }
      }
   }
   printf("uboedge: %u edge buffers, %u values read past the buffer object, "
          "%u other wrong values: %s\n", nedge, leaks, wrong,
          leaks ? "FAIL (read past the BO)" : wrong ? "FAIL (wrong values)" :
          "PASS");
   const char *chk = getenv("G4B_CHECK");
   if (chk == NULL || strcmp(chk, "1") != 0)
      return 0;
   return leaks ? 1 : wrong ? 3 : 0;
}

/* ------------------------------------------------------------------ */
/* Geometry: one draw of N small triangles per frame                   */

enum { GM_UBO, GM_PC, GM_VAR8X1, GM_VAR8X8, GM_LIST, GM_INDEXED, GM_OFFSCREEN,
       GM_PHONG, GM_VUE6, GM_VUE6LINE, GM_VUE5, GM_COUNT };
static const char *const geom_names[GM_COUNT] = {
   "ubo", "pc", "var8x1", "var8x8", "list", "indexed", "offscreen", "phong", "vue6",
   "vue6line", "vue5" };

struct geom {
   struct gfx g;
   int kind;
   VkPipeline pipe;
   VkDescriptorSet set;          /* VK_NULL_HANDLE: g.sets[0] */
   VkBuffer vb, ib;              /* vb VK_NULL_HANDLE: g.vb[0] */
   VkIndexType itype;
   uint32_t count;               /* vertices or indices per frame */
   float pc[8];
};

static void
record_geom(VkCommandBuffer cmd, void *ctx)
{
   struct geom *m = ctx;
   const VkDeviceSize zero = 0;
   begin_pass(&m->g, cmd);
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m->pipe);
   vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m->g.layout, 0,
                           1, m->set ? &m->set : &m->g.sets[0], 0, NULL);
   vkCmdPushConstants(cmd, m->g.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32,
                      m->pc);
   vkCmdBindVertexBuffers(cmd, 0, 1, m->vb ? &m->vb : &m->g.vb[0], &zero);
   if (m->ib) {
      vkCmdBindIndexBuffer(cmd, m->ib, 0, m->itype);
      vkCmdDrawIndexed(cmd, m->count, 1, 0, 0, 0);
   } else {
      vkCmdDraw(cmd, m->count, 1, 0, 0);
   }
   vkCmdEndRenderPass(cmd);
}

/* list / indexed: N/2 quads in rows of 64 cells of the 64 x 64 grid of
 * draws (rows past 64 draw over the first again), two triangles each.
 * list has six vertices per quad; indexed shares the two vertex lines of a
 * row, about two vertices per quad, which the post-transform vertex cache
 * can reuse (PRM G45 Vol 2 s.2.5.3.2: the cache is off only for
 * sequential indices or with VertexID / InstanceID read).
 */
static void
geom_grid(struct geom *m, uint32_t ntri)
{
   const uint32_t quads = ntri / 2 ? ntri / 2 : 1, cols = 64;
   const uint32_t rows = (quads + cols - 1) / cols;
   const float c = 2.0f / 64.0f;
   void *map;
   if (m->kind == GM_LIST) {
      m->vb = host_buffer(sizeof(struct vertex) * 6 * quads,
                          VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &map);
      struct vertex *v = map;
      for (uint32_t q = 0; q < quads; q++) {
         const float x = -1.0f + c * (q % cols), y = -1.0f + c * ((q / cols) % 64);
         const struct vertex a = { x, y, 0, 0 }, b = { x + c, y, 1, 0 };
         const struct vertex d = { x, y + c, 0, 1 }, e = { x + c, y + c, 1, 1 };
         v[6 * q + 0] = a;
         v[6 * q + 1] = b;
         v[6 * q + 2] = d;
         v[6 * q + 3] = d;
         v[6 * q + 4] = b;
         v[6 * q + 5] = e;
      }
      m->count = 6 * quads;
      return;
   }
   const uint32_t line = cols + 1, nverts = rows * 2 * line;
   m->vb = host_buffer(sizeof(struct vertex) * nverts,
                       VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &map);
   struct vertex *v = map;
   for (uint32_t r = 0; r < rows; r++) {
      const float y = -1.0f + c * (r % 64);
      for (uint32_t i = 0; i < line; i++) {
         v[r * 2 * line + i] = (struct vertex) { -1.0f + c * i, y, i & 1, 0 };
         v[r * 2 * line + line + i] =
            (struct vertex) { -1.0f + c * i, y + c, i & 1, 1 };
      }
   }
   const int wide = nverts > 65535;
   m->itype = wide ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
   m->ib = host_buffer((size_t)6 * quads * (wide ? 4 : 2),
                       VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &map);
   for (uint32_t q = 0; q < quads; q++) {
      const uint32_t base = (q / cols) * 2 * line + q % cols;
      const uint32_t idx[6] = { base, base + 1, base + line,
                                base + line, base + 1, base + line + 1 };
      for (uint32_t k = 0; k < 6; k++) {
         if (wide)
            ((uint32_t *)map)[6 * q + k] = idx[k];
         else
            ((uint16_t *)map)[6 * q + k] = (uint16_t)idx[k];
      }
   }
   m->count = 6 * quads;
}

/* The vkmark phong shaders over a 208-byte block (identity matrices, a
 * diffuse colour) in a set of their own: geom phong and mix.
 */
static void
phong_setup(struct gfx *g, VkPipeline *pipe, VkDescriptorSet *set)
{
   *pipe = make_pipeline(g, module(vs_phong_spv, sizeof(vs_phong_spv)),
                         module(fs_phong_spv, sizeof(fs_phong_spv)), 0);
   void *map;
   VkBuffer ub = host_buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &map);
   float *u = map;
   memset(u, 0, 256);
   for (uint32_t mat = 0; mat < 3; mat++) {
      float *d = u + (mat < 2 ? 16 * mat : 36);
      for (uint32_t i = 0; i < 4; i++)
         d[5 * i] = 1.0f;
   }
   const float diffuse[4] = { 0.4f, 0.6f, 1.0f, 1.0f };
   memcpy(u + 32, diffuse, sizeof(diffuse));
   /* The gfx set layout: the UBO and four combined image samplers (left
    * unwritten: the phong shaders read none).
    */
   const VkDescriptorPoolSize ps[2] = {
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 },
      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 },
   };
   VkDescriptorPoolCreateInfo dpi = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
   dpi.maxSets = 1;
   dpi.poolSizeCount = 2;
   dpi.pPoolSizes = ps;
   VkDescriptorPool dp;
   CHECK(vkCreateDescriptorPool(dev, &dpi, NULL, &dp));
   VkDescriptorSetAllocateInfo dai = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &g->dsl };
   CHECK(vkAllocateDescriptorSets(dev, &dai, set));
   const VkDescriptorBufferInfo bi = { ub, 0, 208 };
   VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
   wr.dstSet = *set;
   wr.dstBinding = 0;
   wr.descriptorCount = 1;
   wr.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
   wr.pBufferInfo = &bi;
   vkUpdateDescriptorSets(dev, 1, &wr, 0, NULL);
}

static int
run_geom(uint32_t n, const char *name, int frames)
{
   struct geom m;
   memset(&m, 0, sizeof(m));
   m.kind = -1;
   for (int i = 0; i < GM_COUNT; i++)
      if (strcmp(name, geom_names[i]) == 0)
         m.kind = i;
   if (m.kind < 0)
      return 2;
   gfx_init(&m.g, 256, 256, n, 1);
   const float pc[8] = { 1, 1, 0, 0, 1, 1, 1, 1 };
   memcpy(m.pc, pc, sizeof(pc));
   m.count = 3 * n;
   VkShaderModule vsm = module(vs_spv, sizeof(vs_spv));
   VkShaderModule flat = module(fs_flat_spv, sizeof(fs_flat_spv));
   switch (m.kind) {
   case GM_UBO:
      m.pipe = m.g.flat;
      break;
   case GM_PC:
      m.pipe = make_pipeline(&m.g, module(vs_gpc_spv, sizeof(vs_gpc_spv)), flat,
                             0);
      break;
   case GM_VAR8X1:
   case GM_VAR8X8: {
      VkShaderModule g8 = module(vs_g8_spv, sizeof(vs_g8_spv));
      m.pipe = m.kind == GM_VAR8X1 ?
         make_pipeline(&m.g, g8, module(fs_g8x1_spv, sizeof(fs_g8x1_spv)), 0) :
         make_pipeline(&m.g, g8, module(fs_g8x8_spv, sizeof(fs_g8x8_spv)), 0);
      break;
   }
   case GM_VUE6:
   case GM_VUE6LINE:
      /* 16 vec4 outputs + 8 clip distances (+ the LINE edge flag): a VUE
       * of 6 URB units (STATUS gap-rest round, hidden gap (b)).
       */
      if (m.kind == GM_VUE6LINE)
         make_pipeline_polygon = VK_POLYGON_MODE_LINE;
      m.pipe = make_pipeline(&m.g, module(vs_g16c_spv, sizeof(vs_g16c_spv)),
                             module(fs_g16_spv, sizeof(fs_g16_spv)), 0);
      make_pipeline_polygon = VK_POLYGON_MODE_FILL;
      break;
   case GM_VUE5:
      m.pipe = make_pipeline(&m.g, module(vs_g15c_spv, sizeof(vs_g15c_spv)),
                             module(fs_g15_spv, sizeof(fs_g15_spv)), 0);
      break;
   case GM_LIST:
   case GM_INDEXED:
      m.pipe = make_pipeline(&m.g, vsm, flat, 0);
      geom_grid(&m, n);
      break;
   case GM_OFFSCREEN:
      /* Every triangle right of the viewport (x + 4 in clip space): the
       * VS and the clip test run, nothing is set up or rasterised.
       */
      m.pipe = m.g.flat;
      m.pc[2] = 4.0f;
      break;
   case GM_PHONG:
      phong_setup(&m.g, &m.pipe, &m.set);
      break;
   }
   char label[96];
   snprintf(label, sizeof(label), "geom %s n=%u", name, n);
   run_frames(label, frames, record_geom, &m, n, "tri");
   checksum(&m.g);
   return 0;
}

/* ------------------------------------------------------------------ */
/* Mix: big pushed draws between many small draws with a UBO each      */

struct mix {
   struct gfx g;
   VkPipeline phong;
   VkDescriptorSet pset;
};

/* Per frame: a phong draw of all N triangles, N/2 flat draws of one
 * triangle each cycling through the G4B_SETS sets (16 unless set: more
 * than the four CURBEs g4vk keeps, so each small draw has a new UBO
 * source), the phong draw again, the other N/2 small draws.
 */
static void
record_mix(VkCommandBuffer cmd, void *ctx)
{
   struct mix *m = ctx;
   struct gfx *g = &m->g;
   const VkDeviceSize zero = 0;
   const float pc[8] = { 1, 1, 0, 0, 1, 1, 1, 1 };
   begin_pass(g, cmd);
   vkCmdPushConstants(cmd, g->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pc);
   vkCmdBindVertexBuffers(cmd, 0, 1, &g->vb[0], &zero);
   for (uint32_t half = 0; half < 2; half++) {
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m->phong);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g->layout,
                              0, 1, &m->pset, 0, NULL);
      vkCmdDraw(cmd, 3 * g->n, 1, 0, 0);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g->flat);
      for (uint32_t i = half * (g->n / 2); i < (half + 1) * (g->n / 2); i++) {
         vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 g->layout, 0, 1, &g->sets[i % g->nsets], 0,
                                 NULL);
         vkCmdDraw(cmd, 3, 1, 3 * i, 0);
      }
   }
   vkCmdEndRenderPass(cmd);
}

static int
run_mix(uint32_t n, int frames)
{
   struct mix m;
   memset(&m, 0, sizeof(m));
   setenv("G4B_SETS", "16", 0);
   gfx_init(&m.g, 256, 256, n, 1);
   m.g.n = n;
   phong_setup(&m.g, &m.phong, &m.pset);
   char label[96];
   snprintf(label, sizeof(label), "mix n=%u sets=%u", n, m.g.nsets);
   run_frames(label, frames, record_mix, &m, n, "draw");
   checksum(&m.g);
   return 0;
}

static void
finish(void)
{
   CHECK(vkDeviceWaitIdle(dev));
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
}

int
main(int argc, char **argv)
{
   if (argc < 3 || (argc < 4 && strcmp(argv[1], "toggle") != 0 &&
                    strcmp(argv[1], "mix") != 0 &&
                    strcmp(argv[1], "uboedge") != 0)) {
      fprintf(stderr, "usage: g4bench draws N variant [frames]\n"
                      "       g4bench fill W H layers flat|tex|tex4|blur [frames] [uvscale]\n"
                      "       g4bench geom N ubo|pc|var8x1|var8x8|list|indexed|offscreen|phong|vue6|vue6line|vue5 [frames]\n"
                      "       g4bench mix N [frames]\n"
                      "       g4bench compute N ssbo|img|imgrw [frames] [size]\n"
                      "       g4bench toggle class|all|progs [frames]\n"
                      "       g4bench uboedge N\n");
      return 2;
   }
   init();
   if (strcmp(argv[1], "uboedge") == 0) {
      const int rc = run_uboedge((uint32_t)atoi(argv[2]));
      finish();
      return rc;
   } else if (strcmp(argv[1], "toggle") == 0) {
      const int rc = run_toggle(argv[2], argc > 3 ? atoi(argv[3]) : 1);
      if (rc != 0)
         return rc;
   } else if (strcmp(argv[1], "draws") == 0) {
      struct gfx g = { 0 };
      g.n = (uint32_t)atoi(argv[2]);
      g.variant = -1;
      for (int i = 0; i < V_COUNT; i++)
         if (strcmp(argv[3], variant_names[i]) == 0)
            g.variant = i;
      if (g.variant < 0)
         return 2;
      const int frames = argc > 4 ? atoi(argv[4]) : 100;
      gfx_init(&g, 256, 256, g.n, 1);
      char label[96];
      if (g.nsets == 2)
         snprintf(label, sizeof(label), "draws %s n=%u", argv[3], g.n);
      else
         snprintf(label, sizeof(label), "draws %s n=%u sets=%u", argv[3],
                  g.n, g.nsets);
      run_frames(label, frames, record_draws, &g, g.n, "draw");
      checksum(&g);
   } else if (strcmp(argv[1], "fill") == 0 && argc >= 6) {
      struct gfx g = { 0 };
      const uint32_t w = (uint32_t)atoi(argv[2]), h = (uint32_t)atoi(argv[3]);
      g.n = (uint32_t)atoi(argv[4]);
      const int frames = argc > 6 ? atoi(argv[6]) : 50;
      const float uvscale = argc > 7 ? (float)atof(argv[7]) : 4.0f;
      const int kind = strcmp(argv[5], "flat") == 0 ? 0 :
                       strcmp(argv[5], "tex") == 0 ? 1 :
                       strcmp(argv[5], "blur") == 0 ? 3 : 2;
      gfx_init(&g, w, h, 0, kind ? 2 : 1);
      g.fill_pipe = kind == 0 ? g.flat_blend : kind == 1 ? g.tex_blend :
                    kind == 3 ? g.blur : g.tex4_blend;
      g.ubo[0][3] = 0.25f;
      /* blur (shaders/blur.frag, vkmark's effect2d blur): the steps are the
       * colour's first two components, one texel of the target as vkmark
       * sets them.
       */
      if (kind == 3) {
         g.ubo[0][0] = 1.0f / (float)w;
         g.ubo[0][1] = 1.0f / (float)h;
      }
      g.ubo[0][6] = g.ubo[0][7] = uvscale;
      char label[96];
      snprintf(label, sizeof(label), "fill %s %ux%u layers=%u", argv[5], w, h,
               g.n);
      run_frames(label, frames, record_fill, &g, (double)g.n * w * h / 1e6,
                 "Mpixel");
      checksum(&g);
   } else if (strcmp(argv[1], "geom") == 0) {
      const int rc = run_geom((uint32_t)atoi(argv[2]), argv[3],
                              argc > 4 ? atoi(argv[4]) : 100);
      if (rc != 0)
         return rc;
   } else if (strcmp(argv[1], "mix") == 0) {
      const int rc = run_mix((uint32_t)atoi(argv[2]),
                             argc > 3 ? atoi(argv[3]) : 100);
      if (rc != 0)
         return rc;
   } else if (strcmp(argv[1], "compute") == 0) {
      const int rc = run_compute((uint32_t)atoi(argv[2]), argv[3],
                                 argc > 4 ? atoi(argv[4]) : 50,
                                 argc > 5 ? (uint32_t)atoi(argv[5]) : 0);
      if (rc != 0)
         return rc;
   } else {
      return 2;
   }
   finish();
   return 0;
}

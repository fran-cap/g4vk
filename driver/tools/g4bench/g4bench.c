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
 *   g4bench fill <W> <H> <layers> flat|tex|tex4 [frames] [uvscale]
 *        <layers> blended full-target triangles; tex samples one 1024x1024
 *        mipmapped trilinear texture, tex4 four of them.
 *   g4bench compute <N> ssbo|img|imgrw [frames] [size]
 *        N dispatches per submit.  ssbo: <size> uints (default 4096) updated
 *        in place; img: imageStore to a <size>x<size> rgba8 image (default
 *        256); imgrw: imageLoad + imageStore.
 *
 * Output per run: ms per frame (record, submit, wait), CPU time per frame,
 * the cost per draw / dispatch / Mpixel and the rate per second, and a
 * checksum of the final frame.
 *
 * Environment: G4B_WARMUP (frames before timing, default 5); G4B_LINEAR_RT=1
 * (render target with linear tiling); G4B_DUMP=<file> writes the final
 * frame of draws and fill as a binary PPM (P6, alpha dropped) for image
 * comparison between drivers or builds.
 * Exit 0 = ran, 2 = API error.
 */
#define _GNU_SOURCE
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
#include "cs_ssbo.h"
#include "cs_img.h"
#include "cs_imgrw.h"

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "%s:%d: %s = %d\n", __FILE__, __LINE__, #x, r_); exit(2); } } while (0)

static VkInstance inst;
static VkPhysicalDevice pdev;
static VkDevice dev;
static VkQueue queue;
static VkCommandPool pool;
static VkPhysicalDeviceMemoryProperties memprops;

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
   VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
   dci.queueCreateInfoCount = 1;
   dci.pQueueCreateInfos = &qci;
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
   uint32_t levels = 0;
   for (uint32_t s = size; s; s >>= 1)
      levels++;
   VkImage img = make_image(VK_FORMAT_R8G8B8A8_UNORM, size, size, levels,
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
   return make_view(img, VK_FORMAT_R8G8B8A8_UNORM, levels);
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
      VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      CHECK(vkBeginCommandBuffer(cmd, &bi));
      rec(cmd, ctx);
      CHECK(vkEndCommandBuffer(cmd));
      const double t1 = now();
      VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
      si.commandBufferCount = 1;
      si.pCommandBuffers = &cmd;
      CHECK(vkQueueSubmit(queue, 1, &si, fence));
      const double t2 = now();
      CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
      const double t3 = now();
      CHECK(vkResetFences(dev, 1, &fence));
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

struct gfx {
   uint32_t w, h;
   VkImage rt;
   VkRenderPass rp;
   VkFramebuffer fb;
   VkPipelineLayout layout;
   VkPipeline flat, flat_blend, tex, tex_blend, tex4_blend;
   VkDescriptorSet sets[2];
   VkBuffer vb[2], big;
   float *ubo[2];
   /* workload */
   uint32_t n;
   int variant;
   VkPipeline fill_pipe;
};

enum { V_SAME, V_PC, V_UBO, V_VB, V_PIPE, V_TEXSAME, V_TEX, V_ALL, V_ONE };
static const char *const variant_names[] = {
   "same", "pc", "ubo", "vb", "pipe", "texsame", "tex", "all", "one" };

struct vertex { float x, y, u, v; };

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
   rs.polygonMode = VK_POLYGON_MODE_FILL;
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
   VkGraphicsPipelineCreateInfo gp = {
      VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
   gp.stageCount = 2;
   gp.pStages = stages;
   gp.pVertexInputState = &vin;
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
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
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
   VkRenderPassCreateInfo rpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
   rpi.attachmentCount = 1;
   rpi.pAttachments = &att;
   rpi.subpassCount = 1;
   rpi.pSubpasses = &sub;
   CHECK(vkCreateRenderPass(dev, &rpi, NULL, &g->rp));
   VkFramebufferCreateInfo fi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
   fi.renderPass = g->rp;
   fi.attachmentCount = 1;
   fi.pAttachments = &rtv;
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
   VkDescriptorSetLayout dsl;
   CHECK(vkCreateDescriptorSetLayout(dev, &li, NULL, &dsl));
   const VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT, 0, 32 };
   VkPipelineLayoutCreateInfo pli = {
      VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
   pli.setLayoutCount = 1;
   pli.pSetLayouts = &dsl;
   pli.pushConstantRangeCount = 1;
   pli.pPushConstantRanges = &pcr;
   CHECK(vkCreatePipelineLayout(dev, &pli, NULL, &g->layout));

   const VkDescriptorPoolSize sizes[2] = {
      { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 },
      { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8 },
   };
   VkDescriptorPoolCreateInfo dpi = {
      VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
   dpi.maxSets = 2;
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
   VkSampler samp;
   CHECK(vkCreateSampler(dev, &si, NULL, &samp));

   /* Textures: 4 large ones for the fill test, 2 small ones otherwise. */
   VkImageView tv[4];
   const uint32_t tsize = need_tex == 2 ? 1024 : 64;
   const uint32_t ntex = need_tex == 2 ? 4 : 2;
   for (uint32_t i = 0; i < 4; i++)
      tv[i] = i < ntex ? make_texture(tsize, i + 1) : tv[i % ntex];

   for (uint32_t s = 0; s < 2; s++) {
      VkDescriptorSetAllocateInfo dai = {
         VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dpool, 1, &dsl };
      CHECK(vkAllocateDescriptorSets(dev, &dai, &g->sets[s]));
      void *map;
      VkBuffer ub = host_buffer(32, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &map);
      g->ubo[s] = map;
      const float u[8] = { 1.0f, s ? 0.5f : 1.0f, s ? 1.0f : 0.5f, 0.5f,
                           0.0f, 0.0f, 1.0f, 1.0f };
      memcpy(map, u, sizeof(u));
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
            samp, tv[(i + s) % 4], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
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
   VkClearValue cv = { 0 };
   cv.color.float32[3] = 1.0f;
   VkRenderPassBeginInfo bi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
   bi.renderPass = g->rp;
   bi.framebuffer = g->fb;
   bi.renderArea = (VkRect2D) { { 0, 0 }, { g->w, g->h } };
   bi.clearValueCount = 1;
   bi.pClearValues = &cv;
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
   if (v == V_TEX || v == V_TEXSAME || v == V_ALL) {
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
                                 g->layout, 0, 1, &g->sets[i & 1], 0, NULL);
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
   if (argc < 4) {
      fprintf(stderr, "usage: g4bench draws N variant [frames]\n"
                      "       g4bench fill W H layers flat|tex|tex4 [frames] [uvscale]\n"
                      "       g4bench compute N ssbo|img|imgrw [frames] [size]\n");
      return 2;
   }
   init();
   if (strcmp(argv[1], "draws") == 0) {
      struct gfx g = { 0 };
      g.n = (uint32_t)atoi(argv[2]);
      g.variant = -1;
      for (int i = 0; i < 9; i++)
         if (strcmp(argv[3], variant_names[i]) == 0)
            g.variant = i;
      if (g.variant < 0)
         return 2;
      const int frames = argc > 4 ? atoi(argv[4]) : 100;
      gfx_init(&g, 256, 256, g.n, 1);
      char label[96];
      snprintf(label, sizeof(label), "draws %s n=%u", argv[3], g.n);
      run_frames(label, frames, record_draws, &g, g.n, "draw");
      checksum(&g);
   } else if (strcmp(argv[1], "fill") == 0 && argc >= 6) {
      struct gfx g = { 0 };
      const uint32_t w = (uint32_t)atoi(argv[2]), h = (uint32_t)atoi(argv[3]);
      g.n = (uint32_t)atoi(argv[4]);
      const int frames = argc > 6 ? atoi(argv[6]) : 50;
      const float uvscale = argc > 7 ? (float)atof(argv[7]) : 4.0f;
      const int kind = strcmp(argv[5], "flat") == 0 ? 0 :
                       strcmp(argv[5], "tex") == 0 ? 1 : 2;
      gfx_init(&g, w, h, 0, kind ? 2 : 1);
      g.fill_pipe = kind == 0 ? g.flat_blend : kind == 1 ? g.tex_blend
                                                         : g.tex4_blend;
      g.ubo[0][3] = 0.25f;
      g.ubo[0][6] = g.ubo[0][7] = uvscale;
      char label[96];
      snprintf(label, sizeof(label), "fill %s %ux%u layers=%u", argv[5], w, h,
               g.n);
      run_frames(label, frames, record_fill, &g, (double)g.n * w * h / 1e6,
                 "Mpixel");
      checksum(&g);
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

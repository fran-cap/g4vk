/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * presentcheck: no frame may reach the X server before it is rendered, and
 * no frame may be older than one shown before.
 *
 *   presentcheck render [options]   a window and a present loop
 *     -m immediate|mailbox|fifo     present mode (default fifo)
 *     -f                            fullscreen: a window of the root's size
 *     -W w -H h                     window size otherwise (default 640x480)
 *     -s seconds                    run time (default 20)
 *     -i iters                      loop count of the slow pass (default 64)
 *     -n                            present without wait semaphores (the
 *                                   rendering was submitted before on the
 *                                   same queue; only implicit sync orders
 *                                   the X server's read after it)
 *     -t                            enable timelineSemaphore (a device in
 *                                   g4vk's DEFERRED submit mode)
 *     -w ms                         with -t: every render submission waits
 *                                   for a timeline value that another thread
 *                                   signals that many ms after the submission
 *     -o file                       write the window id there once mapped
 *   presentcheck grab <window> [-s seconds] [-x strip] [-T] [-d file]
 *                                   read the window back (GetImage) as fast
 *                                   as possible and check every grab
 *     -x strip                      only a centred vertical strip of that
 *                                   width (full height): more grabs per
 *                                   second
 *     -T                            tearing allowed (IMMEDIATE): two frames
 *                                   one apart, split at one row
 *     -d file                       the first failing grab as a PPM
 *
 * Frame N is drawn as: a load-op clear of the whole image to a poison
 * colour (255, 0, 255), then one triangle over the whole image whose pixel
 * shader runs a loop of -i iterations of math-unit work and writes the
 * frame's colour: R = (N & 15) << 4 | 8, G = ((N >> 4) & 15) << 4 | 8,
 * B = ((N >> 8) & 15) << 4 | 8.  Every valid channel has 8 in its low
 * nibble, which neither the poison colour nor black has.  An X server read
 * that comes before the frame's render has finished shows the poison
 * colour (or a part of it), or the image's previous frame (N minus the
 * image count), which is older than a frame already seen.
 *
 * A grab is valid when every row is uniform and valid and all rows show
 * one frame (with -T: two frames one apart, the rows of each contiguous);
 * the frame numbers must not decrease from one grab to the next (frame
 * numbers are 12 bits; the reader unwraps them).  Grabs before the first
 * valid one (the window before its first present) are not counted.  Exit
 * status 0: every counted grab valid; 1: at least one failure; 2: setup.
 */

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xcb/xcb.h>
#define VK_USE_PLATFORM_XCB_KHR
#include <vulkan/vulkan.h>

#include "tri_spv.h"
#include "slow_spv.h"

#define FRAMES_IN_FLIGHT 2
#define MAX_IMAGES 8

static double
now_s(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec + ts.tv_nsec * 1e-9;
}

#define CHECK(x)                                                         \
   do {                                                                  \
      VkResult r_ = (x);                                                 \
      if (r_ != VK_SUCCESS) {                                            \
         fprintf(stderr, "presentcheck: %s failed: %d (line %d)\n", #x,  \
                 r_, __LINE__);                                          \
         exit(2);                                                        \
      }                                                                  \
   } while (0)

static void
frame_colour(uint32_t n, float c[4])
{
   c[0] = (float)(((n & 15) << 4) | 8) / 255.0f;
   c[1] = (float)((((n >> 4) & 15) << 4) | 8) / 255.0f;
   c[2] = (float)((((n >> 8) & 15) << 4) | 8) / 255.0f;
   c[3] = 1.0f;
}

/* ------------------------------------------------------------------------
 * Timeline signaller (-w)
 * ------------------------------------------------------------------------ */

struct signaller {
   pthread_t thread;
   pthread_mutex_t lock;
   pthread_cond_t cond;
   uint64_t requested, signalled;
   bool quit;
   unsigned delay_us;
   VkDevice device;
   VkSemaphore timeline;
   PFN_vkSignalSemaphoreKHR signal;
};

static void *
signaller_main(void *data)
{
   struct signaller *s = data;
   pthread_mutex_lock(&s->lock);
   for (;;) {
      while (!s->quit && s->requested == s->signalled)
         pthread_cond_wait(&s->cond, &s->lock);
      if (s->quit && s->requested == s->signalled)
         break;
      const uint64_t v = s->requested;
      pthread_mutex_unlock(&s->lock);
      usleep(s->delay_us);
      const VkSemaphoreSignalInfoKHR info = {
         .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO_KHR,
         .semaphore = s->timeline,
         .value = v,
      };
      VkResult r = s->signal(s->device, &info);
      if (r != VK_SUCCESS)
         fprintf(stderr, "presentcheck: vkSignalSemaphoreKHR: %d\n", r);
      pthread_mutex_lock(&s->lock);
      s->signalled = v;
   }
   pthread_mutex_unlock(&s->lock);
   return NULL;
}

static void
signaller_request(struct signaller *s, uint64_t v)
{
   pthread_mutex_lock(&s->lock);
   s->requested = v;
   pthread_cond_signal(&s->cond);
   pthread_mutex_unlock(&s->lock);
}

/* ------------------------------------------------------------------------
 * Renderer
 * ------------------------------------------------------------------------ */

static VkShaderModule
make_module(VkDevice dev, const uint32_t *code, size_t size)
{
   const VkShaderModuleCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = size,
      .pCode = code,
   };
   VkShaderModule m;
   CHECK(vkCreateShaderModule(dev, &info, NULL, &m));
   return m;
}

static int
render_main(int argc, char **argv)
{
   VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
   bool fullscreen = false, nowait = false, timeline = false, tlwait = false;
   uint32_t ww = 640, wh = 480, iters = 64, delay_ms = 2;
   double seconds = 20;
   const char *idfile = NULL;
   int o;
   while ((o = getopt(argc, argv, "m:fW:H:s:i:ntw:o:")) != -1) {
      switch (o) {
      case 'm':
         if (!strcmp(optarg, "immediate"))
            mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
         else if (!strcmp(optarg, "mailbox"))
            mode = VK_PRESENT_MODE_MAILBOX_KHR;
         else if (!strcmp(optarg, "fifo"))
            mode = VK_PRESENT_MODE_FIFO_KHR;
         else
            return 2;
         break;
      case 'f': fullscreen = true; break;
      case 'W': ww = atoi(optarg); break;
      case 'H': wh = atoi(optarg); break;
      case 's': seconds = atof(optarg); break;
      case 'i': iters = atoi(optarg); break;
      case 'n': nowait = true; break;
      case 't': timeline = true; break;
      case 'w': tlwait = true; delay_ms = atoi(optarg); break;
      case 'o': idfile = optarg; break;
      default: return 2;
      }
   }
   if (tlwait && !timeline) {
      fprintf(stderr, "presentcheck: -w needs -t\n");
      return 2;
   }

   /* X window: override-redirect (no window manager decoration or
    * placement, stacked above the panel), so that every pixel of it is
    * the application's.
    */
   xcb_connection_t *xc = xcb_connect(NULL, NULL);
   if (xcb_connection_has_error(xc)) {
      fprintf(stderr, "presentcheck: no X display\n");
      return 2;
   }
   xcb_screen_t *scr = xcb_setup_roots_iterator(xcb_get_setup(xc)).data;
   int16_t wx = 64, wy = 64;
   if (fullscreen) {
      wx = wy = 0;
      ww = scr->width_in_pixels;
      wh = scr->height_in_pixels;
   }
   xcb_window_t win = xcb_generate_id(xc);
   const uint32_t vals[] = { scr->black_pixel, 1 };
   xcb_create_window(xc, XCB_COPY_FROM_PARENT, win, scr->root, wx, wy, ww, wh,
                     0, XCB_WINDOW_CLASS_INPUT_OUTPUT, scr->root_visual,
                     XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT, vals);
   xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_NAME,
                       XCB_ATOM_STRING, 8, strlen("presentcheck"),
                       "presentcheck");
   xcb_map_window(xc, win);
   free(xcb_get_geometry_reply(xc, xcb_get_geometry(xc, win), NULL));
   if (idfile != NULL) {
      FILE *f = fopen(idfile, "w");
      if (f == NULL)
         return 2;
      fprintf(f, "0x%x %u %u\n", win, ww, wh);
      fclose(f);
   }

   const char *iext[] = { VK_KHR_SURFACE_EXTENSION_NAME,
                          VK_KHR_XCB_SURFACE_EXTENSION_NAME };
   const VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "presentcheck",
      .apiVersion = VK_API_VERSION_1_1,
   };
   const VkInstanceCreateInfo ici = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app,
      .enabledExtensionCount = 2,
      .ppEnabledExtensionNames = iext,
   };
   VkInstance inst;
   CHECK(vkCreateInstance(&ici, NULL, &inst));
   uint32_t pdc = 1;
   VkPhysicalDevice pd;
   VkResult er = vkEnumeratePhysicalDevices(inst, &pdc, &pd);
   if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || pdc == 0) {
      fprintf(stderr, "presentcheck: no Vulkan device\n");
      return 2;
   }
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(pd, &props);

   const VkXcbSurfaceCreateInfoKHR sci = {
      .sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR,
      .connection = xc,
      .window = win,
   };
   VkSurfaceKHR surf;
   CHECK(vkCreateXcbSurfaceKHR(inst, &sci, NULL, &surf));
   VkBool32 supported = VK_FALSE;
   CHECK(vkGetPhysicalDeviceSurfaceSupportKHR(pd, 0, surf, &supported));
   if (!supported) {
      fprintf(stderr, "presentcheck: queue family 0 cannot present\n");
      return 2;
   }

   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = 0,
      .queueCount = 1,
      .pQueuePriorities = &prio,
   };
   const char *dext[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME,
                          VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME };
   const VkPhysicalDeviceTimelineSemaphoreFeaturesKHR tlf = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES_KHR,
      .timelineSemaphore = VK_TRUE,
   };
   const VkDeviceCreateInfo dci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = timeline ? &tlf : NULL,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &qci,
      .enabledExtensionCount = timeline ? 2 : 1,
      .ppEnabledExtensionNames = dext,
   };
   VkDevice dev;
   CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
   VkQueue queue;
   vkGetDeviceQueue(dev, 0, 0, &queue);

   VkSurfaceCapabilitiesKHR caps;
   CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pd, surf, &caps));
   uint32_t nf = 0;
   CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nf, NULL));
   VkSurfaceFormatKHR fmts[32];
   nf = nf > 32 ? 32 : nf;
   CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(pd, surf, &nf, fmts));
   VkFormat format = VK_FORMAT_UNDEFINED;
   for (uint32_t i = 0; i < nf; i++) {
      if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM)
         format = fmts[i].format;
   }
   if (format == VK_FORMAT_UNDEFINED) {
      fprintf(stderr, "presentcheck: no B8G8R8A8_UNORM surface format\n");
      return 2;
   }
   uint32_t npm = 0;
   VkPresentModeKHR pms[8];
   CHECK(vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surf, &npm, NULL));
   npm = npm > 8 ? 8 : npm;
   CHECK(vkGetPhysicalDeviceSurfacePresentModesKHR(pd, surf, &npm, pms));
   bool have_mode = false;
   for (uint32_t i = 0; i < npm; i++)
      have_mode |= pms[i] == mode;
   if (!have_mode) {
      fprintf(stderr, "presentcheck: present mode %d not supported\n", mode);
      return 2;
   }
   VkExtent2D ext = caps.currentExtent;
   if (ext.width == UINT32_MAX)
      ext = (VkExtent2D) { ww, wh };
   uint32_t nimg = caps.minImageCount > 3 ? caps.minImageCount : 3;
   if (caps.maxImageCount && nimg > caps.maxImageCount)
      nimg = caps.maxImageCount;

   const VkSwapchainCreateInfoKHR swci = {
      .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
      .surface = surf,
      .minImageCount = nimg,
      .imageFormat = format,
      .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
      .imageExtent = ext,
      .imageArrayLayers = 1,
      .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .preTransform = caps.currentTransform,
      .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      .presentMode = mode,
      .clipped = VK_TRUE,
   };
   VkSwapchainKHR sc;
   CHECK(vkCreateSwapchainKHR(dev, &swci, NULL, &sc));
   VkImage images[MAX_IMAGES];
   nimg = MAX_IMAGES;
   CHECK(vkGetSwapchainImagesKHR(dev, sc, &nimg, images));

   const VkAttachmentDescription att = {
      .format = format,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
   };
   const VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
   const VkSubpassDescription sub = {
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1,
      .pColorAttachments = &ref,
   };
   /* The acquire semaphore's wait is at COLOR_ATTACHMENT_OUTPUT; the
    * layout transition from UNDEFINED waits for it too.
    */
   const VkSubpassDependency dep = {
      .srcSubpass = VK_SUBPASS_EXTERNAL,
      .dstSubpass = 0,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .srcAccessMask = 0,
      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
   };
   const VkRenderPassCreateInfo rpci = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &att,
      .subpassCount = 1,
      .pSubpasses = &sub,
      .dependencyCount = 1,
      .pDependencies = &dep,
   };
   VkRenderPass rp;
   CHECK(vkCreateRenderPass(dev, &rpci, NULL, &rp));

   VkImageView views[MAX_IMAGES];
   VkFramebuffer fbs[MAX_IMAGES];
   for (uint32_t i = 0; i < nimg; i++) {
      const VkImageViewCreateInfo vci = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .image = images[i],
         .viewType = VK_IMAGE_VIEW_TYPE_2D,
         .format = format,
         .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
      };
      CHECK(vkCreateImageView(dev, &vci, NULL, &views[i]));
      const VkFramebufferCreateInfo fci = {
         .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
         .renderPass = rp,
         .attachmentCount = 1,
         .pAttachments = &views[i],
         .width = ext.width,
         .height = ext.height,
         .layers = 1,
      };
      CHECK(vkCreateFramebuffer(dev, &fci, NULL, &fbs[i]));
   }

   const VkPushConstantRange pcr = {
      VK_SHADER_STAGE_FRAGMENT_BIT, 0, 24,
   };
   const VkPipelineLayoutCreateInfo plci = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &pcr,
   };
   VkPipelineLayout pl;
   CHECK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));
   VkShaderModule vs = make_module(dev, tri_spv, sizeof(tri_spv));
   VkShaderModule fs = make_module(dev, slow_spv, sizeof(slow_spv));
   const VkPipelineShaderStageCreateInfo stages[2] = {
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" },
   };
   const VkPipelineVertexInputStateCreateInfo vi = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
   };
   const VkPipelineInputAssemblyStateCreateInfo ia = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
   };
   const VkViewport vp = { 0, 0, (float)ext.width, (float)ext.height, 0, 1 };
   const VkRect2D scis = { { 0, 0 }, ext };
   const VkPipelineViewportStateCreateInfo vps = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1,
      .pViewports = &vp,
      .scissorCount = 1,
      .pScissors = &scis,
   };
   const VkPipelineRasterizationStateCreateInfo rs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL,
      .cullMode = VK_CULL_MODE_NONE,
      .lineWidth = 1.0f,
   };
   const VkPipelineMultisampleStateCreateInfo ms = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
   };
   const VkPipelineColorBlendAttachmentState cba = {
      .colorWriteMask = 0xf,
   };
   const VkPipelineColorBlendStateCreateInfo cb = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &cba,
   };
   const VkGraphicsPipelineCreateInfo gpci = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2,
      .pStages = stages,
      .pVertexInputState = &vi,
      .pInputAssemblyState = &ia,
      .pViewportState = &vps,
      .pRasterizationState = &rs,
      .pMultisampleState = &ms,
      .pColorBlendState = &cb,
      .layout = pl,
      .renderPass = rp,
   };
   VkPipeline pipe;
   CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe));

   const VkCommandPoolCreateInfo cpci = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
      .queueFamilyIndex = 0,
   };
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
   VkCommandBuffer cmds[FRAMES_IN_FLIGHT];
   const VkCommandBufferAllocateInfo cbai = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = FRAMES_IN_FLIGHT,
   };
   CHECK(vkAllocateCommandBuffers(dev, &cbai, cmds));
   VkSemaphore acq[FRAMES_IN_FLIGHT], done[FRAMES_IN_FLIGHT];
   VkFence fences[FRAMES_IN_FLIGHT];
   for (int i = 0; i < FRAMES_IN_FLIGHT; i++) {
      const VkSemaphoreCreateInfo semci = {
         .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
      };
      CHECK(vkCreateSemaphore(dev, &semci, NULL, &acq[i]));
      CHECK(vkCreateSemaphore(dev, &semci, NULL, &done[i]));
      const VkFenceCreateInfo fci = {
         .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
         .flags = VK_FENCE_CREATE_SIGNALED_BIT,
      };
      CHECK(vkCreateFence(dev, &fci, NULL, &fences[i]));
   }

   struct signaller sig = { 0 };
   if (tlwait) {
      const VkSemaphoreTypeCreateInfoKHR stci = {
         .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO_KHR,
         .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE_KHR,
         .initialValue = 0,
      };
      const VkSemaphoreCreateInfo semci = {
         .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
         .pNext = &stci,
      };
      CHECK(vkCreateSemaphore(dev, &semci, NULL, &sig.timeline));
      sig.device = dev;
      sig.delay_us = delay_ms * 1000;
      sig.signal = (PFN_vkSignalSemaphoreKHR)
         vkGetDeviceProcAddr(dev, "vkSignalSemaphoreKHR");
      if (sig.signal == NULL)
         return 2;
      pthread_mutex_init(&sig.lock, NULL);
      pthread_cond_init(&sig.cond, NULL);
      pthread_create(&sig.thread, NULL, signaller_main, &sig);
   }

   printf("presentcheck render: %s, window 0x%x %ux%u%s, images %u, "
          "mode %d, iters %u%s%s%s\n", props.deviceName, win, ext.width,
          ext.height, fullscreen ? " fullscreen" : "", nimg, mode, iters,
          nowait ? ", no wait semaphores" : "",
          timeline ? ", timelineSemaphore enabled" : "",
          tlwait ? ", render waits for a host-signalled timeline value" : "");
   if (tlwait)
      printf("presentcheck render: timeline signalled %u ms after each submission\n", delay_ms);
   fflush(stdout);

   volatile float zero = 0.0f;
   const double t0 = now_s();
   uint32_t n = 0, suboptimal = 0;
   while (now_s() - t0 < seconds) {
      n++;
      const int f = n % FRAMES_IN_FLIGHT;
      CHECK(vkWaitForFences(dev, 1, &fences[f], VK_TRUE, UINT64_MAX));
      CHECK(vkResetFences(dev, 1, &fences[f]));
      uint32_t idx;
      VkResult ar = vkAcquireNextImageKHR(dev, sc, UINT64_MAX, acq[f],
                                          VK_NULL_HANDLE, &idx);
      if (ar == VK_SUBOPTIMAL_KHR)
         suboptimal++;
      else if (ar != VK_SUCCESS) {
         fprintf(stderr, "presentcheck: acquire: %d\n", ar);
         return 2;
      }

      VkCommandBuffer cmd = cmds[f];
      const VkCommandBufferBeginInfo bi = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
         .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
      };
      CHECK(vkBeginCommandBuffer(cmd, &bi));
      const VkClearValue poison = { .color = { .float32 = { 1, 0, 1, 1 } } };
      const VkRenderPassBeginInfo rbi = {
         .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
         .renderPass = rp,
         .framebuffer = fbs[idx],
         .renderArea = { { 0, 0 }, ext },
         .clearValueCount = 1,
         .pClearValues = &poison,
      };
      vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      struct { float colour[4]; float zero; int32_t iters; } pc;
      frame_colour(n, pc.colour);
      pc.zero = zero;
      pc.iters = (int32_t)iters;
      vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc),
                         &pc);
      vkCmdDraw(cmd, 3, 1, 0, 0);
      vkCmdEndRenderPass(cmd);
      CHECK(vkEndCommandBuffer(cmd));

      VkSemaphore waits[2] = { acq[f], sig.timeline };
      const VkPipelineStageFlags stages_w[2] = {
         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
      };
      const uint64_t wvals[2] = { 0, n };
      const uint64_t svals[1] = { 0 };
      const VkTimelineSemaphoreSubmitInfoKHR tsi = {
         .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO_KHR,
         .waitSemaphoreValueCount = 2,
         .pWaitSemaphoreValues = wvals,
         .signalSemaphoreValueCount = nowait ? 0 : 1,
         .pSignalSemaphoreValues = svals,
      };
      const VkSubmitInfo si = {
         .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .pNext = tlwait ? &tsi : NULL,
         .waitSemaphoreCount = tlwait ? 2 : 1,
         .pWaitSemaphores = waits,
         .pWaitDstStageMask = stages_w,
         .commandBufferCount = 1,
         .pCommandBuffers = &cmd,
         .signalSemaphoreCount = nowait ? 0 : 1,
         .pSignalSemaphores = &done[f],
      };
      CHECK(vkQueueSubmit(queue, 1, &si, fences[f]));
      if (tlwait)
         signaller_request(&sig, n);

      const VkPresentInfoKHR pi = {
         .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
         .waitSemaphoreCount = nowait ? 0 : 1,
         .pWaitSemaphores = &done[f],
         .swapchainCount = 1,
         .pSwapchains = &sc,
         .pImageIndices = &idx,
      };
      VkResult pr = vkQueuePresentKHR(queue, &pi);
      if (pr == VK_SUBOPTIMAL_KHR)
         suboptimal++;
      else if (pr != VK_SUCCESS) {
         fprintf(stderr, "presentcheck: present: %d\n", pr);
         return 2;
      }
   }
   const double dt = now_s() - t0;
   CHECK(vkDeviceWaitIdle(dev));
   if (tlwait) {
      pthread_mutex_lock(&sig.lock);
      sig.quit = true;
      pthread_cond_signal(&sig.cond);
      pthread_mutex_unlock(&sig.lock);
      pthread_join(sig.thread, NULL);
   }
   printf("presentcheck render: %u frames in %.2f s, %.1f fps, suboptimal %u\n",
          n, dt, n / dt, suboptimal);
   fflush(stdout);
   /* The process exits; the driver and the X connection are torn down by
    * the exit (the check is the reader's).
    */
   return 0;
}

/* ------------------------------------------------------------------------
 * Reader
 * ------------------------------------------------------------------------ */

/* The frame number (0-4095) of an X pixel (BGRX, 24-bit depth), or -1. */
static int
decode(uint32_t px)
{
   const uint32_t b = px & 255, g = (px >> 8) & 255, r = (px >> 16) & 255;
   if ((r & 15) != 8 || (g & 15) != 8 || (b & 15) != 8)
      return -1;
   return (int)((r >> 4) | ((g >> 4) << 4) | ((b >> 4) << 8));
}

/* @v (12 bits) unwrapped near @ref. */
static int64_t
unwrap(int64_t ref, int v)
{
   int d = (v - (int)(ref & 4095)) & 4095;
   if (d >= 2048)
      d -= 4096;
   return ref + d;
}

static void
dump_ppm(const char *path, const uint8_t *data, uint32_t w, uint32_t h)
{
   FILE *f = fopen(path, "wb");
   if (f == NULL)
      return;
   fprintf(f, "P6\n%u %u\n255\n", w, h);
   for (uint32_t i = 0; i < w * h; i++) {
      const uint8_t rgb[3] = { data[4 * i + 2], data[4 * i + 1], data[4 * i] };
      fwrite(rgb, 1, 3, f);
   }
   fclose(f);
}

static int
grab_main(int argc, char **argv)
{
   if (argc < 2)
      return 2;
   const xcb_window_t win = (xcb_window_t)strtoul(argv[1], NULL, 0);
   double seconds = 20;
   uint32_t strip = 0;
   bool tear = false;
   const char *dump = NULL;
   int o;
   optind = 2;
   while ((o = getopt(argc, argv, "s:x:Td:")) != -1) {
      switch (o) {
      case 's': seconds = atof(optarg); break;
      case 'x': strip = atoi(optarg); break;
      case 'T': tear = true; break;
      case 'd': dump = optarg; break;
      default: return 2;
      }
   }
   xcb_connection_t *xc = xcb_connect(NULL, NULL);
   if (xcb_connection_has_error(xc))
      return 2;
   xcb_get_geometry_reply_t *geo =
      xcb_get_geometry_reply(xc, xcb_get_geometry(xc, win), NULL);
   if (geo == NULL) {
      fprintf(stderr, "presentcheck grab: no window 0x%x\n", win);
      return 2;
   }
   const uint32_t W = geo->width, H = geo->height;
   free(geo);
   uint32_t x0 = 0, w = W;
   if (strip > 0 && strip < W) {
      x0 = (W - strip) / 2;
      w = strip;
   }

   uint64_t grabs = 0, pre = 0, valid = 0, torn = 0, bad = 0, older = 0,
            xerr = 0, frames_seen = 0;
   int64_t prev_max = -1, first = -1;
   bool dumped = false;
   unsigned printed = 0;
   int *rowv = malloc(sizeof(int) * H);
   const double t0 = now_s();
   while (now_s() - t0 < seconds) {
      xcb_get_image_cookie_t ck =
         xcb_get_image(xc, XCB_IMAGE_FORMAT_Z_PIXMAP, win, x0, 0, w, H, ~0u);
      xcb_generic_error_t *err = NULL;
      xcb_get_image_reply_t *rep = xcb_get_image_reply(xc, ck, &err);
      if (rep == NULL) {
         xerr++;
         free(err);
         if (xerr > 100)
            break;
         usleep(1000);
         continue;
      }
      const double t = now_s() - t0;
      grabs++;
      const uint8_t *data = xcb_get_image_data(rep);
      const uint32_t len = xcb_get_image_data_length(rep);
      if (len < w * H * 4 || rep->depth < 24) {
         fprintf(stderr, "presentcheck grab: unexpected image (depth %u, %u "
                 "bytes)\n", rep->depth, len);
         free(rep);
         return 2;
      }
      /* Rows: each uniform and valid. */
      const char *why = NULL;
      uint32_t why_row = 0, why_px = 0;
      for (uint32_t y = 0; y < H; y++) {
         const uint32_t *row = (const uint32_t *)(data + (size_t)y * w * 4);
         const uint32_t p0 = row[0] & 0xffffff;
         int v = decode(p0);
         for (uint32_t x = 1; x < w && v >= 0; x++) {
            if ((row[x] & 0xffffff) != p0) {
               v = -2;
               why_px = row[x] & 0xffffff;
            }
         }
         rowv[y] = v;
         if (v < 0 && why == NULL) {
            why = v == -1 ? "invalid colour" : "row not uniform";
            why_row = y;
            if (v == -1)
               why_px = p0;
         }
      }
      /* Runs of rows. */
      int runs = 0, rv[3] = { 0 };
      for (uint32_t y = 0; why == NULL && y < H; y++) {
         if (y == 0 || rowv[y] != rowv[y - 1]) {
            if (runs == 3) {
               why = "more than two frames";
               why_row = y;
               break;
            }
            rv[runs++] = rowv[y];
         }
      }
      if (why == NULL && runs >= 2) {
         if (!tear)
            why = "two frames in one grab";
         else if (runs > 2)
            why = "more than two frames";
         else {
            const int d = (rv[0] - rv[1]) & 4095;
            if (d != 1 && d != 4095)
               why = "torn between frames more than one apart";
         }
      }
      if (first < 0) {
         if (why != NULL) {
            /* The window before its first present. */
            pre++;
            free(rep);
            continue;
         }
         first = rv[0];
         prev_max = rv[0];
      }
      int64_t lo = 0, hi = 0;
      if (why == NULL) {
         lo = hi = unwrap(prev_max, rv[0]);
         for (int i = 1; i < runs; i++) {
            const int64_t a = unwrap(prev_max, rv[i]);
            lo = a < lo ? a : lo;
            hi = a > hi ? a : hi;
         }
         if (lo < prev_max)
            why = "older than a frame shown before";
      }
      if (why != NULL) {
         if (!strcmp(why, "older than a frame shown before"))
            older++;
         else
            bad++;
         if (printed < 20) {
            printf("FAIL grab %llu at %.3f s: %s (row %u, pixel 0x%06x; "
                   "previous frame %lld, this grab %lld..%lld)\n",
                   (unsigned long long)grabs, t, why, why_row, why_px,
                   (long long)prev_max, (long long)lo, (long long)hi);
            printed++;
         }
         if (dump != NULL && !dumped) {
            dump_ppm(dump, data, w, H);
            dumped = true;
         }
      } else {
         valid++;
         if (runs == 2)
            torn++;
         if (hi > prev_max)
            frames_seen += hi - prev_max;
         prev_max = hi;
      }
      free(rep);
   }
   const double dt = now_s() - t0;
   printf("presentcheck grab: window 0x%x %ux%u (grabbed %ux%u at x %u), "
          "%llu grabs in %.1f s (%.1f/s), before the first frame %llu, "
          "valid %llu (torn %llu), bad %llu, older %llu, X errors %llu, "
          "frames advanced %llu (first %lld, last %lld)\n",
          win, W, H, w, H, x0, (unsigned long long)grabs, dt, grabs / dt,
          (unsigned long long)pre, (unsigned long long)valid,
          (unsigned long long)torn, (unsigned long long)bad,
          (unsigned long long)older, (unsigned long long)xerr,
          (unsigned long long)frames_seen, (long long)first,
          (long long)prev_max);
   free(rowv);
   if (valid == 0)
      return 2;
   return bad || older ? 1 : 0;
}

int
main(int argc, char **argv)
{
   if (argc >= 2 && !strcmp(argv[1], "render"))
      return render_main(argc - 1, argv + 1);
   if (argc >= 3 && !strcmp(argv[1], "grab"))
      return grab_main(argc - 1, argv + 1);
   fprintf(stderr, "usage: presentcheck render [-m immediate|mailbox|fifo] "
           "[-f] [-W w -H h] [-s s] [-i iters] [-n] [-t [-w ms]] [-o idfile]\n"
           "       presentcheck grab <window> [-s s] [-x strip] [-T] "
           "[-d file.ppm]\n");
   return 2;
}

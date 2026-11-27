/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P4 (runner + corpus tooling).  g4sim_vkrun: loads one Vulkan ICD
 * library directly (dlopen + vk_icdGetInstanceProcAddr, no loader), reads a
 * shader test file (tests/README.md section 4, kind: shader), builds the
 * pipeline, renders one off-screen draw and writes the read-back as a .g4i
 * file (g4sim_private.h section 7).
 *
 *   g4sim_vkrun --icd <libvulkan_*.so> [options] test.g4t
 *
 * Run against libvulkan_lvp.so for the reference image, and against
 * libvulkan_intel_gen4.so under the no-op drm-shim with --capture-dir for
 * the draw capture (its read-back is meaningless under the shim until tier
 * 3b).
 *
 * The draw: one colour attachment of the test's target size and format,
 * optimal tiling, cleared to zero (loadOp CLEAR), two triangles (triangle
 * list, 6 vertices) covering the whole target with vertex positions
 * (+-1, +-1, 0.5, 1.0) from a vertex buffer at location 0
 * (R32G32B32A32_SFLOAT, binding 0, stride 16), no depth, no blending, cull
 * none, one push-constant range for the vertex and fragment stages holding
 * the test's "push" values, then a copy of the attachment into a buffer.
 * With "samples: 4" the colour attachment has 4 samples
 * (rasterizationSamples 4, no sample shading) and is resolved into the
 * target by the subpass's resolve attachment; the target is read back.
 * A "vs" GLSL block receives the same vertex buffer at location 0.
 *
 * Shaders: GLSL blocks are compiled with
 *   glslangValidator -V --target-env vulkan1.1 -o <x>.spv <x>.{vert,frag}
 * and spvasm blocks with
 *   spirv-as --target-env vulkan1.1 -o <x>.spv <x>.spvasm
 * (programs from --glslang / --spirv-as, default from PATH).  With
 * --spv-dir DIR the SPIR-V is kept in DIR/vs.spv and DIR/fs.spv, and an
 * existing file there is used instead of compiling again (the corpus
 * driver compiles once and runs both ICDs on the same SPIR-V).
 *
 * Environment set by the runner itself, before the ICD is loaded:
 *   MESA_SHADER_CACHE_DISABLE=true     always (no disk cache across runs,
 *                                      so G4VK_DEBUG variants recompile)
 *   <VAR>=<value>                      for every --env VAR=value
 *   with --capture-dir DIR:
 *     G4VK_DEBUG=<previous value>,capture   ("capture" if unset)
 *     G4VK_CAPTURE_DIR=DIR
 *     G4VK_CAPTURE_FILTER=app
 *     G4VK_CAPTURE_MAX=1
 *     G4VK_CAPTURE_NOTE=<test name>          (unless already set)
 *   with --shim LIB (the process re-executes itself once so that the
 *   preload takes effect):
 *     LD_PRELOAD=LIB[:<previous value>]
 *     INTEL_STUB_GPU_PLATFORM=g4x            (unless already set; --platform)
 *
 * Output on stdout, one "key: value" per line: device, target, image (the
 * .g4i written), capture-files (number of .g4c files that appeared in the
 * capture directory during the run).
 *
 * Exit status: 0 the draw was recorded, submitted and read back; 2 usage
 * or input error; 3 unsupported (format, ICD entry point, device); 4 shader
 * compilation failed; 5 the ICD refused the graphics pipeline; 6 any other
 * Vulkan error (including a fence timeout).
 */

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <vulkan/vulkan.h>

#include "g4sim_private.h"

extern char **environ;

enum {
   EXIT_OK = 0,
   EXIT_USAGE = 2,
   EXIT_UNSUPPORTED = 3,
   EXIT_COMPILE = 4,
   EXIT_PIPELINE = 5,
   EXIT_VULKAN = 6,
};

#define MAX_PUSH_WORDS 32 /* 128 bytes, the Vulkan 1.1 minimum maxPushConstantsSize */

/* ------------------------------------------------------------------------
 * Formats
 * ------------------------------------------------------------------------ */

struct fmt_info {
   const char *name;
   VkFormat format;
   uint32_t texel_size;
};

static const struct fmt_info formats[] = {
   { "r32g32b32a32_sfloat", VK_FORMAT_R32G32B32A32_SFLOAT, 16 },
   { "r32g32b32a32_uint", VK_FORMAT_R32G32B32A32_UINT, 16 },
   { "r32g32b32a32_sint", VK_FORMAT_R32G32B32A32_SINT, 16 },
   { "r32g32_sfloat", VK_FORMAT_R32G32_SFLOAT, 8 },
   { "r32g32_uint", VK_FORMAT_R32G32_UINT, 8 },
   { "r32g32_sint", VK_FORMAT_R32G32_SINT, 8 },
   { "r32_sfloat", VK_FORMAT_R32_SFLOAT, 4 },
   { "r32_uint", VK_FORMAT_R32_UINT, 4 },
   { "r32_sint", VK_FORMAT_R32_SINT, 4 },
   { "r16g16b16a16_sfloat", VK_FORMAT_R16G16B16A16_SFLOAT, 8 },
   { "r16g16b16a16_unorm", VK_FORMAT_R16G16B16A16_UNORM, 8 },
   { "r16g16b16a16_uint", VK_FORMAT_R16G16B16A16_UINT, 8 },
   { "r16g16b16a16_sint", VK_FORMAT_R16G16B16A16_SINT, 8 },
   { "r16_sfloat", VK_FORMAT_R16_SFLOAT, 2 },
   { "r8g8b8a8_unorm", VK_FORMAT_R8G8B8A8_UNORM, 4 },
   { "r8g8b8a8_snorm", VK_FORMAT_R8G8B8A8_SNORM, 4 },
   { "r8g8b8a8_uint", VK_FORMAT_R8G8B8A8_UINT, 4 },
   { "r8g8b8a8_sint", VK_FORMAT_R8G8B8A8_SINT, 4 },
   { "b8g8r8a8_unorm", VK_FORMAT_B8G8R8A8_UNORM, 4 },
   { "r8_unorm", VK_FORMAT_R8_UNORM, 1 },
   { "r8_uint", VK_FORMAT_R8_UINT, 1 },
};

static const struct fmt_info *
find_format(const char *name)
{
   for (unsigned i = 0; i < ARRAY_SIZE(formats); i++) {
      if (strcmp(formats[i].name, name) == 0)
         return &formats[i];
   }
   return NULL;
}

/* ------------------------------------------------------------------------
 * Messages
 * ------------------------------------------------------------------------ */

static const char *test_label = "g4sim_vkrun";

static void PRINTFLIKE(1, 2)
errorf(const char *fmt, ...)
{
   va_list ap;
   fprintf(stderr, "g4sim_vkrun: %s: ", test_label);
   va_start(ap, fmt);
   vfprintf(stderr, fmt, ap);
   va_end(ap);
   fputc('\n', stderr);
}

static const char *
vk_result_name(VkResult r)
{
   switch (r) {
#define R(x) case x: return #x
   R(VK_SUCCESS);
   R(VK_NOT_READY);
   R(VK_TIMEOUT);
   R(VK_INCOMPLETE);
   R(VK_ERROR_OUT_OF_HOST_MEMORY);
   R(VK_ERROR_OUT_OF_DEVICE_MEMORY);
   R(VK_ERROR_INITIALIZATION_FAILED);
   R(VK_ERROR_DEVICE_LOST);
   R(VK_ERROR_MEMORY_MAP_FAILED);
   R(VK_ERROR_LAYER_NOT_PRESENT);
   R(VK_ERROR_EXTENSION_NOT_PRESENT);
   R(VK_ERROR_FEATURE_NOT_PRESENT);
   R(VK_ERROR_INCOMPATIBLE_DRIVER);
   R(VK_ERROR_TOO_MANY_OBJECTS);
   R(VK_ERROR_FORMAT_NOT_SUPPORTED);
   R(VK_ERROR_UNKNOWN);
   R(VK_ERROR_INVALID_SHADER_NV);
#undef R
   default:
      return "VkResult";
   }
}

/* ------------------------------------------------------------------------
 * Entry points, resolved through vk_icdGetInstanceProcAddr and
 * vkGetDeviceProcAddr.
 * ------------------------------------------------------------------------ */

typedef VkResult (VKAPI_PTR *PFN_icdNegotiate)(uint32_t *version);

#define GLOBAL_FUNCS(X)                                                      \
   X(CreateInstance)

#define INSTANCE_FUNCS(X)                                                    \
   X(DestroyInstance)                                                        \
   X(EnumeratePhysicalDevices)                                               \
   X(GetPhysicalDeviceProperties)                                            \
   X(GetPhysicalDeviceQueueFamilyProperties)                                 \
   X(GetPhysicalDeviceMemoryProperties)                                      \
   X(GetPhysicalDeviceFormatProperties)                                      \
   X(CreateDevice)                                                           \
   X(GetDeviceProcAddr)

#define DEVICE_FUNCS(X)                                                      \
   X(DestroyDevice)                                                          \
   X(GetDeviceQueue)                                                         \
   X(CreateImage)                                                            \
   X(DestroyImage)                                                           \
   X(GetImageMemoryRequirements)                                             \
   X(BindImageMemory)                                                        \
   X(CreateImageView)                                                        \
   X(DestroyImageView)                                                       \
   X(CreateBuffer)                                                           \
   X(DestroyBuffer)                                                          \
   X(GetBufferMemoryRequirements)                                            \
   X(BindBufferMemory)                                                       \
   X(AllocateMemory)                                                         \
   X(FreeMemory)                                                             \
   X(MapMemory)                                                              \
   X(UnmapMemory)                                                            \
   X(InvalidateMappedMemoryRanges)                                           \
   X(CreateRenderPass)                                                       \
   X(DestroyRenderPass)                                                      \
   X(CreateFramebuffer)                                                      \
   X(DestroyFramebuffer)                                                     \
   X(CreateShaderModule)                                                     \
   X(DestroyShaderModule)                                                    \
   X(CreatePipelineLayout)                                                   \
   X(DestroyPipelineLayout)                                                  \
   X(CreateGraphicsPipelines)                                                \
   X(DestroyPipeline)                                                        \
   X(CreateCommandPool)                                                      \
   X(DestroyCommandPool)                                                     \
   X(AllocateCommandBuffers)                                                 \
   X(BeginCommandBuffer)                                                     \
   X(EndCommandBuffer)                                                       \
   X(CmdBeginRenderPass)                                                     \
   X(CmdEndRenderPass)                                                       \
   X(CmdBindPipeline)                                                        \
   X(CmdBindVertexBuffers)                                                   \
   X(CmdPushConstants)                                                       \
   X(CmdDraw)                                                                \
   X(CmdCopyImageToBuffer)                                                   \
   X(CmdPipelineBarrier)                                                     \
   X(CreateFence)                                                            \
   X(DestroyFence)                                                           \
   X(WaitForFences)                                                          \
   X(QueueSubmit)                                                            \
   X(DeviceWaitIdle)

struct vk {
   void *lib;
   PFN_vkGetInstanceProcAddr gipa;
#define DECL(name) PFN_vk##name name;
   GLOBAL_FUNCS(DECL)
   INSTANCE_FUNCS(DECL)
   DEVICE_FUNCS(DECL)
#undef DECL
};

static int
load_icd(struct vk *vk, const char *path)
{
   vk->lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
   if (!vk->lib) {
      errorf("dlopen %s: %s", path, dlerror());
      return EXIT_USAGE;
   }
   PFN_icdNegotiate negotiate =
      (PFN_icdNegotiate)dlsym(vk->lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
   if (negotiate) {
      uint32_t version = 5;
      if (negotiate(&version) != VK_SUCCESS) {
         errorf("%s: vk_icdNegotiateLoaderICDInterfaceVersion failed", path);
         return EXIT_UNSUPPORTED;
      }
   }
   vk->gipa = (PFN_vkGetInstanceProcAddr)dlsym(vk->lib, "vk_icdGetInstanceProcAddr");
   if (!vk->gipa) {
      errorf("%s exports no vk_icdGetInstanceProcAddr", path);
      return EXIT_UNSUPPORTED;
   }
#define LOAD(name)                                                           \
   vk->name = (PFN_vk##name)vk->gipa(VK_NULL_HANDLE, "vk" #name);            \
   if (!vk->name) {                                                          \
      errorf("no global entry point vk" #name);                              \
      return EXIT_UNSUPPORTED;                                               \
   }
   GLOBAL_FUNCS(LOAD)
#undef LOAD
   return EXIT_OK;
}

static int
load_instance_funcs(struct vk *vk, VkInstance inst)
{
#define LOAD(name)                                                           \
   vk->name = (PFN_vk##name)vk->gipa(inst, "vk" #name);                      \
   if (!vk->name) {                                                          \
      errorf("no instance entry point vk" #name);                            \
      return EXIT_UNSUPPORTED;                                               \
   }
   INSTANCE_FUNCS(LOAD)
#undef LOAD
   return EXIT_OK;
}

static int
load_device_funcs(struct vk *vk, VkDevice dev)
{
#define LOAD(name)                                                           \
   vk->name = (PFN_vk##name)vk->GetDeviceProcAddr(dev, "vk" #name);          \
   if (!vk->name) {                                                          \
      errorf("no device entry point vk" #name);                              \
      return EXIT_UNSUPPORTED;                                               \
   }
   DEVICE_FUNCS(LOAD)
#undef LOAD
   return EXIT_OK;
}

/* ------------------------------------------------------------------------
 * Test description
 * ------------------------------------------------------------------------ */

static const char fullscreen_vs[] =
   "#version 450\n"
   "layout(location = 0) in vec4 g4_position;\n"
   "void main()\n"
   "{\n"
   "   gl_Position = g4_position;\n"
   "}\n";

static const float quad[6][4] = {
   { -1.0f, -1.0f, 0.5f, 1.0f }, { 1.0f, -1.0f, 0.5f, 1.0f },
   { -1.0f, 1.0f, 0.5f, 1.0f },  { -1.0f, 1.0f, 0.5f, 1.0f },
   { 1.0f, -1.0f, 0.5f, 1.0f },  { 1.0f, 1.0f, 0.5f, 1.0f },
};

enum src_kind { SRC_GLSL, SRC_SPVASM };

struct shader_src {
   enum src_kind kind;
   const char *text;
};

struct test_desc {
   const char *name;
   uint32_t width, height;
   const struct fmt_info *fmt;
   struct shader_src vs, fs;
   uint32_t push[MAX_PUSH_WORDS];
   unsigned push_words;
   uint32_t samples;   /* 1 or 4: a 4-sample attachment resolved into the target */
};

static int
parse_push(struct test_desc *t, const struct g4t_entry *e)
{
   char *copy = strdup(e->value);
   char *save = NULL;
   char *tok = strtok_r(copy, " \t", &save);
   int ret = EXIT_OK;
   if (!tok || (strcmp(tok, "f32") && strcmp(tok, "i32") && strcmp(tok, "u32"))) {
      errorf("line %u: push: expected f32, i32 or u32", e->line);
      free(copy);
      return EXIT_USAGE;
   }
   const char type = tok[0];
   while ((tok = strtok_r(NULL, " \t", &save))) {
      if (t->push_words >= MAX_PUSH_WORDS) {
         errorf("line %u: more than %u push-constant words", e->line,
                MAX_PUSH_WORDS);
         ret = EXIT_USAGE;
         break;
      }
      char *end = NULL;
      uint32_t word;
      errno = 0;
      if (type == 'f') {
         float f = strtof(tok, &end);
         memcpy(&word, &f, sizeof(word));
      } else if (type == 'i') {
         word = (uint32_t)(int32_t)strtol(tok, &end, 0);
      } else {
         word = (uint32_t)strtoul(tok, &end, 0);
      }
      if (errno || !end || *end) {
         errorf("line %u: push: bad value '%s'", e->line, tok);
         ret = EXIT_USAGE;
         break;
      }
      t->push[t->push_words++] = word;
   }
   free(copy);
   return ret;
}

static int
parse_test(struct test_desc *t, const struct g4t_file *f)
{
   memset(t, 0, sizeof(*t));
   const struct g4t_entry *e = g4t_get(f, "name", 0);
   t->name = e ? e->value : f->path;
   test_label = t->name;

   e = g4t_get(f, "kind", 0);
   if (!e || strcmp(e->value, "shader") != 0) {
      errorf("kind is not 'shader'");
      return EXIT_USAGE;
   }

   e = g4t_get(f, "target", 0);
   if (!e) {
      errorf("no target");
      return EXIT_USAGE;
   }
   char fmt_name[64];
   if (sscanf(e->value, "%ux%u %63s", &t->width, &t->height, fmt_name) != 3 ||
       t->width == 0 || t->height == 0 || t->width > 4096 || t->height > 4096) {
      errorf("line %u: target: expected '<W>x<H> <format>'", e->line);
      return EXIT_USAGE;
   }
   t->fmt = find_format(fmt_name);
   if (!t->fmt) {
      errorf("line %u: target format '%s' not known to the runner", e->line,
             fmt_name);
      return EXIT_UNSUPPORTED;
   }

   const struct g4t_entry *vs = g4t_get(f, "vs", 0);
   const struct g4t_entry *vs_asm = g4t_get(f, "vs-spvasm", 0);
   if (vs && vs_asm) {
      errorf("both vs and vs-spvasm given");
      return EXIT_USAGE;
   }
   if (vs_asm) {
      t->vs = (struct shader_src){ SRC_SPVASM, vs_asm->value };
   } else if (!vs || (!vs->is_block && strcmp(vs->value, "fullscreen") == 0)) {
      t->vs = (struct shader_src){ SRC_GLSL, fullscreen_vs };
   } else if (vs->is_block) {
      t->vs = (struct shader_src){ SRC_GLSL, vs->value };
   } else {
      errorf("line %u: vs: expected 'fullscreen' or a GLSL block", vs->line);
      return EXIT_USAGE;
   }

   const struct g4t_entry *fs = g4t_get(f, "fs", 0);
   const struct g4t_entry *fs_asm = g4t_get(f, "fs-spvasm", 0);
   if ((fs != NULL) == (fs_asm != NULL)) {
      errorf("exactly one of fs and fs-spvasm is required");
      return EXIT_USAGE;
   }
   t->fs = fs ? (struct shader_src){ SRC_GLSL, fs->value }
              : (struct shader_src){ SRC_SPVASM, fs_asm->value };

   for (unsigned i = 0; (e = g4t_get(f, "push", i)); i++) {
      int r = parse_push(t, e);
      if (r)
         return r;
   }

   t->samples = 1;
   e = g4t_get(f, "samples", 0);
   if (e) {
      if (strcmp(e->value, "1") == 0) {
         t->samples = 1;
      } else if (strcmp(e->value, "4") == 0) {
         t->samples = 4;
      } else {
         errorf("line %u: samples: expected 1 or 4", e->line);
         return EXIT_USAGE;
      }
      /* The resolve averages: float and normalized targets only. */
      if (t->samples == 4 && (strstr(t->fmt->name, "int") != NULL)) {
         errorf("line %u: samples 4 needs a float or normalized target",
                e->line);
         return EXIT_USAGE;
      }
   }
   return EXIT_OK;
}

/* ------------------------------------------------------------------------
 * Shader compilation
 * ------------------------------------------------------------------------ */

struct options {
   const char *icd;
   const char *out;
   const char *spv_dir;
   const char *capture_dir;
   const char *shim;
   const char *platform;
   const char *glslang;
   const char *spirv_as;
   const char *test;
};

static bool
file_exists(const char *path)
{
   struct stat st;
   return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static int
write_file(const char *path, const void *data, size_t size)
{
   FILE *f = fopen(path, "wb");
   if (!f) {
      errorf("cannot write %s: %s", path, strerror(errno));
      return EXIT_USAGE;
   }
   const bool ok = fwrite(data, 1, size, f) == size;
   if (fclose(f) != 0 || !ok) {
      errorf("cannot write %s", path);
      return EXIT_USAGE;
   }
   return EXIT_OK;
}

static void *
read_file(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   void *data = NULL;
   if (fseek(f, 0, SEEK_END) == 0) {
      const long n = ftell(f);
      if (n > 0 && fseek(f, 0, SEEK_SET) == 0) {
         data = malloc((size_t)n);
         if (data && fread(data, 1, (size_t)n, f) != (size_t)n) {
            free(data);
            data = NULL;
         }
         *size = (size_t)n;
      }
   }
   fclose(f);
   return data;
}

/* Runs argv[0] from PATH with its stdout sent to our stderr (glslang prints
 * its diagnostics on stdout).  Returns the exit status, or -1.
 */
static int
run_tool(char *const argv[])
{
   posix_spawn_file_actions_t fa;
   posix_spawn_file_actions_init(&fa);
   posix_spawn_file_actions_adddup2(&fa, STDERR_FILENO, STDOUT_FILENO);
   pid_t pid;
   const int err = posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ);
   posix_spawn_file_actions_destroy(&fa);
   if (err) {
      errorf("cannot run %s: %s", argv[0], strerror(err));
      return -1;
   }
   int status;
   while (waitpid(pid, &status, 0) < 0) {
      if (errno != EINTR)
         return -1;
   }
   return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* Compiles one stage into <dir>/<stage>.spv unless that file exists. */
static int
compile_stage(const struct options *o, const char *dir, const char *stage,
              const struct shader_src *src)
{
   char spv[1024], in[1024];
   snprintf(spv, sizeof(spv), "%s/%s.spv", dir, stage);
   if (file_exists(spv))
      return EXIT_OK;

   const char *ext = src->kind == SRC_SPVASM ? "spvasm"
                     : strcmp(stage, "vs") == 0 ? "vert" : "frag";
   snprintf(in, sizeof(in), "%s/%s.%s", dir, stage, ext);
   int r = write_file(in, src->text, strlen(src->text));
   if (r)
      return r;

   char tmp[1100];
   snprintf(tmp, sizeof(tmp), "%s.tmp", spv);
   int status;
   if (src->kind == SRC_GLSL) {
      char *argv[] = { (char *)o->glslang, (char *)"-V", (char *)"--target-env",
                       (char *)"vulkan1.1", (char *)"-o", tmp, in, NULL };
      status = run_tool(argv);
   } else {
      char *argv[] = { (char *)o->spirv_as, (char *)"--target-env",
                       (char *)"vulkan1.1", (char *)"-o", tmp, in, NULL };
      status = run_tool(argv);
   }
   if (status != 0) {
      unlink(tmp);
      errorf("%s: shader compilation failed (%s, exit %d)", stage,
             src->kind == SRC_GLSL ? o->glslang : o->spirv_as, status);
      return EXIT_COMPILE;
   }
   if (rename(tmp, spv) != 0) {
      errorf("rename %s: %s", tmp, strerror(errno));
      return EXIT_USAGE;
   }
   return EXIT_OK;
}

/* ------------------------------------------------------------------------
 * Environment
 * ------------------------------------------------------------------------ */

static bool
setenv_checked(const char *name, const char *value)
{
   if (setenv(name, value, 1) != 0) {
      errorf("setenv %s failed", name);
      return false;
   }
   return true;
}

/* --shim: re-executes the program with the shim preloaded, once. */
static int
apply_shim(const struct options *o, char **argv)
{
   if (!o->shim)
      return EXIT_OK;
   const char *done = getenv("G4SIM_VKRUN_SHIM");
   if (done && strcmp(done, o->shim) == 0)
      return EXIT_OK;
   if (!file_exists(o->shim)) {
      errorf("shim %s not found", o->shim);
      return EXIT_USAGE;
   }
   const char *prev = getenv("LD_PRELOAD");
   char *preload;
   if (prev && *prev) {
      size_t n = strlen(o->shim) + strlen(prev) + 2;
      preload = malloc(n);
      snprintf(preload, n, "%s:%s", o->shim, prev);
   } else {
      preload = strdup(o->shim);
   }
   const bool ok = setenv_checked("LD_PRELOAD", preload) &&
                   setenv_checked("INTEL_STUB_GPU_PLATFORM",
                                  o->platform ? o->platform
                                  : getenv("INTEL_STUB_GPU_PLATFORM")
                                     ? getenv("INTEL_STUB_GPU_PLATFORM")
                                     : "g4x") &&
                   setenv_checked("G4SIM_VKRUN_SHIM", o->shim);
   free(preload);
   if (!ok)
      return EXIT_USAGE;
   fflush(NULL);
   execv("/proc/self/exe", argv);
   errorf("re-exec with the shim failed: %s", strerror(errno));
   return EXIT_USAGE;
}

static int
apply_capture_env(const struct options *o, const char *test_name)
{
   if (!o->capture_dir)
      return EXIT_OK;
   if (mkdir(o->capture_dir, 0777) != 0 && errno != EEXIST) {
      errorf("cannot create %s: %s", o->capture_dir, strerror(errno));
      return EXIT_USAGE;
   }
   const char *prev = getenv("G4VK_DEBUG");
   char debug[512];
   if (prev && *prev)
      snprintf(debug, sizeof(debug), "%s,capture", prev);
   else
      snprintf(debug, sizeof(debug), "capture");
   if (!setenv_checked("G4VK_DEBUG", debug) ||
       !setenv_checked("G4VK_CAPTURE_DIR", o->capture_dir) ||
       !setenv_checked("G4VK_CAPTURE_FILTER", "app") ||
       !setenv_checked("G4VK_CAPTURE_MAX", "1"))
      return EXIT_USAGE;
   if (!getenv("G4VK_CAPTURE_NOTE") &&
       !setenv_checked("G4VK_CAPTURE_NOTE", test_name))
      return EXIT_USAGE;
   return EXIT_OK;
}

static unsigned
count_captures(const char *dir)
{
   DIR *d = opendir(dir);
   if (!d)
      return 0;
   unsigned n = 0;
   struct dirent *de;
   while ((de = readdir(d))) {
      const size_t len = strlen(de->d_name);
      if (len > 4 && strcmp(de->d_name + len - 4, ".g4c") == 0)
         n++;
   }
   closedir(d);
   return n;
}

/* ------------------------------------------------------------------------
 * The draw
 * ------------------------------------------------------------------------ */

struct ctx {
   struct vk vk;
   VkInstance inst;
   VkPhysicalDevice pdev;
   VkPhysicalDeviceMemoryProperties mem_props;
   VkDevice dev;
   VkQueue queue;
   uint32_t queue_family;

   VkImage image, ms_image;
   VkDeviceMemory image_mem, ms_image_mem;
   VkImageView view, ms_view;
   VkBuffer vbuf, rbuf;
   VkDeviceMemory vbuf_mem, rbuf_mem;
   VkRenderPass pass;
   VkFramebuffer fb;
   VkShaderModule vs, fs;
   VkPipelineLayout layout;
   VkPipeline pipeline;
   VkCommandPool pool;
   VkCommandBuffer cmd;
   VkFence fence;
};

#define VKCHECK(call)                                                        \
   do {                                                                      \
      VkResult _r = (call);                                                  \
      if (_r != VK_SUCCESS) {                                                \
         errorf("%s: %s (%d)", #call, vk_result_name(_r), (int)_r);          \
         return EXIT_VULKAN;                                                 \
      }                                                                      \
   } while (0)

static int
find_memory_type(const struct ctx *c, uint32_t bits, VkMemoryPropertyFlags want,
                 uint32_t *index)
{
   for (uint32_t i = 0; i < c->mem_props.memoryTypeCount; i++) {
      if ((bits & (1u << i)) &&
          (c->mem_props.memoryTypes[i].propertyFlags & want) == want) {
         *index = i;
         return EXIT_OK;
      }
   }
   errorf("no memory type with flags 0x%x in 0x%x", (unsigned)want,
          (unsigned)bits);
   return EXIT_UNSUPPORTED;
}

static int
create_instance(struct ctx *c, const char *test_name)
{
   const VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = test_name,
      .pEngineName = "g4sim_vkrun",
      .apiVersion = VK_API_VERSION_1_1,
   };
   const VkInstanceCreateInfo ci = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app,
   };
   VkResult r = c->vk.CreateInstance(&ci, NULL, &c->inst);
   if (r != VK_SUCCESS) {
      errorf("vkCreateInstance: %s (%d)", vk_result_name(r), (int)r);
      return r == VK_ERROR_INCOMPATIBLE_DRIVER ? EXIT_UNSUPPORTED : EXIT_VULKAN;
   }
   int ret = load_instance_funcs(&c->vk, c->inst);
   if (ret)
      return ret;

   uint32_t n = 1;
   r = c->vk.EnumeratePhysicalDevices(c->inst, &n, &c->pdev);
   if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0) {
      errorf("no physical device (%s)", vk_result_name(r));
      return EXIT_UNSUPPORTED;
   }
   VkPhysicalDeviceProperties props;
   c->vk.GetPhysicalDeviceProperties(c->pdev, &props);
   printf("device: %s\n", props.deviceName);
   c->vk.GetPhysicalDeviceMemoryProperties(c->pdev, &c->mem_props);

   VkQueueFamilyProperties qf[16];
   uint32_t nqf = ARRAY_SIZE(qf);
   c->vk.GetPhysicalDeviceQueueFamilyProperties(c->pdev, &nqf, qf);
   c->queue_family = UINT32_MAX;
   for (uint32_t i = 0; i < nqf; i++) {
      if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
         c->queue_family = i;
         break;
      }
   }
   if (c->queue_family == UINT32_MAX) {
      errorf("no graphics queue");
      return EXIT_UNSUPPORTED;
   }

   const float prio = 1.0f;
   const VkDeviceQueueCreateInfo qci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = c->queue_family,
      .queueCount = 1,
      .pQueuePriorities = &prio,
   };
   const VkDeviceCreateInfo dci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &qci,
   };
   VKCHECK(c->vk.CreateDevice(c->pdev, &dci, NULL, &c->dev));
   ret = load_device_funcs(&c->vk, c->dev);
   if (ret)
      return ret;
   c->vk.GetDeviceQueue(c->dev, c->queue_family, 0, &c->queue);
   return EXIT_OK;
}

static int
create_buffer(struct ctx *c, VkDeviceSize size, VkBufferUsageFlags usage,
              VkBuffer *buf, VkDeviceMemory *mem)
{
   const VkBufferCreateInfo ci = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = size,
      .usage = usage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   VKCHECK(c->vk.CreateBuffer(c->dev, &ci, NULL, buf));
   VkMemoryRequirements req;
   c->vk.GetBufferMemoryRequirements(c->dev, *buf, &req);
   uint32_t type;
   int r = find_memory_type(c, req.memoryTypeBits,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            &type);
   if (r)
      return r;
   const VkMemoryAllocateInfo ai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = type,
   };
   VKCHECK(c->vk.AllocateMemory(c->dev, &ai, NULL, mem));
   VKCHECK(c->vk.BindBufferMemory(c->dev, *buf, *mem, 0));
   return EXIT_OK;
}

static int
create_color_image(struct ctx *c, const struct test_desc *t,
                   VkSampleCountFlagBits samples, VkImageUsageFlags usage,
                   VkImage *image, VkDeviceMemory *mem, VkImageView *view)
{
   const VkImageCreateInfo ici = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = t->fmt->format,
      .extent = { t->width, t->height, 1 },
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = samples,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | usage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   VKCHECK(c->vk.CreateImage(c->dev, &ici, NULL, image));
   VkMemoryRequirements req;
   c->vk.GetImageMemoryRequirements(c->dev, *image, &req);
   uint32_t type;
   int r = find_memory_type(c, req.memoryTypeBits, 0, &type);
   if (r)
      return r;
   const VkMemoryAllocateInfo ai = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = type,
   };
   VKCHECK(c->vk.AllocateMemory(c->dev, &ai, NULL, mem));
   VKCHECK(c->vk.BindImageMemory(c->dev, *image, *mem, 0));

   const VkImageViewCreateInfo vci = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = *image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = t->fmt->format,
      .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
   };
   VKCHECK(c->vk.CreateImageView(c->dev, &vci, NULL, view));
   return EXIT_OK;
}

static int
create_target(struct ctx *c, const struct test_desc *t)
{
   VkFormatProperties fp;
   c->vk.GetPhysicalDeviceFormatProperties(c->pdev, t->fmt->format, &fp);
   if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
      errorf("%s is not a colour attachment format on this device",
             t->fmt->name);
      return EXIT_UNSUPPORTED;
   }
   const bool ms = t->samples == 4;
   int r = create_color_image(c, t, VK_SAMPLE_COUNT_1_BIT,
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &c->image,
                              &c->image_mem, &c->view);
   if (r)
      return r;
   if (ms) {
      r = create_color_image(c, t, VK_SAMPLE_COUNT_4_BIT, 0, &c->ms_image,
                             &c->ms_image_mem, &c->ms_view);
      if (r)
         return r;
   }

   /* Without samples: the target is attachment 0.  With 4 samples: the
    * 4-sample attachment 0, resolved into the target (attachment 1) at
    * the end of the subpass.
    */
   const VkAttachmentDescription atts[2] = {
      {
         .format = t->fmt->format,
         .samples = ms ? VK_SAMPLE_COUNT_4_BIT : VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = ms ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .finalLayout = ms ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                           : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      },
      {
         .format = t->fmt->format,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      },
   };
   const VkAttachmentReference ref = {
      0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
   };
   const VkAttachmentReference resolve_ref = {
      1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
   };
   const VkSubpassDescription sub = {
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1,
      .pColorAttachments = &ref,
      .pResolveAttachments = ms ? &resolve_ref : NULL,
   };
   const VkSubpassDependency dep = {
      .srcSubpass = 0,
      .dstSubpass = VK_SUBPASS_EXTERNAL,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
   };
   const VkRenderPassCreateInfo rpci = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = ms ? 2 : 1,
      .pAttachments = atts,
      .subpassCount = 1,
      .pSubpasses = &sub,
      .dependencyCount = 1,
      .pDependencies = &dep,
   };
   VKCHECK(c->vk.CreateRenderPass(c->dev, &rpci, NULL, &c->pass));

   const VkFramebufferCreateInfo fbci = {
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = c->pass,
      .attachmentCount = ms ? 2 : 1,
      .pAttachments = ms ? (const VkImageView[2]){ c->ms_view, c->view } : &c->view,
      .width = t->width,
      .height = t->height,
      .layers = 1,
   };
   VKCHECK(c->vk.CreateFramebuffer(c->dev, &fbci, NULL, &c->fb));
   return EXIT_OK;
}

static int
create_module(struct ctx *c, const char *path, VkShaderModule *mod)
{
   size_t size = 0;
   uint32_t *code = read_file(path, &size);
   if (!code || size == 0 || size % 4) {
      free(code);
      errorf("cannot read SPIR-V %s", path);
      return EXIT_COMPILE;
   }
   const VkShaderModuleCreateInfo ci = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = size,
      .pCode = code,
   };
   VkResult r = c->vk.CreateShaderModule(c->dev, &ci, NULL, mod);
   free(code);
   if (r != VK_SUCCESS) {
      errorf("vkCreateShaderModule(%s): %s", path, vk_result_name(r));
      return EXIT_PIPELINE;
   }
   return EXIT_OK;
}

static int
create_pipeline(struct ctx *c, const struct test_desc *t, const char *spv_dir)
{
   char path[1024];
   snprintf(path, sizeof(path), "%s/vs.spv", spv_dir);
   int r = create_module(c, path, &c->vs);
   if (r)
      return r;
   snprintf(path, sizeof(path), "%s/fs.spv", spv_dir);
   r = create_module(c, path, &c->fs);
   if (r)
      return r;

   const VkPushConstantRange range = {
      .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
      .offset = 0,
      .size = t->push_words * 4,
   };
   const VkPipelineLayoutCreateInfo lci = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = t->push_words ? 1 : 0,
      .pPushConstantRanges = &range,
   };
   VKCHECK(c->vk.CreatePipelineLayout(c->dev, &lci, NULL, &c->layout));

   const VkPipelineShaderStageCreateInfo stages[2] = {
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = c->vs, .pName = "main" },
      { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = c->fs, .pName = "main" },
   };
   const VkVertexInputBindingDescription vb = {
      0, sizeof(quad[0]), VK_VERTEX_INPUT_RATE_VERTEX
   };
   const VkVertexInputAttributeDescription va = {
      0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0
   };
   const VkPipelineVertexInputStateCreateInfo vi = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
      .vertexBindingDescriptionCount = 1,
      .pVertexBindingDescriptions = &vb,
      .vertexAttributeDescriptionCount = 1,
      .pVertexAttributeDescriptions = &va,
   };
   const VkPipelineInputAssemblyStateCreateInfo ia = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
   };
   const VkViewport viewport = { 0.0f, 0.0f, (float)t->width, (float)t->height,
                                 0.0f, 1.0f };
   const VkRect2D scissor = { { 0, 0 }, { t->width, t->height } };
   const VkPipelineViewportStateCreateInfo vp = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1,
      .pViewports = &viewport,
      .scissorCount = 1,
      .pScissors = &scissor,
   };
   const VkPipelineRasterizationStateCreateInfo rs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL,
      .cullMode = VK_CULL_MODE_NONE,
      .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
      .lineWidth = 1.0f,
   };
   const VkPipelineMultisampleStateCreateInfo ms = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = t->samples == 4 ? VK_SAMPLE_COUNT_4_BIT
                                              : VK_SAMPLE_COUNT_1_BIT,
   };
   const VkPipelineColorBlendAttachmentState cba = {
      .blendEnable = VK_FALSE,
      .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
   };
   const VkPipelineColorBlendStateCreateInfo cb = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1,
      .pAttachments = &cba,
   };
   const VkGraphicsPipelineCreateInfo pci = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2,
      .pStages = stages,
      .pVertexInputState = &vi,
      .pInputAssemblyState = &ia,
      .pViewportState = &vp,
      .pRasterizationState = &rs,
      .pMultisampleState = &ms,
      .pColorBlendState = &cb,
      .layout = c->layout,
      .renderPass = c->pass,
      .subpass = 0,
   };
   VkResult res = c->vk.CreateGraphicsPipelines(c->dev, VK_NULL_HANDLE, 1,
                                                &pci, NULL, &c->pipeline);
   if (res != VK_SUCCESS) {
      errorf("vkCreateGraphicsPipelines: %s (%d): the ICD refused the pipeline",
             vk_result_name(res), (int)res);
      c->pipeline = VK_NULL_HANDLE;
      return EXIT_PIPELINE;
   }
   return EXIT_OK;
}

static int
record_and_submit(struct ctx *c, const struct test_desc *t)
{
   const VkDeviceSize image_bytes =
      (VkDeviceSize)t->width * t->height * t->fmt->texel_size;
   int r = create_buffer(c, sizeof(quad), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         &c->vbuf, &c->vbuf_mem);
   if (r)
      return r;
   r = create_buffer(c, image_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     &c->rbuf, &c->rbuf_mem);
   if (r)
      return r;
   void *map;
   VKCHECK(c->vk.MapMemory(c->dev, c->vbuf_mem, 0, VK_WHOLE_SIZE, 0, &map));
   memcpy(map, quad, sizeof(quad));
   c->vk.UnmapMemory(c->dev, c->vbuf_mem);

   const VkCommandPoolCreateInfo pci = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .queueFamilyIndex = c->queue_family,
   };
   VKCHECK(c->vk.CreateCommandPool(c->dev, &pci, NULL, &c->pool));
   const VkCommandBufferAllocateInfo cai = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = c->pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
   };
   VKCHECK(c->vk.AllocateCommandBuffers(c->dev, &cai, &c->cmd));
   const VkCommandBufferBeginInfo bi = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   VKCHECK(c->vk.BeginCommandBuffer(c->cmd, &bi));

   const VkClearValue clear = { .color = { .uint32 = { 0, 0, 0, 0 } } };
   const VkRenderPassBeginInfo rbi = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = c->pass,
      .framebuffer = c->fb,
      .renderArea = { { 0, 0 }, { t->width, t->height } },
      .clearValueCount = 1,
      .pClearValues = &clear,
   };
   c->vk.CmdBeginRenderPass(c->cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
   c->vk.CmdBindPipeline(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, c->pipeline);
   const VkDeviceSize zero = 0;
   c->vk.CmdBindVertexBuffers(c->cmd, 0, 1, &c->vbuf, &zero);
   if (t->push_words) {
      c->vk.CmdPushConstants(c->cmd, c->layout,
                             VK_SHADER_STAGE_VERTEX_BIT |
                                VK_SHADER_STAGE_FRAGMENT_BIT,
                             0, t->push_words * 4, t->push);
   }
   c->vk.CmdDraw(c->cmd, ARRAY_SIZE(quad), 1, 0, 0);
   c->vk.CmdEndRenderPass(c->cmd);

   const VkBufferImageCopy region = {
      .bufferOffset = 0,
      .bufferRowLength = 0,
      .bufferImageHeight = 0,
      .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
      .imageOffset = { 0, 0, 0 },
      .imageExtent = { t->width, t->height, 1 },
   };
   c->vk.CmdCopyImageToBuffer(c->cmd, c->image,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, c->rbuf, 1,
                              &region);
   const VkBufferMemoryBarrier bar = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .buffer = c->rbuf,
      .offset = 0,
      .size = VK_WHOLE_SIZE,
   };
   c->vk.CmdPipelineBarrier(c->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &bar, 0,
                            NULL);
   VKCHECK(c->vk.EndCommandBuffer(c->cmd));

   const VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
   VKCHECK(c->vk.CreateFence(c->dev, &fci, NULL, &c->fence));
   const VkSubmitInfo si = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1,
      .pCommandBuffers = &c->cmd,
   };
   VKCHECK(c->vk.QueueSubmit(c->queue, 1, &si, c->fence));
   VKCHECK(c->vk.WaitForFences(c->dev, 1, &c->fence, VK_TRUE,
                               10ull * 1000 * 1000 * 1000));
   return EXIT_OK;
}

static int
write_image(struct ctx *c, const struct test_desc *t, const char *prefix)
{
   const size_t bytes = (size_t)t->width * t->height * t->fmt->texel_size;
   void *map;
   VKCHECK(c->vk.MapMemory(c->dev, c->rbuf_mem, 0, VK_WHOLE_SIZE, 0, &map));
   const VkMappedMemoryRange range = {
      .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
      .memory = c->rbuf_mem,
      .offset = 0,
      .size = VK_WHOLE_SIZE,
   };
   VKCHECK(c->vk.InvalidateMappedMemoryRanges(c->dev, 1, &range));

   char path[1024];
   snprintf(path, sizeof(path), "%s.g4i", prefix);
   const struct g4i_header h = {
      .magic = G4I_MAGIC,
      .width = t->width,
      .height = t->height,
      .vk_format = (uint32_t)t->fmt->format,
      .texel_size = t->fmt->texel_size,
      .has_coverage = 0,
   };
   int ret = EXIT_OK;
   FILE *f = fopen(path, "wb");
   if (!f || fwrite(&h, sizeof(h), 1, f) != 1 || fwrite(map, 1, bytes, f) != bytes) {
      errorf("cannot write %s: %s", path, strerror(errno));
      ret = EXIT_USAGE;
   }
   if (f && fclose(f) != 0 && ret == EXIT_OK) {
      errorf("cannot write %s", path);
      ret = EXIT_USAGE;
   }
   c->vk.UnmapMemory(c->dev, c->rbuf_mem);
   if (ret == EXIT_OK)
      printf("image: %s\n", path);
   return ret;
}

static void
destroy(struct ctx *c)
{
   struct vk *vk = &c->vk;
   if (c->dev) {
      vk->DeviceWaitIdle(c->dev);
      if (c->fence)
         vk->DestroyFence(c->dev, c->fence, NULL);
      if (c->pool)
         vk->DestroyCommandPool(c->dev, c->pool, NULL);
      if (c->pipeline)
         vk->DestroyPipeline(c->dev, c->pipeline, NULL);
      if (c->layout)
         vk->DestroyPipelineLayout(c->dev, c->layout, NULL);
      if (c->vs)
         vk->DestroyShaderModule(c->dev, c->vs, NULL);
      if (c->fs)
         vk->DestroyShaderModule(c->dev, c->fs, NULL);
      if (c->fb)
         vk->DestroyFramebuffer(c->dev, c->fb, NULL);
      if (c->pass)
         vk->DestroyRenderPass(c->dev, c->pass, NULL);
      if (c->view)
         vk->DestroyImageView(c->dev, c->view, NULL);
      if (c->image)
         vk->DestroyImage(c->dev, c->image, NULL);
      if (c->ms_view)
         vk->DestroyImageView(c->dev, c->ms_view, NULL);
      if (c->ms_image)
         vk->DestroyImage(c->dev, c->ms_image, NULL);
      if (c->ms_image_mem)
         vk->FreeMemory(c->dev, c->ms_image_mem, NULL);
      if (c->vbuf)
         vk->DestroyBuffer(c->dev, c->vbuf, NULL);
      if (c->rbuf)
         vk->DestroyBuffer(c->dev, c->rbuf, NULL);
      if (c->image_mem)
         vk->FreeMemory(c->dev, c->image_mem, NULL);
      if (c->vbuf_mem)
         vk->FreeMemory(c->dev, c->vbuf_mem, NULL);
      if (c->rbuf_mem)
         vk->FreeMemory(c->dev, c->rbuf_mem, NULL);
      vk->DestroyDevice(c->dev, NULL);
   }
   if (c->inst)
      vk->DestroyInstance(c->inst, NULL);
   /* The ICD stays loaded: Mesa ICDs are not built to be unloaded while
    * their atexit handlers are registered.
    */
}

/* ------------------------------------------------------------------------
 * main
 * ------------------------------------------------------------------------ */

static int
usage(FILE *out)
{
   fprintf(out,
           "usage: g4sim_vkrun --icd LIB [options] test.g4t\n"
           "  --icd LIB          Vulkan ICD library (libvulkan_lvp.so, libvulkan_intel_gen4.so)\n"
           "  --out PREFIX       write the read-back to PREFIX.g4i\n"
           "  --spv-dir DIR      keep the SPIR-V in DIR/{vs,fs}.spv; existing files are reused\n"
           "  --capture-dir DIR  G4VK_DEBUG=capture into DIR (one draw)\n"
           "  --shim LIB         preload the no-op drm-shim (re-executes once)\n"
           "  --platform NAME    INTEL_STUB_GPU_PLATFORM for --shim (default g4x)\n"
           "  --env VAR=VALUE    set VAR for the ICD (repeatable)\n"
           "  --glslang PROG     default glslangValidator\n"
           "  --spirv-as PROG    default spirv-as\n"
           "  --compile-only     compile the shaders (needs --spv-dir) and stop\n"
           "exit status: 0 ok, 2 usage/input, 3 unsupported, 4 shader compilation,\n"
           "             5 pipeline refused, 6 other Vulkan error\n");
   return EXIT_USAGE;
}

int
main(int argc, char **argv)
{
   struct options o = {
      .glslang = "glslangValidator",
      .spirv_as = "spirv-as",
   };
   bool compile_only = false;
   struct g4t_file tf;
   struct test_desc t;
   struct ctx c;
   char err[600] = "";
   char tmpdir[256] = "";
   const char *spv_dir;
   unsigned captures_before = 0;
   int ret;

   memset(&c, 0, sizeof(c));
   for (int i = 1; i < argc; i++) {
      const char *a = argv[i];
      const char *v = i + 1 < argc ? argv[i + 1] : NULL;
      if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
         usage(stdout);
         return EXIT_OK;
      } else if (strcmp(a, "--compile-only") == 0) {
         compile_only = true;
         continue;
      } else if (a[0] != '-') {
         if (o.test)
            return usage(stderr);
         o.test = a;
         continue;
      }
      if (!v)
         return usage(stderr);
      i++;
      if (strcmp(a, "--icd") == 0)
         o.icd = v;
      else if (strcmp(a, "--out") == 0)
         o.out = v;
      else if (strcmp(a, "--spv-dir") == 0)
         o.spv_dir = v;
      else if (strcmp(a, "--capture-dir") == 0)
         o.capture_dir = v;
      else if (strcmp(a, "--shim") == 0)
         o.shim = v;
      else if (strcmp(a, "--platform") == 0)
         o.platform = v;
      else if (strcmp(a, "--glslang") == 0)
         o.glslang = v;
      else if (strcmp(a, "--spirv-as") == 0)
         o.spirv_as = v;
      else if (strcmp(a, "--env") == 0) {
         const char *eq = strchr(v, '=');
         if (!eq || eq == v) {
            fprintf(stderr, "g4sim_vkrun: --env expects VAR=VALUE\n");
            return EXIT_USAGE;
         }
         char name[256];
         snprintf(name, sizeof(name), "%.*s", (int)(eq - v), v);
         if (!setenv_checked(name, eq + 1))
            return EXIT_USAGE;
      } else
         return usage(stderr);
   }
   if (!o.test || (!o.icd && !compile_only) || (compile_only && !o.spv_dir))
      return usage(stderr);

   ret = apply_shim(&o, argv);
   if (ret)
      return ret;

   if (g4t_parse_file(&tf, o.test, err, sizeof(err)) != G4_OK) {
      fprintf(stderr, "g4sim_vkrun: %s\n", err);
      return EXIT_USAGE;
   }
   ret = parse_test(&t, &tf);
   if (ret)
      goto out_test;

   /* SPIR-V directory: given, or a temporary one. */
   spv_dir = o.spv_dir;
   if (spv_dir) {
      if (mkdir(spv_dir, 0777) != 0 && errno != EEXIST) {
         errorf("cannot create %s: %s", spv_dir, strerror(errno));
         ret = EXIT_USAGE;
         goto out_test;
      }
   } else {
      const char *base = getenv("TMPDIR");
      snprintf(tmpdir, sizeof(tmpdir), "%s/g4sim_vkrun.XXXXXX",
               base && *base ? base : "/tmp");
      if (!mkdtemp(tmpdir)) {
         errorf("mkdtemp: %s", strerror(errno));
         ret = EXIT_USAGE;
         goto out_test;
      }
      spv_dir = tmpdir;
   }
   ret = compile_stage(&o, spv_dir, "vs", &t.vs);
   if (!ret)
      ret = compile_stage(&o, spv_dir, "fs", &t.fs);
   if (ret || compile_only)
      goto out_tmp;

   ret = apply_capture_env(&o, t.name);
   if (ret)
      goto out_tmp;
   if (!setenv_checked("MESA_SHADER_CACHE_DISABLE", "true")) {
      ret = EXIT_USAGE;
      goto out_tmp;
   }
   if (o.capture_dir)
      captures_before = count_captures(o.capture_dir);

   ret = load_icd(&c.vk, o.icd);
   if (ret)
      goto out_tmp;
   printf("target: %ux%u %s\n", t.width, t.height, t.fmt->name);
   ret = create_instance(&c, t.name);
   if (!ret)
      ret = create_target(&c, &t);
   if (!ret)
      ret = create_pipeline(&c, &t, spv_dir);
   if (!ret)
      ret = record_and_submit(&c, &t);
   if (!ret && o.out)
      ret = write_image(&c, &t, o.out);
   destroy(&c);
   if (o.capture_dir) {
      const unsigned n = count_captures(o.capture_dir);
      printf("capture-files: %u\n", n >= captures_before ? n - captures_before : 0);
   }

out_tmp:
   if (tmpdir[0]) {
      static const char *const names[] = {
         "vs.spv", "fs.spv", "vs.vert", "fs.frag", "vs.spvasm", "fs.spvasm",
      };
      for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
         char p[512];
         snprintf(p, sizeof(p), "%s/%s", tmpdir, names[i]);
         unlink(p);
      }
      rmdir(tmpdir);
   }
out_test:
   g4t_free(&tf);
   fflush(stdout);
   return ret;
}

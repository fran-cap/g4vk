/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 */

/* gldraws: the OpenGL counterpart of "g4bench draws" and "g4bench fill",
 * for a per-draw yardstick on crocus.  Off-screen: EGL pbuffer context,
 * rendering into a 256x256 (draws) or WxH (fill) RGBA8 FBO, glFinish per
 * frame.
 *
 *   gldraws draws <N> same|uni|tex|one [frames]
 *        same  N x glDrawArrays of one small triangle, no state change
 *        uni   glUniform4f before every draw
 *        tex   textured program, alternate two textures
 *        one   a single glDrawArrays of all N triangles
 *   gldraws fill <W> <H> <layers> flat|tex|blur [frames] [uvscale]
 *        blur  g4bench's blur (vkmark's effect2d 5x3 box: 15 lookups, steps
 *              of one target pixel), no blending
 *   GLD_TEXSRGB=1: sRGB textures (GL_SRGB8_ALPHA8); GLD_NEAREST=1: one
 *   level, nearest filtering (vkmark's effect2d sampler); the g4bench
 *   counterparts are G4B_TEXSRGB and G4B_NEAREST.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/resource.h>
#include <EGL/egl.h>
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>

static double
now(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static GLuint
program(const char *vs, const char *fs)
{
   GLuint p = glCreateProgram();
   const char *src[2] = { vs, fs };
   const GLenum type[2] = { GL_VERTEX_SHADER, GL_FRAGMENT_SHADER };
   for (int i = 0; i < 2; i++) {
      GLuint s = glCreateShader(type[i]);
      glShaderSource(s, 1, &src[i], NULL);
      glCompileShader(s);
      GLint ok;
      glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
      if (!ok) {
         char log[1024];
         glGetShaderInfoLog(s, sizeof(log), NULL, log);
         fprintf(stderr, "shader: %s\n", log);
         exit(2);
      }
      glAttachShader(p, s);
   }
   glBindAttribLocation(p, 0, "pos");
   glBindAttribLocation(p, 1, "uv");
   glLinkProgram(p);
   return p;
}

static const char *vs_src =
   "#version 120\n"
   "attribute vec2 pos; attribute vec2 uv;\n"
   "uniform vec4 tint; uniform vec2 uvscale;\n"
   "varying vec2 vuv; varying vec4 vcol;\n"
   "void main() { gl_Position = vec4(pos, 0.0, 1.0); vuv = uv * uvscale; vcol = tint; }\n";
static const char *fs_flat =
   "#version 120\n"
   "varying vec2 vuv; varying vec4 vcol;\n"
   "void main() { gl_FragColor = vcol; }\n";
static const char *fs_tex =
   "#version 120\n"
   "varying vec2 vuv; varying vec4 vcol; uniform sampler2D t0;\n"
   "void main() { gl_FragColor = vcol * texture2D(t0, vuv); }\n";

static const char *fs_blur =
   "#version 120\n"
   "varying vec2 vuv; varying vec4 vcol; uniform sampler2D t0; uniform vec2 step;\n"
   "void main() {\n"
   "   vec4 r = vec4(0.0);\n"
   "   for (int y = -1; y <= 1; y++)\n"
   "      for (int x = -2; x <= 2; x++)\n"
   "         r += texture2D(t0, vuv + vec2(float(x) * step.x, float(y) * step.y)) * 0.066667;\n"
   "   gl_FragColor = vec4(r.xyz, 1.0);\n"
   "}\n";

static GLuint
texture(int size, unsigned seed)
{
   GLuint t;
   glGenTextures(1, &t);
   glBindTexture(GL_TEXTURE_2D, t);
   unsigned char *tmp = malloc((size_t)size * size * 4);
   const int nearest = getenv("GLD_NEAREST") != NULL;
   const GLint ifmt = getenv("GLD_TEXSRGB") ? GL_SRGB8_ALPHA8 : GL_RGBA8;
   int l = 0;
   for (int s = size; s && !(nearest && l > 0); s >>= 1, l++) {
      unsigned x = seed * 2654435761u + l;
      for (int j = 0; j < s; j++) {
         for (int i = 0; i < s; i++) {
            unsigned char *p = tmp + ((size_t)j * s + i) * 4;
            x = x * 1664525u + 1013904223u;
            const unsigned char chk = ((i >> 3) ^ (j >> 3)) & 1 ? 200 : 60;
            p[0] = chk + ((x >> 24) & 31);
            p[1] = (unsigned char)(i * 255 / s);
            p[2] = (unsigned char)(j * 255 / s) ^ (unsigned char)(seed * 40);
            p[3] = 255;
         }
      }
      glTexImage2D(GL_TEXTURE_2D, l, ifmt, s, s, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, tmp);
   }
   free(tmp);
   if (nearest) {
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
   } else {
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   }
   return t;
}

int
main(int argc, char **argv)
{
   if (argc < 4)
      return 2;
   const int fill = strcmp(argv[1], "fill") == 0;
   int w = 256, h = 256, n, frames;
   const char *variant;
   float uvscale = 1.0f;
   if (fill) {
      if (argc < 6)
         return 2;
      w = atoi(argv[2]);
      h = atoi(argv[3]);
      n = atoi(argv[4]);
      variant = argv[5];
      frames = argc > 6 ? atoi(argv[6]) : 50;
      uvscale = argc > 7 ? (float)atof(argv[7]) : 4.0f;
   } else {
      n = atoi(argv[2]);
      variant = argv[3];
      frames = argc > 4 ? atoi(argv[4]) : 100;
   }
   const int blur = strcmp(variant, "blur") == 0;
   const int tex = strcmp(variant, "tex") == 0 || blur;

   EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
   if (!eglInitialize(dpy, NULL, NULL)) {
      fprintf(stderr, "eglInitialize failed\n");
      return 2;
   }
   eglBindAPI(EGL_OPENGL_API);
   const EGLint cattr[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                            EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE };
   EGLConfig cfg;
   EGLint ncfg;
   if (!eglChooseConfig(dpy, cattr, &cfg, 1, &ncfg) || ncfg < 1) {
      fprintf(stderr, "no EGL config\n");
      return 2;
   }
   const EGLint pattr[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
   EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pattr);
   EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, NULL);
   if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
      fprintf(stderr, "eglMakeCurrent failed\n");
      return 2;
   }
   printf("renderer: %s, %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));

   GLuint rt, fbo;
   glGenTextures(1, &rt);
   glBindTexture(GL_TEXTURE_2D, rt);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
   glGenFramebuffers(1, &fbo);
   glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "FBO incomplete\n");
      return 2;
   }
   glViewport(0, 0, w, h);

   GLuint tx[2] = { 0, 0 };
   if (tex) {
      tx[0] = texture(fill ? 1024 : 64, 1);
      tx[1] = texture(fill ? 1024 : 64, 2);
   }
   GLuint prog = program(vs_src, blur ? fs_blur : tex ? fs_tex : fs_flat);
   glUseProgram(prog);
   const GLint u_tint = glGetUniformLocation(prog, "tint");
   glUniform2f(glGetUniformLocation(prog, "uvscale"), uvscale, uvscale);
   glUniform4f(u_tint, 1.0f, 1.0f, 0.5f, fill ? 0.25f : 0.5f);
   if (tex) {
      glUniform1i(glGetUniformLocation(prog, "t0"), 0);
      glBindTexture(GL_TEXTURE_2D, tx[0]);
   }
   if (blur)
      glUniform2f(glGetUniformLocation(prog, "step"), 1.0f / w, 1.0f / h);

   const int ntri = fill ? 1 : n;
   float *v = malloc(sizeof(float) * 12 * ntri);
   if (fill) {
      const float big[12] = { -1, -1, 0, 0, 3, -1, 2, 0, -1, 3, 0, 2 };
      memcpy(v, big, sizeof(big));
   } else {
      const float c = 2.0f / 64.0f;
      for (int i = 0; i < ntri; i++) {
         const float x = -1.0f + c * (i % 64), y = -1.0f + c * ((i / 64) % 64);
         const float t[12] = { x, y, 0, 0, x + c, y, 1, 0, x, y + c, 0, 1 };
         memcpy(v + 12 * i, t, sizeof(t));
      }
   }
   GLuint vbo;
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(float) * 12 * ntri, v, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glEnableVertexAttribArray(1);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
   glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
   if (fill && !blur) {
      glEnable(GL_BLEND);
      glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
                          GL_ONE_MINUS_SRC_ALPHA);
   }
   glClearColor(0, 0, 0, 1);

   const int kind = fill ? 4 : strcmp(variant, "uni") == 0 ? 1 : tex ? 2 :
                    strcmp(variant, "one") == 0 ? 3 : 0;
   struct rusage ru0, ru1;
   double wall0 = 0, t_min = 1e9;
   for (int f = -5; f < frames; f++) {
      if (f == 0) {
         getrusage(RUSAGE_SELF, &ru0);
         wall0 = now();
      }
      const double t0 = now();
      glClear(GL_COLOR_BUFFER_BIT);
      switch (kind) {
      case 0:
         for (int i = 0; i < n; i++)
            glDrawArrays(GL_TRIANGLES, 3 * i, 3);
         break;
      case 1:
         for (int i = 0; i < n; i++) {
            glUniform4f(u_tint, (i & 7) / 7.0f, 1.0f, 0.5f, 0.5f);
            glDrawArrays(GL_TRIANGLES, 3 * i, 3);
         }
         break;
      case 2:
         for (int i = 0; i < n; i++) {
            glBindTexture(GL_TEXTURE_2D, tx[i & 1]);
            glDrawArrays(GL_TRIANGLES, 3 * i, 3);
         }
         break;
      case 3:
         glDrawArrays(GL_TRIANGLES, 0, 3 * n);
         break;
      case 4:
         for (int i = 0; i < n; i++)
            glDrawArrays(GL_TRIANGLES, 0, 3);
         break;
      }
      glFinish();
      const double t1 = now();
      if (f >= 0 && t1 - t0 < t_min)
         t_min = t1 - t0;
   }
   const double wall = now() - wall0;
   getrusage(RUSAGE_SELF, &ru1);
   const double user = (ru1.ru_utime.tv_sec - ru0.ru_utime.tv_sec) +
                       (ru1.ru_utime.tv_usec - ru0.ru_utime.tv_usec) * 1e-6;
   const double sys = (ru1.ru_stime.tv_sec - ru0.ru_stime.tv_sec) +
                      (ru1.ru_stime.tv_usec - ru0.ru_stime.tv_usec) * 1e-6;
   const double k = 1000.0 / frames;
   const double units = fill ? (double)n * w * h / 1e6 : n;
   printf("gl %s %s n=%d %dx%d: %d frames, %.3f ms/frame, min %.3f ms, %.1f fps; "
          "cpu per frame: user %.3f ms, sys %.3f ms, idle %.3f ms\n",
          argv[1], variant, n, w, h, frames, wall * k, t_min * 1000.0,
          frames / wall, user * k, sys * k, (wall - user - sys) * k);
   printf("gl %s %s n=%d: per %s: total %.2f us (user %.2f, sys %.2f)\n",
          argv[1], variant, n, fill ? "Mpixel" : "draw",
          wall * 1e6 / frames / units, user * 1e6 / frames / units,
          sys * 1e6 / frames / units);
   unsigned char px[4];
   glReadPixels(w / 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
   printf("check: centre %u %u %u %u\n", px[0], px[1], px[2], px[3]);
   return 0;
}

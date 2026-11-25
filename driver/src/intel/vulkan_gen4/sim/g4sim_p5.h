/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (shared functions, payload, replay).  Structures and helpers
 * shared by the P5 files g4sim_sf_dp.c, g4sim_sf_urb.c, g4sim_payload.c,
 * g4sim_setup.c, g4sim_rast.c and g4sim_replay.c.  Not part of the
 * contract between packages: other packages use g4sim.h and
 * g4sim_private.h only.
 *
 * The shared functions reach the replay through env->user, which points to
 * a struct g4_replay_ctx while the replay runs.  With env->user NULL (the
 * instruction-level runner, unit tests) they still decode and check the
 * message but have nowhere to put the data: render-target and URB writes
 * are then dropped after the checks.
 */

#ifndef G4SIM_P5_H
#define G4SIM_P5_H

#include "g4sim_private.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------
 * Message descriptor fields (the 24 bits of g4_insn.send_desc, bit k =
 * instruction bit 96 + k; positions from elk_inst.h for verx10 45, which
 * design 10.2 cross-checked against the PRM).
 * ------------------------------------------------------------------------ */

#define G4_DESC_BITS(desc, hi, lo) (((desc) >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1))

/* Data port write (SFID 5): dp_write_commit 15, dp_write_msg_type 14:12,
 * dp_write_msg_control 11:8, rt_last 11, rt_message_type 10:8,
 * binding_table_index 7:0.
 */
#define G4_DPW_COMMIT(d)      G4_DESC_BITS(d, 15, 15)
#define G4_DPW_TYPE(d)        G4_DESC_BITS(d, 14, 12)
#define G4_DPW_CONTROL(d)     G4_DESC_BITS(d, 11, 8)
#define G4_DPW_RT_LAST(d)     G4_DESC_BITS(d, 11, 11)
#define G4_DPW_RT_TYPE(d)     G4_DESC_BITS(d, 10, 8)
#define G4_DP_BTI(d)          G4_DESC_BITS(d, 7, 0)

/* Data port read (SFID 4, G45): dp_read_target_cache 15:14,
 * dp_read_msg_type 13:11, dp_read_msg_control 10:8.
 */
#define G4_DPR_CACHE(d)       G4_DESC_BITS(d, 15, 14)
#define G4_DPR_TYPE(d)        G4_DESC_BITS(d, 13, 11)
#define G4_DPR_CONTROL(d)     G4_DESC_BITS(d, 10, 8)

/* URB write (SFID 6): urb_complete 15, urb_used 14, urb_allocate 13,
 * urb_swizzle_control 11:10, urb_global_offset 9:4, urb_opcode 3:0.
 */
#define G4_URB_COMPLETE(d)    G4_DESC_BITS(d, 15, 15)
#define G4_URB_USED(d)        G4_DESC_BITS(d, 14, 14)
#define G4_URB_ALLOCATE(d)    G4_DESC_BITS(d, 13, 13)
#define G4_URB_SWIZZLE(d)     G4_DESC_BITS(d, 11, 10)
#define G4_URB_OFFSET(d)      G4_DESC_BITS(d, 9, 4)
#define G4_URB_OPCODE(d)      G4_DESC_BITS(d, 3, 0)

/* ------------------------------------------------------------------------
 * Replay state the shared functions write into
 * ------------------------------------------------------------------------ */

/* VUE slots of one URB entry the replay keeps (a VS VUE map has at most
 * VARYING_SLOT_MAX + a few slots; 64 rows of 4 dwords is far above what
 * elk emits for g4x).
 */
#define G4_MAX_VUE_SLOTS 64

/* One URB entry as the VS wrote it: 4 dwords per slot. */
struct g4_vue {
   uint32_t d[G4_MAX_VUE_SLOTS][4];
   uint8_t def[G4_MAX_VUE_SLOTS];     /* per slot: components written (bit c) */
   uint8_t poison[G4_MAX_VUE_SLOTS];  /* per slot: components poisoned */
   bool used, complete;               /* from the descriptor of a write */
   unsigned writes;
};

/* One colour attachment as the FS wrote it: the four dwords of each pixel
 * exactly as the render-target write carried them (float bits or integers;
 * conversion to the attachment format happens when the image is written).
 */
struct g4_rt_buffer {
   uint32_t width, height;
   uint32_t vk_format;
   uint32_t write_mask;               /* VkColorComponentFlags */
   uint32_t *texel;                   /* 4 per pixel */
   uint8_t *covered;                  /* 1: written by the draw */
   uint8_t *poison;                   /* 1: a written component was poisoned */
};

/* What the running FS thread was dispatched with (for the render-target
 * write: pixel positions and RT_HEADER).
 */
struct g4_fs_thread_info {
   unsigned width;                    /* 8 or 16 */
   uint16_t subspan_x[4], subspan_y[4];
   uint16_t pixel_mask;               /* r0.0 at dispatch */
   uint16_t dispatch_mask;
   bool aa_in_payload;                /* AA/stencil register after the header */
   unsigned rt_writes;                /* render-target writes so far */
   bool rt_last_seen;                 /* a write with the last-RT bit */
};

struct g4_replay_ctx {
   struct g4_env *env;

   /* VS: URB entries by handle (handle = G4_URB_HANDLE_BASE + index). */
   struct g4_vue *vue;
   unsigned num_vue;
   unsigned vue_alloc_slots;          /* URB entry allocation in slots (URB_PROTOCOL) */
   unsigned vs_vertices;              /* vertices of the running VS thread: 1 or 2 */
   uint32_t vs_handle[2];             /* handles the running VS thread owns */

   /* FS */
   struct g4_rt_buffer rt[G4C_MAX_RT];
   unsigned num_rt;
   struct g4_fs_thread_info fs;

   /* Scratch of the running thread (bytes, with per-byte definedness). */
   uint8_t *scratch;
   uint8_t *scratch_def;
   uint32_t scratch_size;
};

#define G4_URB_HANDLE_BASE 0x40u

/* ------------------------------------------------------------------------
 * Setup (g4sim_setup.c) and rasteriser (g4sim_rast.c)
 * ------------------------------------------------------------------------ */

/* One vertex after the VS and the viewport transform, in the hardware's
 * screen space (Vulkan framebuffer coordinates minus the destination origin
 * bias, so that pixel (x, y) is sampled at the integer point (x, y)).
 */
struct g4_svertex {
   float x, y, z;                     /* screen x, y; depth after the viewport transform */
   float inv_w;                       /* 1/w as the VS wrote it (NDC slot .w) */
   const struct g4_vue *vue;
};

/* The setup registers of one triangle: what the SF kernel's URB write
 * (transpose) delivers to the WM, and the fixed-function values of the WM
 * payload.
 */
#define G4_MAX_SETUP_REGS 64

struct g4_setup {
   g4_reg reg[G4_MAX_SETUP_REGS];
   uint32_t def[G4_MAX_SETUP_REGS];   /* byte masks: bytes the SF wrote */
   uint32_t poison[G4_MAX_SETUP_REGS];
   unsigned num_regs;                 /* registers the WM reads (unit urb_read_length) */
   float xstart, ystart;              /* r1.0 / r1.1: start vertex V0 */
   /* Depth plane in screen space: z(x, y) = z0 + dzdx * (x - xstart) + dzdy * (y - ystart). */
   float z0, dzdx, dzdy;
   bool back_facing;
};

/* Inputs of the setup step that do not change per triangle. */
struct g4_setup_params {
   const struct g4c_kern *fs_kern;    /* urb_setup[] of the FS */
   const struct g4c_file *file;
   const uint8_t *sf_interp_mode;     /* elk_sf_prog_key.interp_mode[], per VUE slot, or NULL */
   bool sf_contains_flat;
   unsigned vue_num_slots;            /* of the VS output map */
   const int8_t *slot_to_varying;     /* VS VUE map */
   unsigned slot_to_varying_count;
   unsigned wm_setup_regs;            /* WM unit urb_read_length */
   unsigned pos_slot;                 /* VUE slot of VARYING_SLOT_POS */
};

/* Computes the setup of triangle v[0..2] (API order, v[0] the provoking
 * vertex of a list) as elk_compile_sf.c's triangle program does it, in C.
 * Reports SETUP_SLOT_UNSET through env.  Returns G4_OK, or
 * G4_ERR_UNIMPLEMENTED for something outside tier 1 (message on stderr).
 */
enum g4_status g4_setup_triangle(struct g4_env *env,
                                 const struct g4_setup_params *p,
                                 const struct g4_svertex *const v[3],
                                 unsigned provoking, bool back_facing,
                                 struct g4_setup *out);

/* Checks once per draw that every input the FS reads has a source in the
 * SF output (SETUP_SLOT_UNSET).  Returns true if the replay must stop.
 */
bool g4_setup_check_inputs(struct g4_env *env, const struct g4_setup_params *p);

/* A lit 2x2 subspan of one triangle. */
struct g4_subspan {
   uint16_t x, y;                     /* upper-left pixel (even) */
   uint8_t covered;                   /* bit i: pixel i (UL, UR, LL, LR) covered */
};

struct g4_raster_params {
   int32_t clip_x0, clip_y0, clip_x1, clip_y1; /* pixels [x0, x1) x [y0, y1): target and scissor */
};

/* Rasterises a triangle given in screen space (the hardware's sample
 * grid) with 8 subpixel bits and the top-left rule (Vulkan 1.1 section
 * 25.7.1; the GM45 is programmed with RASTRULE_UPPER_LEFT).  Appends the
 * lit subspans in scan order (rows of subspans top to bottom, left to
 * right) to *out (realloc'd; *count updated).  Returns false on allocation
 * failure.
 */
bool g4_rasterize_triangle(const struct g4_raster_params *p,
                           const struct g4_svertex *const v[3],
                           struct g4_subspan **out, unsigned *count,
                           unsigned *capacity);

/* ------------------------------------------------------------------------
 * Small helpers
 * ------------------------------------------------------------------------ */

static inline uint32_t
g4_fbits(float f)
{
   union { float f; uint32_t u; } x = { .f = f };
   return x.u;
}

static inline float
g4_bitsf(uint32_t u)
{
   union { uint32_t u; float f; } x = { .u = u };
   return x.f;
}

/* Byte mask of dwords [first, first + n) of a register. */
static inline uint32_t
g4_dword_bytes(unsigned first, unsigned n)
{
   uint32_t m = 0;
   for (unsigned d = first; d < first + n && d < 8; d++)
      m |= 0xfu << (4 * d);
   return m;
}

#ifdef __cplusplus
}
#endif

#endif /* G4SIM_P5_H */

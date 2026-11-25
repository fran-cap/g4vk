/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (shared functions, payload, replay); reads of tier 2: P7.
 * Data port (design 3.8): the render-target write, and the OWord block
 * write and read of the stateless scratch surface that spilled kernels use.
 *
 * Render-target write, as elk emits it on G45 (elk_lower_logical_sends.cpp
 * lower_fb_write_logical_send, elk_fs_generator.cpp fire_fb_write): always a
 * header of two registers, m(n) = r0 copy by the implied move with the
 * pixel enables in m(n).0[15:0] (the kill mask written into g0.0 before
 * the send), m(n+1) = r1 copy; then the AA/stencil register when the
 * payload has one; then the colour: SIMD8 single source R, G, B, A (one
 * register each), SIMD16 single source R, G, B, A of slots 0-7 followed by
 * R, G, B, A of slots 8-15 (the COMPR4 interleave of LOAD_PAYLOAD,
 * elk_fs.cpp lower_load_payload); then source and destination depth, which
 * tier 1 does not use (no depth buffer).  Slot s is pixel s % 4 (UL, UR,
 * LL, LR) of subspan s / 4.  "The execution mask for render target
 * messages is ignored" (PRM V4 L10531-10533): only the header's pixel
 * enables decide which pixels are written.
 */

#include <stdlib.h>
#include <string.h>

#include "compiler/elk/elk_eu_defines.h"
#include "g4sim_p5.h"

static const struct g4_insn *
msg_insn(const struct g4_thread *t, const struct g4_msg *m)
{
   return g4_kernel_insn_at(t->kernel, m->ip);
}

static enum g4_status
unsupported(struct g4_thread *t, const struct g4_msg *m, const char *what)
{
   const struct g4_insn *in = msg_insn(t, m);
   if (in != NULL)
      return g4_unimplemented(t, in, "%s", what);
   fprintf(stderr, "g4sim: UNIMPLEMENTED %s ip=0x%x: %s\n",
           g4_stage_name(t->stage), m->ip, what);
   return G4_ERR_UNIMPLEMENTED;
}

static bool
lane_poisoned(const uint32_t *poison, unsigned reg, unsigned lane)
{
   return ((poison[reg] >> (4 * lane)) & 0xfu) != 0;
}

/* ------------------------------------------------------------------------
 * Render-target write
 * ------------------------------------------------------------------------ */

static enum g4_status
rt_write(struct g4_thread *t, struct g4_msg *m)
{
   struct g4_env *env = t->env;
   struct g4_replay_ctx *ctx = env->user;
   const uint32_t desc = m->desc;
   const unsigned type = G4_DPW_RT_TYPE(desc);
   const bool last = G4_DPW_RT_LAST(desc) != 0;
   const unsigned bti = G4_DP_BTI(desc);

   unsigned simd;
   switch (type) {
   case ELK_DATAPORT_RENDER_TARGET_WRITE_SIMD16_SINGLE_SOURCE:
      simd = 16;
      break;
   case ELK_DATAPORT_RENDER_TARGET_WRITE_SIMD8_SINGLE_SOURCE_SUBSPAN01:
      simd = 8;
      break;
   default:
      return unsupported(t, m, "render-target write type other than single source "
                               "(replicated, dual source): outside tier 1");
   }
   if (m->mlen < 2)
      return unsupported(t, m, "render-target write without the two header registers");

   const g4_reg *h0 = &m->payload[0], *h1 = &m->payload[1];
   const uint16_t enables = (uint16_t)(h0->ud[0] & 0xffffu);
   const uint16_t dispatched = (uint16_t)(h0->ud[0] >> 16);

   struct g4_fs_thread_info *fs = ctx != NULL ? &ctx->fs : NULL;
   const bool aa = fs != NULL && fs->aa_in_payload;
   const unsigned ncolor = simd == 16 ? 8 : 4;
   if (m->mlen < 2 + (aa ? 1u : 0u) + ncolor) {
      char buf[160];
      snprintf(buf, sizeof(buf),
               "render-target write of %u registers cannot hold the header%s and "
               "a SIMD%u colour", m->mlen, aa ? ", the AA register" : "", simd);
      return unsupported(t, m, buf);
   }

   if (fs != NULL) {
      /* RT_HEADER (PRM V4 L10626-10636): the dispatched pixel enables must
       * reach the data port unchanged, the subspan coordinates of the r1
       * copy must be the dispatched ones, and only dispatched pixels can be
       * enabled.
       */
      if (dispatched != fs->pixel_mask &&
          g4_report(env, G4_CHECK_RT_HEADER, t, t->kernel, m->ip, -1,
                    "m%u.0[31:16] = 0x%04x, dispatched pixel enables 0x%04x",
                    m->base_mrf, dispatched, fs->pixel_mask))
         return G4_ERR_CHECK;
      if ((enables & ~fs->pixel_mask) != 0 &&
          g4_report(env, G4_CHECK_RT_HEADER, t, t->kernel, m->ip, -1,
                    "pixel enables 0x%04x include pixels not covered at dispatch (0x%04x)",
                    enables, fs->pixel_mask))
         return G4_ERR_CHECK;
      for (unsigned ss = 0; ss < simd / 4; ss++) {
         if (!((fs->dispatch_mask >> (4 * ss)) & 0xf))
            continue;
         const uint32_t xy = h1->ud[2 + ss];
         if ((xy & 0xffff) != fs->subspan_x[ss] || (xy >> 16) != fs->subspan_y[ss]) {
            if (g4_report(env, G4_CHECK_RT_HEADER, t, t->kernel, m->ip, -1,
                          "m%u.%u (subspan %u) = (%u, %u), dispatched at (%u, %u)",
                          m->base_mrf + 1, 2 + ss, ss, xy & 0xffff, xy >> 16,
                          fs->subspan_x[ss], fs->subspan_y[ss]))
               return G4_ERR_CHECK;
         }
      }
      fs->rt_writes++;
      if (last)
         fs->rt_last_seen = true;
   }
   if (m->eot && !last &&
       g4_report(env, G4_CHECK_RT_NOT_LAST, t, t->kernel, m->ip, -1,
                 "the thread ends with a render-target write without last-RT select"))
      return G4_ERR_CHECK;

   if (ctx == NULL)
      return G4_OK;
   if (bti >= ctx->num_rt) {
      char buf[96];
      snprintf(buf, sizeof(buf),
               "render-target write to binding table entry %u, the draw has %u colour attachment(s)",
               bti, ctx->num_rt);
      return unsupported(t, m, buf);
   }
   struct g4_rt_buffer *rt = &ctx->rt[bti];
   const unsigned first = 2 + (aa ? 1u : 0u);
   bool poison_reported = false;

   for (unsigned s = 0; s < simd; s++) {
      if (!(enables & (1u << s)))
         continue;
      const unsigned ss = s / 4, pix = s % 4;
      const uint32_t xy = h1->ud[2 + ss];
      const unsigned x = (xy & 0xffff) + (pix & 1);
      const unsigned y = (xy >> 16) + (pix >> 1);
      if (x >= rt->width || y >= rt->height)
         continue;
      const size_t p = (size_t)y * rt->width + x;
      bool poisoned = false;
      for (unsigned c = 0; c < 4; c++) {
         const unsigned reg = first + (simd == 16 ? (s < 8 ? c : 4 + c) : c);
         const unsigned lane = s % 8;
         if (lane_poisoned(m->payload_poison, reg, lane))
            poisoned = true;
         if (!(rt->write_mask & (1u << c)))
            continue;
         rt->texel[4 * p + c] = m->payload[reg].ud[lane];
      }
      rt->covered[p] = 1;
      if (poisoned) {
         rt->poison[p] = 1;
         if (!poison_reported) {
            poison_reported = true;
            if (g4_report(env, G4_CHECK_POISON_USED, t, t->kernel, m->ip, (int)s,
                          "render-target write of a poisoned value (pixel %u,%u)", x, y))
               return G4_ERR_CHECK;
         }
      }
   }
   return G4_OK;
}

/* ------------------------------------------------------------------------
 * Scratch: OWord block write/read on the stateless surface (binding table
 * index 255).  elk_oword_block_write_scratch / _read_scratch
 * (elk_eu_emit.c): header = r0 copy with the byte offset in m(n).2 (G45:
 * bytes, elk divides by 16 only for Gen6+), the data in m(n+1)..; block
 * size in the message control (ELK_DATAPORT_OWORD_BLOCK_*); writes carry
 * the write-commit bit with one response register.
 * ------------------------------------------------------------------------ */

/* OWords and the byte offset within a register of a block-size code. */
static bool
oword_block(unsigned control, unsigned *owords, unsigned *first_byte)
{
   switch (control) {
   case ELK_DATAPORT_OWORD_BLOCK_1_OWORDLOW:  *owords = 1; *first_byte = 0; return true;
   case ELK_DATAPORT_OWORD_BLOCK_1_OWORDHIGH: *owords = 1; *first_byte = 16; return true;
   case ELK_DATAPORT_OWORD_BLOCK_2_OWORDS:    *owords = 2; *first_byte = 0; return true;
   case ELK_DATAPORT_OWORD_BLOCK_4_OWORDS:    *owords = 4; *first_byte = 0; return true;
   case ELK_DATAPORT_OWORD_BLOCK_8_OWORDS:    *owords = 8; *first_byte = 0; return true;
   default: return false;
   }
}

static enum g4_status
scratch_range(struct g4_thread *t, const struct g4_msg *m, uint32_t offset,
              uint32_t bytes, bool *ok)
{
   struct g4_replay_ctx *ctx = t->env->user;
   *ok = ctx != NULL && ctx->scratch != NULL &&
         (uint64_t)offset + bytes <= ctx->scratch_size && (offset & 15) == 0;
   if (*ok || ctx == NULL)
      return G4_OK;
   if (g4_report(t->env, G4_CHECK_SURFACE_OOB, t, t->kernel, m->ip, -1,
                 "scratch access of %u bytes at offset 0x%x, scratch space %u bytes%s",
                 bytes, offset, ctx->scratch_size,
                 (offset & 15) ? " (offset not OWord aligned)" : ""))
      return G4_ERR_CHECK;
   return G4_OK;
}

static enum g4_status
scratch_write(struct g4_thread *t, struct g4_msg *m)
{
   unsigned owords, first;
   if (!oword_block(G4_DPW_CONTROL(m->desc), &owords, &first))
      return unsupported(t, m, "OWord block write with a reserved block size");
   const unsigned regs = owords <= 2 ? 1 : owords / 2;
   if (m->mlen < 1 + regs)
      return unsupported(t, m, "OWord block write shorter than its block size");
   const uint32_t offset = m->payload[0].ud[2];
   const uint32_t bytes = owords * 16;
   bool ok;
   enum g4_status st = scratch_range(t, m, offset, bytes, &ok);
   if (st != G4_OK)
      return st;
   struct g4_replay_ctx *ctx = t->env->user;
   if (ok) {
      for (uint32_t b = 0; b < bytes; b++) {
         const unsigned reg = 1 + (first + b) / 32, byte = (first + b) % 32;
         ctx->scratch[offset + b] = m->payload[reg].ub[byte];
         /* Undefined or poisoned bytes stay undefined: a later read of them
          * is poisoned.
          */
         const bool good = (m->payload_def[reg] >> byte) & 1 &&
                           !((m->payload_poison[reg] >> byte) & 1);
         ctx->scratch_def[offset + b] = good;
      }
   }
   /* Write commit (G45, C11): one response register "to set a
    * dependency".  elk points it at g0 and relies on g0 being intact
    * afterwards (the header of later messages is copied from it), so the
    * response is modelled as writing no bytes (behaviour choice, see the
    * P5 notes).
    */
   for (unsigned r = 0; r < m->rlen && r < 16; r++) {
      m->response_def[r] = 0;
      m->response_poison[r] = 0;
   }
   return G4_OK;
}

static enum g4_status
scratch_read(struct g4_thread *t, struct g4_msg *m)
{
   unsigned owords, first;
   if (!oword_block(G4_DPR_CONTROL(m->desc), &owords, &first))
      return unsupported(t, m, "OWord block read with a reserved block size");
   const uint32_t offset = m->payload[0].ud[2];
   const uint32_t bytes = owords * 16;
   const unsigned regs = owords <= 2 ? 1 : owords / 2;
   if (m->rlen < regs)
      return unsupported(t, m, "OWord block read with a response shorter than its block size");
   bool ok;
   enum g4_status st = scratch_range(t, m, offset, bytes, &ok);
   if (st != G4_OK)
      return st;
   struct g4_replay_ctx *ctx = t->env->user;
   for (unsigned r = 0; r < m->rlen && r < 16; r++) {
      memset(&m->response[r], 0, sizeof(m->response[r]));
      m->response_def[r] = 0;
      m->response_poison[r] = 0;
   }
   for (uint32_t b = 0; b < bytes; b++) {
      const unsigned reg = (first + b) / 32, byte = (first + b) % 32;
      m->response_def[reg] |= 1u << byte;
      if (ok) {
         m->response[reg].ub[byte] = ctx->scratch[offset + b];
         if (!ctx->scratch_def[offset + b])
            m->response_poison[reg] |= 1u << byte;
      } else {
         /* Out of bounds: "reads return 0" (design 3.8); reported above. */
         m->response[reg].ub[byte] = 0;
      }
   }
   return G4_OK;
}

/* ------------------------------------------------------------------------
 * Entry points
 * ------------------------------------------------------------------------ */

enum g4_status
g4_sf_dp_write(struct g4_thread *t, struct g4_msg *m)
{
   const unsigned type = G4_DPW_TYPE(m->desc);
   switch (type) {
   case ELK_DATAPORT_WRITE_MESSAGE_RENDER_TARGET_WRITE:
      return rt_write(t, m);
   case ELK_DATAPORT_WRITE_MESSAGE_OWORD_BLOCK_WRITE:
      if (G4_DP_BTI(m->desc) == ELK_BTI_STATELESS)
         return scratch_write(t, m);
      return unsupported(t, m, "OWord block write to a buffer surface: tier 2 (P7)");
   default: {
      char buf[96];
      snprintf(buf, sizeof(buf), "data port write message type %u: outside tier 1", type);
      return unsupported(t, m, buf);
   }
   }
}

enum g4_status
g4_sf_dp_read(struct g4_thread *t, struct g4_msg *m)
{
   const unsigned type = G4_DPR_TYPE(m->desc);
   if (type == ELK_DATAPORT_READ_MESSAGE_OWORD_BLOCK_READ &&
       G4_DP_BTI(m->desc) == ELK_BTI_STATELESS)
      return scratch_read(t, m);
   char buf[128];
   snprintf(buf, sizeof(buf),
            "data port read type %u from binding table entry %u: buffer and constant "
            "reads are tier 2 (P7)", type, G4_DP_BTI(m->desc));
   return unsupported(t, m, buf);
}

/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (shared functions, payload, replay).  URB write (SFID 6,
 * design 3.8): opcode 0, swizzle none or interleave, complete/used
 * tracking for URB_PROTOCOL.  Transpose (the SF kernel) and allocate (the
 * CLIP kernel) belong to tier 3a, where those kernels run; tier 1 computes
 * the setup in C (g4sim_setup.c).
 *
 * The VS form (elk_vec4_visitor.cpp emit_vertex, elk_vec4_generator.cpp
 * generate_urb_write): m(n) = r0 copy with the two URB handles in dwords 0
 * and 1, then one register per VUE slot, interleaved: dwords 3:0 belong to
 * vertex 0, 7:4 to vertex 1.  The global offset counts 256-bit rows, two
 * slots each, so data register j (0-based after the header) is slot
 * 2 * offset + j.
 */

#include <string.h>

#include "compiler/elk/elk_eu_defines.h"
#include "g4sim_p5.h"

static enum g4_status
unsupported(struct g4_thread *t, const struct g4_msg *m, const char *what)
{
   const struct g4_insn *in = g4_kernel_insn_at(t->kernel, m->ip);
   if (in != NULL)
      return g4_unimplemented(t, in, "%s", what);
   fprintf(stderr, "g4sim: UNIMPLEMENTED %s ip=0x%x: %s\n",
           g4_stage_name(t->stage), m->ip, what);
   return G4_ERR_UNIMPLEMENTED;
}

enum g4_status
g4_sf_urb(struct g4_thread *t, struct g4_msg *m)
{
   struct g4_env *env = t->env;
   struct g4_replay_ctx *ctx = env->user;
   const uint32_t desc = m->desc;

   if (G4_URB_OPCODE(desc) != 0)
      return unsupported(t, m, "URB message opcode other than write (G45 has no FF_SYNC)");
   if (G4_URB_ALLOCATE(desc))
      return unsupported(t, m, "URB write with allocate (CLIP kernel): tier 3a");
   const unsigned swz = G4_URB_SWIZZLE(desc);
   if (swz == ELK_URB_SWIZZLE_TRANSPOSE)
      return unsupported(t, m, "URB write with transpose (SF kernel): tier 3a");
   if (swz != ELK_URB_SWIZZLE_NONE && swz != ELK_URB_SWIZZLE_INTERLEAVE)
      return unsupported(t, m, "URB write with a reserved swizzle");
   if (m->mlen < 1)
      return unsupported(t, m, "URB write without a header");

   const bool complete = G4_URB_COMPLETE(desc) != 0;
   const bool used = G4_URB_USED(desc) != 0;
   const unsigned offset = G4_URB_OFFSET(desc);

   if (m->eot && !(complete && used) &&
       g4_report(env, G4_CHECK_URB_PROTOCOL, t, t->kernel, m->ip, -1,
                 "the thread ends with a URB write without complete and used"))
      return G4_ERR_CHECK;
   if (ctx == NULL || ctx->vue == NULL)
      return G4_OK;

   /* Interleave: two vertices, four dwords each per register.  None: one
    * vertex, a register is one row (two slots) of its entry.
    */
   const unsigned nvert = swz == ELK_URB_SWIZZLE_INTERLEAVE ? ctx->vs_vertices : 1;
   for (unsigned v = 0; v < nvert; v++) {
      const uint32_t handle = m->payload[0].ud[v];
      const bool handle_def = ((m->payload_def[0] >> (4 * v)) & 0xf) == 0xf;
      const unsigned idx = handle - G4_URB_HANDLE_BASE;
      if (!handle_def || handle != ctx->vs_handle[v] || idx >= ctx->num_vue) {
         if (g4_report(env, G4_CHECK_URB_PROTOCOL, t, t->kernel, m->ip, -1,
                       "URB write to handle 0x%x in m%u.%u; the thread owns 0x%x%s",
                       handle, m->base_mrf, v, ctx->vs_handle[v],
                       handle_def ? "" : " (handle undefined)"))
            return G4_ERR_CHECK;
         continue;
      }
      struct g4_vue *vue = &ctx->vue[idx];
      for (unsigned j = 1; j < m->mlen; j++) {
         const unsigned regs_per_slot = swz == ELK_URB_SWIZZLE_INTERLEAVE ? 1 : 0;
         for (unsigned half = 0; half < (regs_per_slot ? 1u : 2u); half++) {
            const unsigned slot = regs_per_slot ? 2 * offset + (j - 1)
                                                : 2 * (offset + (j - 1)) + half;
            const unsigned lane0 = regs_per_slot ? 4 * v : 4 * half;
            if (slot >= ctx->vue_alloc_slots || slot >= G4_MAX_VUE_SLOTS) {
               if (g4_report(env, G4_CHECK_URB_PROTOCOL, t, t->kernel, m->ip, -1,
                             "URB write of slot %u beyond the entry allocation of %u slots",
                             slot, ctx->vue_alloc_slots))
                  return G4_ERR_CHECK;
               continue;
            }
            for (unsigned c = 0; c < 4; c++) {
               const unsigned lane = lane0 + c;
               const bool def = ((m->payload_def[j] >> (4 * lane)) & 0xf) == 0xf;
               const bool poison = ((m->payload_poison[j] >> (4 * lane)) & 0xf) != 0;
               vue->d[slot][c] = m->payload[j].ud[lane];
               if (def)
                  vue->def[slot] |= (uint8_t)(1u << c);
               else
                  vue->def[slot] &= (uint8_t)~(1u << c);
               if (poison)
                  vue->poison[slot] |= (uint8_t)(1u << c);
               else
                  vue->poison[slot] &= (uint8_t)~(1u << c);
            }
         }
      }
      vue->writes++;
      if (used)
         vue->used = true;
      if (complete)
         vue->complete = true;
   }
   return G4_OK;
}

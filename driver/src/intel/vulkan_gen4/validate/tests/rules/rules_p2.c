/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2.  Mutations for the dereference rules K-03, K-05 and K-06: one
 * g4t_mutate_<ident>() per P2 line of rule_tests.def.  The walker tests
 * (chain, truncation, unknown commands, the resolved golden draw) are in
 * tests/test_walk.c.
 */

#include <string.h>

#include "g4t_rules.h"

#define F(group, ident) G4VAL_F(m->spec, group, ident)

/* Writes graphics address @addr into the ADDRESS field @f of @dw. */
static void
set_addr(uint32_t *dw, const struct g4val_field *f, uint64_t addr)
{
   g4val_set(dw, f, addr >> f->lo);
}

/* An address no object of the golden execbuf covers. */
#define NOWHERE 0x7f000000ull

/* K-03: the VS unit-state pointer of PIPELINED_POINTERS lands nowhere. */
void
g4t_mutate_k03_unit_outside_objects(struct g4t_mutation *m)
{
   set_addr(g4t_pkt(m->cap, &m->info, G4T_PKT_PIPELINED_POINTERS),
            F(3DSTATE_PIPELINED_POINTERS, VS), NOWHERE);
}

/* K-03: a pointer inside indirect state (the WM sampler's border colour)
 * lands nowhere.
 */
void
g4t_mutate_k03_border_outside_objects(struct g4t_mutation *m)
{
   set_addr(g4t_st(m->cap, &m->info, G4T_ST_SAMPLER),
            F(SAMPLER_STATE, BORDER_COLOR_POINTER), NOWHERE);
}

/* K-05: the state object's written bytes end inside the CURBE. */
void
g4t_mutate_k05_curbe_past_used(struct g4t_mutation *m)
{
   m->cap->bos[m->info.obj[G4T_OBJ_STATE]].used =
      m->info.st_offset[G4T_ST_CURBE] + 64;
}

/* K-05: the SF viewport pointer points 32 bytes into the CURBE allocation
 * (aligned, inside the object and its written bytes, but not the start of
 * an allocation).
 */
void
g4t_mutate_k05_viewport_inside_allocation(struct g4t_mutation *m)
{
   set_addr(g4t_st(m->cap, &m->info, G4T_ST_SF),
            F(SF_STATE, VIEWPORT_POINTER),
            g4t_st_gtt(m->cap, &m->info, G4T_ST_CURBE) + 32);
}

/* K-05: the render target's SURFACE_STATE claims 128 rows of 512 bytes in a
 * 32 KiB object.
 */
void
g4t_mutate_k05_surface_past_object(struct g4t_mutation *m)
{
   g4t_set(m->cap, &m->info, -1, G4T_ST_SS_RT,
           F(RENDER_SURFACE_STATE, HEIGHT), 128 - 1);
}

/* K-05: the sampled texture's SURFACE_STATE becomes a buffer of 1025
 * four-byte entries (entries - 1 = Width[6:0] | Height << 7) in a 4 KiB
 * object.
 */
void
g4t_mutate_k05_buffer_past_object(struct g4t_mutation *m)
{
   g4t_set(m->cap, &m->info, -1, G4T_ST_SS_TEX,
           F(RENDER_SURFACE_STATE, SURFACE_TYPE), 4);   /* SURFTYPE_BUFFER */
   g4t_set(m->cap, &m->info, -1, G4T_ST_SS_TEX,
           F(RENDER_SURFACE_STATE, PITCH), 4 - 1);
   g4t_set(m->cap, &m->info, -1, G4T_ST_SS_TEX,
           F(RENDER_SURFACE_STATE, WIDTH), 0);
   g4t_set(m->cap, &m->info, -1, G4T_ST_SS_TEX,
           F(RENDER_SURFACE_STATE, HEIGHT), 8);
}

/* K-06: a second state object (a copy of the first) is in the execbuf, and
 * the SF unit-state pointer names the SF_STATE in the copy while Surface
 * State Base still names the first: a stale pointer after a state-object
 * switch.
 */
void
g4t_mutate_k06_unit_in_second_state_bo(struct g4t_mutation *m)
{
   struct g4val_capture *cap = m->cap;
   const uint32_t state = m->info.obj[G4T_OBJ_STATE];
   const uint64_t size = cap->bos[state].size;
   const uint64_t gtt = 0x07000000;
   const uint32_t copy = g4val_capture_add_bo(cap, 1000, size, gtt);
   if (copy == G4VAL_NONE)
      return;
   cap->bos[copy].role = G4VAL_ROLE_STATE;
   g4val_capture_set_contents(cap, copy, cap->bos[state].map, size);
   /* Its pointers carry relocations like the original's (else K-04). */
   g4val_capture_set_relocs(cap, copy, cap->bos[state].relocs,
                            cap->bos[state].reloc_count);
   set_addr(g4t_pkt(cap, &m->info, G4T_PKT_PIPELINED_POINTERS),
            F(3DSTATE_PIPELINED_POINTERS, SF),
            gtt + m->info.st_offset[G4T_ST_SF]);
}

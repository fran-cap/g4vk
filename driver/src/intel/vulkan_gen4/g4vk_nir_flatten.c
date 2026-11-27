/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Control flow that fits the EU mask stacks (STATUS open item 17).
 *
 * The G45 EU keeps 16 IF levels and 16 loop-stack entries (8 loops: DO
 * pushes two) per thread; deeper nesting needs a mask-stack overflow
 * system routine, which g4vk does not have.  Measured on the X200s: IF
 * depth 17 gives wrong results exactly as g4sim predicts, 36 nested loops
 * hang the GPU.  The variant compiler (g4vk_shader.c variant_get) measures
 * the nesting on the generated EU code and, while it does not fit, compiles
 * the variant again with a higher flattening level:
 *
 *  1. if-conversion: every IF without loops, jumps or stores is replaced by
 *     straight-line code and selects (nir_opt_peephole_select with no
 *     limit; demotes become demote_if with the combined condition, texture
 *     operations and loads are computed on both sides);
 *  2. state machines for the nodes that are still too deep: every loop at
 *     loop depth 8 that contains another loop, and every IF at IF depth 14
 *     that nests deeper, becomes one dispatch loop (below), so the loops
 *     and IFs inside it disappear;
 *  3. the whole entry point as one dispatch loop: at most one loop level
 *     and one IF level of its own.  This is the last resort; it is correct
 *     for every structured shader and slow (each iteration tests every
 *     basic block's state).
 *
 * Dispatch loop: the basic blocks of the region get ids in program order;
 * a register `st` holds each invocation's current block, and
 *
 *    loop {
 *       if (st == 0) { block 0; st = successor of block 0 }
 *       ...
 *       if (st == n - 1) { block n - 1; st = ... }
 *       if (st >= EXIT) break;
 *    }
 *
 * The successor of a block is the next block, the then/else entry of the
 * IF after it (a select on the condition), the head of a loop (back edge,
 * continue) or the block after a loop (break).  Forward edges run in the
 * same iteration, back edges in the next.  Breaks and continues of a loop
 * outside the region leave the dispatch loop with EXIT_BREAK/EXIT_CONTINUE
 * and are taken right after it.  Every SSA value is carried through
 * registers while the blocks move (nir_lower_*_to_regs_block), then
 * nir_lower_reg_intrinsics_to_ssa builds SSA again.
 *
 * Reconvergence (fragment shaders): an invocation that leaves a loop early
 * would run the code after it in an earlier dispatch iteration than its
 * neighbours, and derivatives there would read stale neighbours.  So the
 * block after a node that contains a loop is entered only when no active
 * invocation is still inside that node, and the first block of a loop that
 * contains a loop only when none is in the rest of the loop
 * (vote_any over the state ranges); this restores the SIMT order of the
 * structured program.  Vertex shaders have no cross-invocation operations
 * and need none.
 */

#include "g4vk_private.h"

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_control_flow.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"

/* NIR depths at which level 2 builds state machines.  The EU limits are 16
 * IF levels and 8 loops; the margin covers elk's own IFs.
 */
#define FLAT_IF_DEPTH   14
#define FLAT_LOOP_DEPTH 8

/* ------------------------------------------------------------------------
 * Nesting of the NIR control flow
 * ------------------------------------------------------------------------ */

/* `if (c) break;` and `if (c) continue;`: elk emits a predicated jump
 * (elk_opt_predicated_break), no IF.
 */
static bool
if_is_jump_only(nir_if *nif)
{
   nir_block *t = nir_if_first_then_block(nif);
   nir_block *e = nir_if_first_else_block(nif);
   if (t != nir_if_last_then_block(nif) || e != nir_if_last_else_block(nif))
      return false;
   if (!exec_list_is_empty(&e->instr_list) ||
       exec_list_length(&t->instr_list) != 1)
      return false;
   return nir_block_ends_in_jump(t);
}

struct cf_depth {
   unsigned ifs, loops;
};

static void
list_depth(struct exec_list *list, unsigned ifs, unsigned loops,
           struct cf_depth *max)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         const unsigned d = ifs + (if_is_jump_only(nif) ? 0 : 1);
         max->ifs = MAX2(max->ifs, d);
         list_depth(&nif->then_list, d, loops, max);
         list_depth(&nif->else_list, d, loops, max);
      } else if (node->type == nir_cf_node_loop) {
         nir_loop *loop = nir_cf_node_as_loop(node);
         max->loops = MAX2(max->loops, loops + 1);
         list_depth(&loop->body, ifs, loops + 1, max);
      }
   }
}

/* The nesting inside @node, @node itself included. */
static struct cf_depth
node_depth(nir_cf_node *node)
{
   struct cf_depth d = { 0, 0 };
   struct exec_list list;
   exec_list_make_empty(&list);
   if (node->type == nir_cf_node_if) {
      nir_if *nif = nir_cf_node_as_if(node);
      const unsigned self = if_is_jump_only(nif) ? 0 : 1;
      d.ifs = self;
      list_depth(&nif->then_list, self, 0, &d);
      list_depth(&nif->else_list, self, 0, &d);
   } else if (node->type == nir_cf_node_loop) {
      d.loops = 1;
      list_depth(&nir_cf_node_as_loop(node)->body, 0, 1, &d);
   }
   return d;
}

static bool
list_has_loop(struct exec_list *list)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_loop)
         return true;
      if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         if (list_has_loop(&nif->then_list) || list_has_loop(&nif->else_list))
            return true;
      }
   }
   return false;
}

static bool
node_has_loop(nir_cf_node *node)
{
   if (node->type == nir_cf_node_loop)
      return true;
   if (node->type == nir_cf_node_if) {
      nir_if *nif = nir_cf_node_as_if(node);
      return list_has_loop(&nif->then_list) || list_has_loop(&nif->else_list);
   }
   return false;
}

/* Level 2: the outermost nodes that are too deep, disjoint. */
static void
select_roots(struct exec_list *list, unsigned ifs, unsigned loops,
             struct util_dynarray *roots)
{
   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         const bool jump_only = if_is_jump_only(nif);
         const unsigned d = ifs + (jump_only ? 0 : 1);
         if (!jump_only && d >= FLAT_IF_DEPTH) {
            const struct cf_depth sub = node_depth(node);
            if (ifs + sub.ifs > FLAT_IF_DEPTH) {
               util_dynarray_append_typed(roots, nir_cf_node *, node);
               continue;
            }
         }
         select_roots(&nif->then_list, d, loops, roots);
         select_roots(&nif->else_list, d, loops, roots);
      } else if (node->type == nir_cf_node_loop) {
         nir_loop *loop = nir_cf_node_as_loop(node);
         const struct cf_depth sub = node_depth(node);
         if (loops + 1 >= FLAT_LOOP_DEPTH && sub.loops > 1) {
            util_dynarray_append_typed(roots, nir_cf_node *, node);
            continue;
         }
         /* Too many IF levels inside, across the loop: the loop itself
          * as a state machine when its own IF depth leaves room.
          */
         if (ifs + 1 < FLAT_IF_DEPTH && ifs + sub.ifs > FLAT_IF_DEPTH &&
             loops + 1 <= FLAT_LOOP_DEPTH) {
            util_dynarray_append_typed(roots, nir_cf_node *, node);
            continue;
         }
         select_roots(&loop->body, ifs, loops + 1, roots);
      }
   }
}

/* ------------------------------------------------------------------------
 * Dispatch loops
 * ------------------------------------------------------------------------ */

struct sm_plan {
   nir_block *block;
   bool select;            /* successor: cond ? id_a : id_b */
   unsigned id_a, id_b;
   nir_def *cond;
   int guard_lo, guard_hi; /* entered only with no invocation in [lo, hi] */
};

struct sm {
   nir_cf_node *root;      /* a loop (loop mode) or an IF */
   bool loop_mode;
   bool fs;
   unsigned base, n;
   unsigned exit_id, brk_id, cont_id;
   bool need_brk, need_cont;
   struct sm_plan *plan;
};

static unsigned
blk_id(const struct sm *sm, const nir_block *b)
{
   return b->index - sm->base;
}

static bool
node_inside(const struct sm *sm, const nir_cf_node *node)
{
   for (const nir_cf_node *n = node; n != NULL; n = n->parent) {
      if (n == sm->root)
         return true;
   }
   return false;
}

static nir_loop *
enclosing_loop(const nir_block *b)
{
   for (nir_cf_node *n = b->cf_node.parent; n != NULL; n = n->parent) {
      if (n->type == nir_cf_node_loop)
         return nir_cf_node_as_loop(n);
   }
   return NULL;
}

/* The state after node @x (inside the region) has completed. */
static unsigned
follow(const struct sm *sm, nir_cf_node *x)
{
   if (x == sm->root)
      return sm->exit_id;
   nir_cf_node *next = nir_cf_node_next(x);
   assert(next != NULL && next->type == nir_cf_node_block);
   return blk_id(sm, nir_cf_node_as_block(next));
}

static unsigned
loop_head(const struct sm *sm, nir_loop *loop)
{
   return blk_id(sm, nir_loop_first_block(loop));
}

/* @b is the last block of its list: where control goes after it. */
static unsigned
end_of_list(const struct sm *sm, nir_block *b)
{
   nir_cf_node *p = b->cf_node.parent;
   if (p->type == nir_cf_node_if)
      return follow(sm, p);
   assert(p->type == nir_cf_node_loop);
   return loop_head(sm, nir_cf_node_as_loop(p));
}

static bool
sm_plan(struct sm *sm, nir_function_impl *impl, void *mem_ctx)
{
   nir_index_blocks(impl);
   nir_block *first = nir_cf_node_cf_tree_first(sm->root);
   nir_block *last = nir_cf_node_cf_tree_last(sm->root);
   sm->base = first->index;
   sm->n = last->index - first->index + 1;
   sm->exit_id = sm->n;
   sm->brk_id = sm->n + 1;
   sm->cont_id = sm->n + 2;
   sm->need_brk = sm->need_cont = false;
   sm->plan = rzalloc_array(mem_ctx, struct sm_plan, sm->n);
   if (sm->plan == NULL)
      return false;

   nir_foreach_block_in_cf_node(block, sm->root) {
      struct sm_plan *p = &sm->plan[blk_id(sm, block)];
      p->block = block;
      p->guard_lo = p->guard_hi = -1;

      nir_instr *last_instr = nir_block_last_instr(block);
      if (last_instr != NULL && last_instr->type == nir_instr_type_jump) {
         nir_jump_instr *jump = nir_instr_as_jump(last_instr);
         nir_loop *t = enclosing_loop(block);
         const bool inside = t != NULL && node_inside(sm, &t->cf_node);
         switch (jump->type) {
         case nir_jump_break:
            if (!inside) {
               sm->need_brk = true;
               p->id_a = sm->brk_id;
            } else if (&t->cf_node == sm->root) {
               p->id_a = sm->exit_id;
            } else {
               p->id_a = follow(sm, &t->cf_node);
            }
            break;
         case nir_jump_continue:
            if (!inside) {
               sm->need_cont = true;
               p->id_a = sm->cont_id;
            } else {
               p->id_a = loop_head(sm, t);
            }
            break;
         default:
            /* return, halt, goto: not structured here. */
            return false;
         }
      } else {
         nir_cf_node *next = nir_cf_node_next(&block->cf_node);
         if (next == NULL) {
            p->id_a = end_of_list(sm, block);
         } else if (next->type == nir_cf_node_if) {
            nir_if *nif = nir_cf_node_as_if(next);
            p->select = true;
            p->cond = nif->condition.ssa;
            p->id_a = blk_id(sm, nir_if_first_then_block(nif));
            p->id_b = blk_id(sm, nir_if_first_else_block(nif));
         } else {
            nir_loop *loop = nir_cf_node_as_loop(next);
            if (nir_loop_has_continue_construct(loop))
               return false;
            p->id_a = loop_head(sm, loop);
         }
      }

      if (!sm->fs)
         continue;
      nir_cf_node *prev = nir_cf_node_prev(&block->cf_node);
      if (prev != NULL && prev->type != nir_cf_node_block &&
          node_has_loop(prev)) {
         p->guard_lo = blk_id(sm, nir_cf_node_cf_tree_first(prev));
         p->guard_hi = blk_id(sm, nir_cf_node_cf_tree_last(prev));
      } else if (prev == NULL &&
                 block->cf_node.parent->type == nir_cf_node_loop) {
         nir_loop *t = nir_cf_node_as_loop(block->cf_node.parent);
         if (list_has_loop(&t->body)) {
            p->guard_lo = blk_id(sm, block) + 1;
            p->guard_hi = blk_id(sm, nir_loop_last_block(t));
         }
      }
   }

   /* The root loop or IF itself must be structured as well. */
   if (sm->loop_mode &&
       nir_loop_has_continue_construct(nir_cf_node_as_loop(sm->root)))
      return false;
   return true;
}

static void
sm_build(struct sm *sm, nir_function_impl *impl)
{
   nir_builder b = nir_builder_create(impl);
   b.cursor = nir_before_cf_node(sm->root);
   nir_def *st = nir_decl_reg(&b, 1, 32, 0);

   if (sm->loop_mode) {
      nir_store_reg(&b, nir_imm_int(&b, 0), st);
   } else {
      nir_if *nif = nir_cf_node_as_if(sm->root);
      nir_def *entry =
         nir_bcsel(&b, nif->condition.ssa,
                   nir_imm_int(&b, blk_id(sm, nir_if_first_then_block(nif))),
                   nir_imm_int(&b, blk_id(sm, nir_if_first_else_block(nif))));
      nir_store_reg(&b, entry, st);
   }

   nir_loop *loop = nir_push_loop(&b);
   loop->control = nir_loop_control_dont_unroll;
   for (unsigned i = 0; i < sm->n; i++) {
      struct sm_plan *p = &sm->plan[i];
      nir_def *s = nir_load_reg(&b, st);
      nir_def *take = nir_ieq_imm(&b, s, i);
      if (p->guard_lo >= 0) {
         nir_def *in = nir_iand(&b, nir_ige_imm(&b, s, p->guard_lo),
                                nir_ilt_imm(&b, s, p->guard_hi + 1));
         take = nir_iand(&b, take, nir_inot(&b, nir_vote_any(&b, 1, in)));
      }
      nir_push_if(&b, take);
      nir_foreach_instr_safe(instr, p->block) {
         if (instr->type == nir_instr_type_jump)
            continue;
         nir_instr_remove(instr);
         nir_builder_instr_insert(&b, instr);
      }
      nir_def *next = p->select ?
         nir_bcsel(&b, p->cond, nir_imm_int(&b, p->id_a),
                   nir_imm_int(&b, p->id_b)) :
         nir_imm_int(&b, p->id_a);
      nir_store_reg(&b, next, st);
      nir_pop_if(&b, NULL);
   }
   nir_push_if(&b, nir_ige_imm(&b, nir_load_reg(&b, st), sm->exit_id));
   nir_jump(&b, nir_jump_break);
   nir_pop_if(&b, NULL);
   nir_pop_loop(&b, loop);

   if (sm->need_brk) {
      nir_push_if(&b, nir_ieq_imm(&b, nir_load_reg(&b, st), sm->brk_id));
      nir_jump(&b, nir_jump_break);
      nir_pop_if(&b, NULL);
   }
   if (sm->need_cont) {
      nir_push_if(&b, nir_ieq_imm(&b, nir_load_reg(&b, st), sm->cont_id));
      nir_jump(&b, nir_jump_continue);
      nir_pop_if(&b, NULL);
   }

   nir_cf_list old;
   nir_cf_extract(&old, nir_before_cf_node(sm->root),
                  nir_after_cf_node(sm->root));
   nir_cf_delete(&old);
}

/* Every phi, and every SSA value of a block inside a root that leaves its
 * block, into a register, so that those blocks can move freely.  Values
 * defined outside the roots stay SSA: the dispatch loop takes the root's
 * place, so they still dominate their uses.  (Not every block: the
 * decl_reg of the start block would be lowered as well.)
 */
static void
impl_to_regs(nir_function_impl *impl, struct util_dynarray *roots)
{
   nir_rematerialize_derefs_in_use_blocks_impl(impl);
   nir_foreach_block(block, impl)
      nir_lower_phis_to_regs_block(block, true);
   util_dynarray_foreach(roots, nir_cf_node *, root) {
      nir_foreach_block_in_cf_node(block, *root)
         nir_lower_ssa_defs_to_regs_block(block);
   }
   /* Every register starts as zero.  A value carried across dispatch
    * iterations is read (by the phis nir_lower_reg_intrinsics_to_ssa
    * builds) before the block that defines it has run in that invocation;
    * undefined, it became a GRF never written (g4sim GRF_UNINIT).  The
    * value is never used there, so zero changes nothing.
    */
   nir_intrinsic_instr *last_decl = NULL;
   nir_foreach_reg_decl(decl, impl)
      last_decl = decl;
   if (last_decl == NULL)
      return;
   nir_builder b = nir_builder_at(nir_after_instr(&last_decl->instr));
   nir_foreach_reg_decl(decl, impl) {
      if (nir_intrinsic_num_array_elems(decl) != 0)
         continue;
      nir_store_reg(&b, nir_imm_zero(&b, nir_intrinsic_num_components(decl),
                                     nir_intrinsic_bit_size(decl)),
                    &decl->def);
   }
}

/* The entry point's body inside `loop { body; break; }`. */
static nir_loop *
wrap_body(nir_function_impl *impl)
{
   nir_cf_list body;
   nir_cf_list_extract(&body, &impl->body);
   nir_builder b = nir_builder_at(nir_after_impl(impl));
   nir_loop *loop = nir_push_loop(&b);
   nir_cf_reinsert(&body, nir_before_cf_list(&loop->body));
   b.cursor = nir_after_cf_list(&loop->body);
   nir_jump(&b, nir_jump_break);
   nir_pop_loop(&b, loop);
   return loop;
}

static unsigned
state_machines(nir_shader *nir, unsigned level)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   void *mem_ctx = ralloc_context(NULL);
   struct util_dynarray roots;
   util_dynarray_init(&roots, mem_ctx);

   if (level >= 3) {
      nir_loop *all = wrap_body(impl);
      util_dynarray_append_typed(&roots, nir_cf_node *, &all->cf_node);
   } else {
      select_roots(&impl->body, 0, 0, &roots);
   }
   if (util_dynarray_num_elements(&roots, nir_cf_node *) == 0) {
      ralloc_free(mem_ctx);
      return 0;
   }

   impl_to_regs(impl, &roots);
   nir_validate_shader(nir, "g4vk flatten: registers");
   unsigned built = 0;
   util_dynarray_foreach(&roots, nir_cf_node *, root) {
      struct sm sm = {
         .root = *root,
         .loop_mode = (*root)->type == nir_cf_node_loop,
         .fs = nir->info.stage == MESA_SHADER_FRAGMENT,
      };
      if (!sm_plan(&sm, impl, mem_ctx))
         continue;
      sm_build(&sm, impl);
      nir_validate_shader(nir, "g4vk flatten: dispatch loop");
      built++;
   }
   nir_progress(true, impl, nir_metadata_none);
   NIR_PASS(_, nir, nir_lower_reg_intrinsics_to_ssa);
   ralloc_free(mem_ctx);
   return built;
}

/* ------------------------------------------------------------------------
 * Entry point
 * ------------------------------------------------------------------------ */

static void
cleanup(nir_shader *nir)
{
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_dce);
      NIR_PASS(progress, nir, nir_opt_dead_cf);
      NIR_PASS(progress, nir, nir_opt_constant_folding);
   } while (progress);
}

static void
if_conversion(nir_shader *nir)
{
   const nir_opt_peephole_select_options all = {
      .limit = ~0u,
      .indirect_load_ok = true,
      .expensive_alu_ok = true,
      .discard_ok = true,
   };
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, nir, nir_opt_peephole_select, &all);
      NIR_PASS(progress, nir, nir_opt_copy_prop);
      NIR_PASS(progress, nir, nir_opt_dce);
      NIR_PASS(progress, nir, nir_opt_dead_cf);
   } while (progress);
}

void
g4vk_nir_cf_depth(nir_shader *nir, unsigned *if_depth, unsigned *loop_depth)
{
   struct cf_depth d = { 0, 0 };
   list_depth(&nir_shader_get_entrypoint(nir)->body, 0, 0, &d);
   *if_depth = d.ifs;
   *loop_depth = d.loops;
}

unsigned
g4vk_nir_flatten_cf(nir_shader *nir, unsigned level)
{
   if (level == 0)
      return 0;

   if_conversion(nir);
   unsigned machines = 0;
   if (level >= 2) {
      /* Returns are structured exits for the state machine. */
      NIR_PASS(_, nir, nir_lower_returns);
      machines = state_machines(nir, level);
      if (machines > 0) {
         cleanup(nir);
         /* A demote now inside a dispatch loop: deferred to the end of the
          * shader, as every demote inside a loop is (g4vk_nir_lower.c).
          */
         if (nir->info.stage == MESA_SHADER_FRAGMENT) {
            bool deferred = false;
            NIR_PASS(deferred, nir, g4vk_nir_defer_loop_demotes);
            if (deferred)
               NIR_PASS(_, nir, nir_lower_vars_to_ssa);
         }
         /* No if-conversion of the dispatch IFs: it would run every block
          * in every iteration.
          */
      }
   }
   return machines;
}

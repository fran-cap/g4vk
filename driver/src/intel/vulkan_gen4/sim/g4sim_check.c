/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2 (checkers, quirks, math, lint).  Checker table, g4_report(), allow lists, definedness/poison/taint shadows, MRF tracking.
 *
 * P0 stub: every function returns G4_ERR_STUB (or does nothing / returns
 * the neutral value stated) until P2 (checkers, quirks, math, lint) implements it.  The contract is
 * in g4sim.h (reports) and g4sim_private.h section 2.
 */

#include "g4sim_private.h"

const struct g4_check_desc *
g4_check_info(enum g4_check id)
{
   (void)id;
   return NULL;
}

enum g4_check
g4_check_from_name(const char *name)
{
   (void)name;
   return G4_CHECK_COUNT;
}

bool
g4_report(struct g4_env *env, enum g4_check id, const struct g4_thread *t,
          const struct g4_kernel *k, uint32_t ip, int channel,
          const char *fmt, ...)
{
   (void)env;
   (void)id;
   (void)t;
   (void)k;
   (void)ip;
   (void)channel;
   (void)fmt;
   return false;
}

enum g4_status
g4_allow_parse(struct g4_env *env, const char *spec)
{
   (void)env;
   (void)spec;
   return G4_ERR_STUB;
}

void
g4_report_to_stderr(struct g4_env *env, const struct g4_report_event *ev)
{
   (void)env;
   (void)ev;
}

bool
g4_chk_write(struct g4_thread *t, const struct g4_insn *in,
             enum elk_reg_file file, unsigned nr, uint32_t bytes,
             uint32_t poison, uint32_t taint, unsigned flags)
{
   (void)t;
   (void)in;
   (void)file;
   (void)nr;
   (void)bytes;
   (void)poison;
   (void)taint;
   (void)flags;
   return false;
}

bool
g4_chk_read(struct g4_thread *t, const struct g4_insn *in, unsigned src,
            unsigned nr, uint32_t bytes, uint32_t *poison_out,
            uint32_t *taint_out)
{
   (void)t;
   (void)in;
   (void)src;
   (void)nr;
   (void)bytes;
   (void)poison_out;
   (void)taint_out;
   return false;
}

bool
g4_chk_flag_read(struct g4_thread *t, const struct g4_insn *in, unsigned sub,
                 uint16_t chans)
{
   (void)t;
   (void)in;
   (void)sub;
   (void)chans;
   return false;
}

void
g4_chk_flag_write(struct g4_thread *t, unsigned sub, uint16_t chans)
{
   (void)t;
   (void)sub;
   (void)chans;
}

bool
g4_chk_acc_read(struct g4_thread *t, const struct g4_insn *in, unsigned half,
                uint16_t chans)
{
   (void)t;
   (void)in;
   (void)half;
   (void)chans;
   return false;
}

void
g4_chk_acc_write(struct g4_thread *t, unsigned half, uint16_t chans,
                 uint16_t enabled)
{
   (void)t;
   (void)half;
   (void)chans;
   (void)enabled;
}

bool
g4_chk_send(struct g4_thread *t, const struct g4_insn *in,
            const struct g4_msg *m)
{
   (void)t;
   (void)in;
   (void)m;
   return false;
}

bool
g4_chk_eot(struct g4_thread *t)
{
   (void)t;
   return false;
}

void
g4_poison_grf(struct g4_thread *t, unsigned nr, uint32_t bytes)
{
   (void)t;
   (void)nr;
   (void)bytes;
}

uint32_t
g4_poison_test(const struct g4_thread *t, enum elk_reg_file file, unsigned nr,
               uint32_t bytes)
{
   (void)t;
   (void)file;
   (void)nr;
   (void)bytes;
   return 0;
}

int
g4sim_cmd_checks(int argc, char **argv)
{
   (void)argc;
   (void)argv;
   fprintf(stderr, "g4sim checks: not implemented (P2)\n");
   return 3;
}

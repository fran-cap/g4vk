/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (validating drm-shim, libg4vk_val_drm_shim.so).  Interface
 * fixed by P0.
 *
 * The shim (docs/design/batch-validator.md section 1.3) wraps Mesa's
 * intel_noop_drm_shim.c by inclusion, replaces EXECBUFFER2 / GEM_CREATE /
 * SET_TILING / BUSY / WAIT with a model of the i915 relocation contract,
 * builds a struct g4val_capture per execbuf and runs
 * g4val_check_execbuf() in-process.
 *
 * Environment (read once at drm_shim_driver_init):
 *    G4VAL_MOVE    none | evict:N | all | random:P   GTT movement model
 *                  (default evict:7; the differential pair uses none)
 *    G4VAL_SEED    PRNG seed for placement and random:P (default 1)
 *    G4VAL_BUSY    n: an object named by an execbuf reports busy for the
 *                  next n GEM_BUSY calls (default 0)
 *    G4VAL_CAPTURE <dir>: write <dir>/exec-<pid>-<stream>-<seq>.g4x for
 *                  every execbuf with a finding (G4VAL_CAPTURE_ALL=1:
 *                  every execbuf)
 *    and the session variables of g4val_options_from_env() (g4val.h).
 * These were G4SIM_* in the design; renamed because g4sim is the shader
 * simulator's namespace.
 */

#ifndef G4VAL_SHIM_H
#define G4VAL_SHIM_H

#include "../g4val_annotation.h"

#ifdef __cplusplus
extern "C" {
#endif

enum g4val_move_mode {
   G4VAL_MOVE_NONE = 0,
   G4VAL_MOVE_EVICT,     /* after every N-th execbuf, unbind the others */
   G4VAL_MOVE_ALL,       /* every execbuf rebinds every object */
   G4VAL_MOVE_RANDOM,    /* unbind with probability P/100 after an execbuf */
};

struct g4val_shim_config {
   enum g4val_move_mode move;
   uint32_t move_arg;    /* N for EVICT, P for RANDOM */
   uint64_t seed;
   uint32_t busy;
   const char *capture_dir;
   bool capture_all;
};

/* Parses the G4VAL_MOVE/SEED/BUSY/CAPTURE variables; 0 on success, a
 * negative g4val_status on a malformed value.
 */
int g4val_shim_config_from_env(struct g4val_shim_config *cfg);

/* The annotation receiver, exported by the shim under
 * G4VAL_ANNOTATE_SYMBOL (g4val_annotation.h).
 */
void g4val_annotate(const struct g4val_annotation *a);

#ifdef __cplusplus
}
#endif

#endif /* G4VAL_SHIM_H */

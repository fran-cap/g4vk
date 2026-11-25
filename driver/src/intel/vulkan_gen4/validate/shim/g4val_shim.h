/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (modelling drm-shim, libg4vk_val_drm_shim.so).
 *
 * The shim (docs/design/batch-validator.md section 1.3) wraps Mesa's
 * intel_noop_drm_shim.c by inclusion and replaces the ioctls whose results
 * the driver depends on with a model of the i915 contract on a GM45:
 * EXECBUFFER2 (placement in a 2 GiB global GTT, relocations, NO_RELOC,
 * HANDLE_LUT, offset write-back, the kernel's EINVAL/ENOENT cases),
 * GEM_CREATE (zero-filled), MMAP_OFFSET, SET/GET_TILING (Gen4 stride
 * rules), BUSY/WAIT (a busy model), SET/GET_CACHING, SET_DOMAIN, MADVISE
 * and the GETPARAM values that differ on a GM45.  It executes nothing.
 *
 * The shim does not link the walker or the rules: per execbuf it builds a
 * struct g4val_capture after relocation (final addresses and contents) and
 * writes it as a .g4x file; optionally it runs g4vk-batchcheck on each file
 * out of process.
 *
 * Environment (read once, at drm_shim_driver_init):
 *    G4VAL_MOVE    none | evict:N | all | random:P   GTT movement between
 *                  execbufs (default evict:7; the differential pair uses
 *                  none).  evict:N: after every N-th execbuf, every object
 *                  that execbuf did not name is unbound.  all: after every
 *                  execbuf every object is unbound.  random:P: after every
 *                  execbuf each bound object is unbound with probability
 *                  P/100.  An unbound object gets a new address when an
 *                  execbuf names it again; freed ranges are reused last.
 *    G4VAL_SEED    PRNG seed for random:P (default 1)
 *    G4VAL_BUSY    n: an object named by an execbuf reports busy to the next
 *                  n GEM_BUSY calls on it (or GEM_WAIT with timeout 0), or
 *                  until a GEM_WAIT with a timeout (default 0: never busy)
 *    G4VAL_CAPTURE <dir>: write <dir>/exec-<pid>-<stream>-<seq>.g4x for
 *                  every execbuf.  With G4VAL_CHECK, files whose check
 *                  passed are removed again unless G4VAL_CAPTURE_ALL=1.
 *    G4VAL_CAPTURE_MAXBO  KiB (default 1024): contents are stored for the
 *                  batch objects, every object that carries relocations and
 *                  every other object up to this size; larger objects are
 *                  metadata only.  0: contents of every object.
 *    G4VAL_CAPTURE_MAX    stop writing after this many files (0: no limit)
 *    G4VAL_CAPTURE_LOG=1  after each capture file, the line
 *                  "g4val-shim: capture <file name>" on the process's
 *                  stdout, flushed: in the order of the test program's own
 *                  stdout lines, so that a runner attributes each execbuf
 *                  to the test case running (toolchain/validate)
 *    G4VAL_ONLY    "stream:seq" or "stream:seq-seq": capture only these
 *    G4VAL_CHECK   path of g4vk-batchcheck: run "check FILE" on every
 *                  capture written (synchronously, LD_PRELOAD removed); its
 *                  output goes to stderr
 *    G4VAL_ABORT=1 abort() when the checker reports findings (exit 1) or
 *                  when the model rejects an execbuf
 *    G4VAL_VERBOSE=1  one summary line on stderr at process exit, and a
 *                  line per execbuf with G4VAL_VERBOSE=2
 * These were G4SIM_* in the design; renamed because g4sim is the shader
 * simulator's namespace.
 *
 * Streams: a stream is a DRM file description (dup'ed fds share it),
 * numbered from 0 in the order of its first execbuf; seq counts execbufs on
 * the stream from 0.
 */

#ifndef G4VAL_SHIM_H
#define G4VAL_SHIM_H

#include <stdbool.h>
#include <stdint.h>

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
   bool capture_log;         /* G4VAL_CAPTURE_LOG */
   uint64_t capture_maxbo;   /* bytes; 0: no limit */
   uint64_t capture_max;     /* files; 0: no limit */
   bool only;                /* G4VAL_ONLY given */
   uint64_t only_stream, only_seq_first, only_seq_last;
   const char *check_path;
   bool abort_on_finding;
   uint32_t verbose;
};

/* Parses the G4VAL_MOVE/SEED/BUSY/CAPTURE*... variables; 0 on success, a
 * negative g4val_status on a malformed value (the field keeps its default).
 */
int g4val_shim_config_from_env(struct g4val_shim_config *cfg);

/* Parses one G4VAL_MOVE value into @cfg; 0 or a negative g4val_status. */
int g4val_shim_parse_move(const char *spec, struct g4val_shim_config *cfg);

/* The annotation receiver, exported by the shim under
 * G4VAL_ANNOTATE_SYMBOL (g4val_annotation.h).
 */
void g4val_annotate(const struct g4val_annotation *a);

/* Test controls, exported (found with dlsym by tests/shim): change the
 * movement mode, unbind every object now (another client evicting the whole
 * GTT), set the busy count of later execbufs.  Return 0 or a negative
 * g4val_status.
 */
typedef int (*g4val_shim_set_move_fn)(const char *spec);
typedef void (*g4val_shim_evict_all_fn)(void);
typedef void (*g4val_shim_set_busy_fn)(uint32_t n);
int g4val_shim_set_move(const char *spec);
void g4val_shim_evict_all(void);
void g4val_shim_set_busy(uint32_t n);

#ifdef __cplusplus
}
#endif

#endif /* G4VAL_SHIM_H */

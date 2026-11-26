/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * g4sim internal interfaces between the packages (P0 contract).  Not used
 * by the driver.  Sections:
 *
 *   1. Interpreter internals        P1 implements, P1 calls
 *   2. Checker hooks                P2 implements, P1 (and P5) call
 *   3. Capture reader               P3 implements, P5/P4 call
 *   4. Payload builders and replay  P5 implements, P5/P9 call
 *   5. Test files                   P0 implements (g4sim_testfile.c), P1/P4 call
 *   6. Subcommands of g4sim         each package implements its own
 *   7. Image files (.g4i)           P4 and P5 write, P5 reads
 *
 * Every function here follows the conventions at the top of g4sim.h.
 */

#ifndef G4SIM_PRIVATE_H
#define G4SIM_PRIVATE_H

#include <stddef.h>

#include "g4sim.h"
#include "g4sim_capture_format.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * 1. Interpreter internals (P1: g4sim_region.c, g4sim_alu.c,
 *    g4sim_mask.c, g4sim_exec.c).  Only P1 calls these; they are listed so
 *    that the five P1 files agree and P2's unit tests can drive single
 *    steps.  P1 may add static helpers freely; a change to a prototype here
 *    is a contract change (bump G4SIM_VERSION_MAJOR, tell the lead).
 * ======================================================================== */

/* Channel values in canonical form (design 7.2): one ALU implementation per
 * opcode.  Integers are sign- or zero-extended to 64 bits according to
 * the source type, floats widened to double; the execution type of design
 * 3.3 decides which member the ALU uses.
 */
struct g4_vals {
   unsigned n;                  /* channels in this half: exec_size or exec_size / 2 */
   bool is_float;               /* f[] valid, else i[] */
   int64_t i[16];
   double f[16];
   uint32_t raw[16];            /* source bit pattern (raw moves, VF/V expansion) */
   uint16_t undef;              /* channel read undefined bytes */
   uint16_t poison;             /* channel read poisoned bytes */
   uint16_t taint;              /* channel read CMP_HIGH_BITS-tainted bytes (raw moves carry it) */
};

/* Evaluate() flags (PRM V4 14.1.3). */
/* The NaN float arithmetic and the math function produce on the X200s
 * (quirk nan_canonical, driver/STATUS.md "g4sim").
 */
#define G4_NAN_CANONICAL 0xffc00000u

#define G4_EVAL_NO_PMASK (1u << 0)   /* sel: predicate is a source select */
#define G4_EVAL_NO_CMASK (1u << 1)   /* while */
#define G4_EVAL_NO_CHECK (1u << 2)   /* recompute only: no flag-read check, no report */

/* g4sim_mask.c.  The predication mask PMask of insn for half h (same bit
 * convention as g4_evaluate), after PredInv; 0xffff without predication.
 * With check, calls g4_chk_flag_read for the flag bits it reads and
 * reports F01_USED.
 */
uint16_t g4_pmask(struct g4_thread *t, const struct g4_insn *in,
                  unsigned half, bool check);

/* g4sim_region.c.  Channel c of r converted to the destination type of in
 * (saturation included), as the number the destination receives:
 * *is_float selects *f (float value) or *i (the integer as the
 * destination type holds it, sign- or zero-extended).  Used for the
 * conditional modifier of non-compare opcodes (design 3.4).
 */
void g4_dst_value(const struct g4_insn *in, const struct g4_vals *r,
                  unsigned c, bool *is_float, double *f, int64_t *i);

/* g4sim_region.c.  g4_store_dst() with extra g4_chk_write() flags
 * (G4_WR_IMPLIED for the implied move of a send).
 */
enum g4_status g4_store_dst_flags(struct g4_thread *t,
                                  const struct g4_insn *in, unsigned half,
                                  const struct g4_vals *r, uint16_t emask,
                                  unsigned wr_flags);

/* g4sim_exec.c.  Reports an instruction or mode outside the model on
 * stderr ("g4sim: UNIMPLEMENTED ..." with the disassembly) and returns
 * G4_ERR_UNIMPLEMENTED.  No checker id exists for it (design 3).
 */
enum g4_status g4_unimplemented(struct g4_thread *t, const struct g4_insn *in,
                                const char *fmt, ...) PRINTFLIKE(3, 4);

/* g4sim_mask.c.  EMask of insn for half h (0, or 1 for the second half of a
 * compressed instruction) per design 3.4, as a 16-bit channel mask of the
 * instruction's channels (bit 0 = first channel of the half).  Reads the
 * flag (g4_chk_flag_read) when predicated.
 */
uint16_t g4_evaluate(struct g4_thread *t, const struct g4_insn *in,
                     unsigned half, unsigned flags);

/* g4sim_mask.c.  True for if, iff, else, endif, do, while, break, cont,
 * halt, jmpi, msave, mrest, push, pop, and for add/mov with an IP
 * destination (single program flow branches, elk_eu_emit.c
 * convert_IF_ELSE_to_ADD): ip as a source reads the IP of the instruction
 * itself, a write to ip sets the next IP with no further increment.
 */
bool g4_is_flow(const struct g4_insn *in);

/* g4sim_mask.c.  Executes a flow-control instruction (design 3.5):
 * updates masks and stacks (or not, with cr0.0 SPF), reports
 * MASKSTACK_WRAP, and writes *next_ip (preset to ip + length).  Returns
 * G4_ERR_CHECK if a report asked to stop, G4_ERR_UNIMPLEMENTED for
 * msave/mrest/push/pop.
 */
enum g4_status g4_exec_flow(struct g4_thread *t, const struct g4_insn *in,
                            uint32_t *next_ip);

/* g4sim_mask.c.  Writes the conditional-modifier result cond for half h to
 * f0.<flag_subreg>: enabled channels only, or all exec_size channels with
 * quirk flag_write_all (design 3.4).  Calls g4_chk_flag_write.
 */
void g4_write_flag(struct g4_thread *t, const struct g4_insn *in,
                   unsigned half, uint16_t cond, uint16_t emask);

/* g4sim_region.c.  Gathers source src (0/1) of half h into *v: region
 * address computation (design 3.3, indirect 1x1 and VxH), immediates
 * including V and VF, type extension, source modifiers (negate on a logic
 * opcode is arithmetic on Gen4).  Calls g4_chk_read for every register
 * byte range it reads in an enabled channel (emask), g4_chk_acc_read /
 * g4_chk_flag_read for ARF sources.  REGION_BOUNDS on violations.
 */
enum g4_status g4_fetch_src(struct g4_thread *t, const struct g4_insn *in,
                            unsigned src, unsigned half, uint16_t emask,
                            struct g4_vals *v);

/* g4sim_region.c.  Converts r to the destination type (design 3.3:
 * float-to-int toward zero with clamping, NaN -> 0, saturate), writes the
 * enabled channels of half h (MRF: COMPR4 / m(n+1) for the second half),
 * after calling g4_chk_write for each register touched with the bytes it
 * writes and the poison bytes of the poisoned channels.  Raw moves keep
 * the bit pattern.
 */
enum g4_status g4_store_dst(struct g4_thread *t, const struct g4_insn *in,
                            unsigned half, const struct g4_vals *r,
                            uint16_t emask);

/* g4sim_alu.c.  r = op(a, b) for every channel of the half (disabled
 * channels too: the accumulator update and flags use them); implicit
 * accumulator update (g4_chk_acc_write) unless cr0.0 bit 1 is set or the
 * opcode has none (logic opcodes); integer multiply per design 3.6
 * (MUL_DD_DST).  Returns G4_ERR_UNIMPLEMENTED for sad2, sada2, wait.
 */
enum g4_status g4_exec_alu(struct g4_thread *t, const struct g4_insn *in,
                           unsigned half, const struct g4_vals *a,
                           const struct g4_vals *b, struct g4_vals *r);

/* g4sim_alu.c.  Per-channel condition for in->cmod (design 3.4): for
 * cmp/cmpn from a - b before conversion, else from the result after
 * saturation/conversion; NaN rules; rnd* increment for .r.
 */
uint16_t g4_compute_cond(const struct g4_quirks *q, const struct g4_insn *in,
                         const struct g4_vals *a, const struct g4_vals *b,
                         const struct g4_vals *r);

/* ========================================================================
 * 2. Checker hooks (P2: g4sim_check.c).  P1 calls these at the points
 *    stated; they maintain the shadow state of struct g4_thread (def,
 *    poison, cmp taint, MRF tracking, flag/acc def) and call g4_report().
 *    Each returns true if the thread must stop (g4_report's result).
 *    P1 does not touch the shadow arrays itself.
 * ======================================================================== */

/* g4_chk_write() flags */
#define G4_WR_R0COPY   (1u << 0) /* whole-register copy of r0 into an MRF (mov(8) mN, g0 / mov(8) mN, r0<8;8,1>:ud) */
#define G4_WR_IMPLIED  (1u << 1) /* the implied move of a SEND (exempt from MRF_CLOBBER) */
#define G4_WR_CMP      (1u << 2) /* destination of cmp/cmpn: set the CMP_HIGH_BITS taint */
#define G4_WR_RESPONSE (1u << 3) /* write-back of a SEND response */
#define G4_WR_RAWMOVE  (1u << 4) /* raw move: taint_bytes carries the source taint */

/* Before P1 writes bytes `bytes` of register nr of file (FIXED_GRF or MRF):
 * marks them defined, sets their poison bits to `poison` (subset of
 * bytes) and their taint to `taint` (G4_WR_RAWMOVE) or to all of `bytes`
 * (G4_WR_CMP) or clears it; GRF_RANGE for nr >= kernel grf_count; for an
 * MRF updates mrf_track and reports MRF_CLOBBER (pending bytes overwritten
 * by a non-header write, design 5.2 exemptions).
 */
bool g4_chk_write(struct g4_thread *t, const struct g4_insn *in,
                  enum elk_reg_file file, unsigned nr, uint32_t bytes,
                  uint32_t poison, uint32_t taint, unsigned flags);

/* Before P1 reads bytes `bytes` of GRF nr for source src of in (enabled
 * channels only): GRF_UNINIT for bytes without def bit, GRF_RANGE,
 * CMP_HIGH_BITS for tainted bytes (exemptions as in struct g4_thread).
 * *poison_out / *taint_out receive the poison/taint bits of the bytes
 * (may be NULL).
 */
bool g4_chk_read(struct g4_thread *t, const struct g4_insn *in,
                 unsigned src, unsigned nr, uint32_t bytes,
                 uint32_t *poison_out, uint32_t *taint_out);

/* Flag f0.<sub>: a read of channels `chans` (predication or source):
 * FLAG_UNINIT for channels without def bit.  A write marks them defined.
 */
bool g4_chk_flag_read(struct g4_thread *t, const struct g4_insn *in,
                      unsigned sub, uint16_t chans);
void g4_chk_flag_write(struct g4_thread *t, unsigned sub, uint16_t chans);

/* Accumulator acc<half>: a read of channels `chans`: ACC_UNINIT,
 * ACC_DISABLED_CHANNEL.  A write of channels `chans` of which `enabled`
 * were enabled: marks them defined and records written_disabled.
 */
bool g4_chk_acc_read(struct g4_thread *t, const struct g4_insn *in,
                     unsigned half, uint16_t chans);
void g4_chk_acc_write(struct g4_thread *t, unsigned half, uint16_t chans,
                      uint16_t enabled);

/* After the implied move and before the shared function runs: MRF_WRAP,
 * MRF_UNINIT (bytes the message type reads, enabled channels; for message
 * types P2 does not know in detail: all mlen registers), MRF_STALE,
 * SEND_DESC, SEND_EOT_DST; then marks the payload bytes consumed
 * (pending_ip = G4_MRF_NO_WRITER) and records last_send_*.
 */
bool g4_chk_send(struct g4_thread *t, const struct g4_insn *in,
                 const struct g4_msg *m);

/* At EOT, after the EOT send: MASKSTACK_AT_EOT, AMASK_AT_EOT. */
bool g4_chk_eot(struct g4_thread *t);

/* Poison helpers for the shared functions (P5/P7): marks/tests poison bits
 * of GRF bytes.
 */
void g4_poison_grf(struct g4_thread *t, unsigned nr, uint32_t bytes);
uint32_t g4_poison_test(const struct g4_thread *t, enum elk_reg_file file,
                        unsigned nr, uint32_t bytes);

/* ========================================================================
 * 3. Capture reader (P3: g4sim_capture_read.c)
 * ======================================================================== */

#define G4C_MAX_CHUNKS 256

struct g4c_chunk_ref {
   uint32_t fourcc;
   uint32_t size;
   const uint8_t *payload;      /* 4-byte aligned, inside g4c_file.data */
};

/* A parsed capture.  The structure pointers point into data (validated:
 * the fixed structure fits in its chunk; every (offset, size) pair lies in
 * its chunk; counts times element sizes fit).  NULL when the chunk is
 * absent.
 */
struct g4c_file {
   uint8_t *data;               /* the whole file, malloc'd, owned */
   size_t size;
   const struct g4c_head *head;
   const struct g4c_kern *kern[G4C_NUM_STAGES];
   const struct g4c_unit *unit[G4C_NUM_STAGES];
   const struct g4c_curb *curb;
   const struct g4c_vert *vert;
   const struct g4c_rast *rast;
   const char *note;            /* not NUL-terminated */
   uint32_t note_size;
   struct g4c_chunk_ref chunk[G4C_MAX_CHUNKS];
   unsigned num_chunks;
   char path[512];              /* for messages; "" for memory */
};

/* Reads and validates a file.  G4_ERR_IO (cannot read), G4_ERR_INVALID
 * (structure), G4_ERR_VERSION (major differs).  On error *f is zeroed and
 * a message is in err (if not NULL).
 */
enum g4_status g4c_open(struct g4c_file *f, const char *path, char *err,
                        size_t err_size);
/* The same for a buffer; the buffer is copied. */
enum g4_status g4c_open_memory(struct g4c_file *f, const void *data,
                               size_t size, char *err, size_t err_size);
void g4c_close(struct g4c_file *f);

/* Pointer to a validated (offset, size) range of the chunk holding
 * `fixed` (a pointer returned in struct g4c_file), NULL if size is 0.
 */
const void *g4c_range(const struct g4c_file *f, const void *fixed,
                      uint32_t offset, uint32_t size);
/* The n-th chunk with fourcc (0-based), NULL if none. */
const struct g4c_chunk_ref *g4c_find(const struct g4c_file *f,
                                     uint32_t fourcc, unsigned n);

/* Decodes the kernel of a stage: g4_kernel_decode() over the KERN code,
 * with grf_count from the UNIT chunk.  G4_ERR_INVALID if absent.
 */
enum g4_status g4c_decode_kernel(const struct g4c_file *f,
                                 enum g4_stage stage,
                                 const struct intel_device_info *devinfo,
                                 const struct elk_isa_info *isa,
                                 struct g4_kernel *k);

/* ========================================================================
 * 4. Payload builders and replay (P5: g4sim_payload.c, g4sim_setup.c,
 *    g4sim_rast.c, g4sim_replay.c)
 * ======================================================================== */

/* One FS thread dispatch (design 3.9). */
struct g4_fs_dispatch {
   unsigned width;              /* 8 or 16 */
   uint16_t subspan_x[4], subspan_y[4]; /* upper-left pixel of each subspan (width/4 used) */
   uint16_t pixel_mask;         /* covered pixels (r0.0[15:0] copy and [31:16]) */
   uint16_t dispatch_mask;      /* all four pixels of each lit subspan (DMask) */
   bool back_facing;
   float start_x, start_y;      /* r1.0 / r1.1: start vertex */
   const float *src_depth;      /* per pixel, width entries, or NULL */
   const g4_reg *curbe;         /* curbe_regs registers, or NULL */
   unsigned curbe_regs;
   const g4_reg *setup;         /* setup_regs registers from g4sim_setup.c */
   unsigned setup_regs;
   unsigned grf_start;          /* dispatch_grf_start_reg or _16 */
   bool src_depth_present, aa_present, dst_depth_present; /* r2.. layout */
   uint64_t noise_seed;         /* opaque r0 fields; 0 = zero */
};

/* Fills r0, r1, the optional depth registers, the CURBE at grf_start and
 * the setup data after it, marking exactly those bytes defined.
 */
void g4_build_fs_payload(struct g4_thread *t, const struct g4_fs_dispatch *d);

/* One VS thread dispatch: two vertices (SIMD4x2). */
struct g4_vs_dispatch {
   unsigned num_vertices;       /* 1 or 2: DMask 0x000f or 0x00ff */
   uint32_t urb_handle[2];      /* r0.0, r0.1 */
   const g4_reg *curbe;
   unsigned curbe_regs;
   /* Vertex elements of each vertex: urb_read_length registers' worth of
    * 4-dword attributes, interleaved into dwords 3:0 / 7:4 by the builder.
    */
   const uint32_t (*attr[2])[4];
   unsigned num_attrs;
   unsigned grf_start;          /* dispatch_grf_start_reg */
   uint64_t noise_seed;
};

void g4_build_vs_payload(struct g4_thread *t, const struct g4_vs_dispatch *d);

/* Replay of one capture (tier 1, design 7.3). */
struct g4_replay_options {
   unsigned widths;             /* bit 0: SIMD8, bit 1: SIMD16 (both: SIMD_MISMATCH) */
   bool noise;                  /* run twice with noise (NOISE_MISMATCH) */
   bool quirk_differential;     /* PRM_CONFLICT quirks flipped (QUIRK_MISMATCH) */
   const char *out_path;        /* raw image of RT 0, or NULL */
   FILE *trace;                 /* trace of the first failing thread, or NULL */
};

enum g4_status g4_replay(const struct g4c_file *f, struct g4_env *env,
                         const struct g4_replay_options *opt);

/* ========================================================================
 * 5. Test files (P0: g4sim_testfile.c).  Syntax only; the keys and their
 *    meaning are in tests/README.md.  Used by "g4sim eu" (P1) and
 *    g4sim_vkrun (P4).
 * ======================================================================== */

struct g4t_entry {
   const char *key;             /* "expect" */
   const char *qualifier;       /* "+flag_write_all" of "expect[+flag_write_all]:", or NULL */
   const char *value;           /* inline value, or the block text (lines joined with '\n', indentation removed) */
   bool is_block;
   unsigned line;               /* 1-based line of the key */
};

struct g4t_file {
   char *text;                  /* owned; entries point into it */
   struct g4t_entry *entry;
   unsigned num_entries;
   char path[512];
};

/* Parses a .g4t file (grammar: tests/README.md, "File syntax").
 * G4_ERR_IO, or G4_ERR_INVALID with "path:line: message" in err.
 */
enum g4_status g4t_parse_file(struct g4t_file *f, const char *path,
                              char *err, size_t err_size);
/* The same for text in memory (copied); name is used in messages. */
enum g4_status g4t_parse_text(struct g4t_file *f, const char *name,
                              const char *text, char *err, size_t err_size);
void g4t_free(struct g4t_file *f);
/* The n-th entry with key (any qualifier), NULL if none. */
const struct g4t_entry *g4t_get(const struct g4t_file *f, const char *key,
                                unsigned n);

/* ========================================================================
 * 7. Image files (.g4i; placed before section 6): the read-back of g4sim_vkrun (P4) and the output
 *    of "g4sim replay --out" (P5), compared by "g4sim cmp" (P5).  A
 *    struct g4i_header (little-endian) followed by height rows of
 *    width * texel_size bytes, top row first, no row padding, texels in
 *    the attachment format's memory layout (VkFormat vk_format; for
 *    integer formats the raw integers, for float formats IEEE bits).
 *    One file per colour attachment.  Writers and readers use only this
 *    definition.
 * ======================================================================== */

#define G4I_MAGIC 0x31493447u   /* "G4I1" */

struct g4i_header {
   uint32_t magic;              /* G4I_MAGIC */
   uint32_t width, height;
   uint32_t vk_format;          /* VkFormat */
   uint32_t texel_size;         /* bytes per texel */
   /* Per pixel coverage written (1 byte per pixel, after the texels) when
    * 1: lets "cmp" ignore pixels the draw did not touch.
    */
   uint32_t has_coverage;
   uint32_t reserved[2];        /* 0 */
};

/* ========================================================================
 * 6. Subcommands of the g4sim program.  g4sim_main.c (P0) dispatches
 *    "g4sim <cmd> args..." to g4sim_cmd_<cmd>(argc, argv) with argv[0] =
 *    "<cmd>".  Exit codes: 0 pass; 1 a test failed or a checker fired
 *    (results printed); 2 usage or input error; 3 not implemented (stub or
 *    UNIMPLEMENTED).  Each package implements its own commands; a stub
 *    prints "g4sim <cmd>: not implemented (P<n>)" and returns 3.
 * ======================================================================== */

/* P1, g4sim_eutest.c: g4sim eu [--elk-asm PATH] [--quirk SPEC] test.g4t... */
int g4sim_cmd_eu(int argc, char **argv);
/* P2, g4sim_lint.c: g4sim lint [--allow SPEC] file.g4c... */
int g4sim_cmd_lint(int argc, char **argv);
/* P2, g4sim_check.c: g4sim checks (prints the checker table). */
int g4sim_cmd_checks(int argc, char **argv);
/* P2, g4sim_quirks.c: g4sim quirks (prints the registry and defaults). */
int g4sim_cmd_quirks(int argc, char **argv);
/* P3, g4sim_capture_read.c: g4sim info file.g4c... (chunks, keys, unit
 * state, payload map, disassembly of every kernel).
 */
int g4sim_cmd_info(int argc, char **argv);
/* P5, g4sim_replay.c: g4sim replay file.g4c --out img.raw
 * [--width 8|16|both] [--quirk SPEC] [--trace] [--allow SPEC].
 */
int g4sim_cmd_replay(int argc, char **argv);
/* P5, g4sim_replay.c: g4sim cmp a.raw b.raw --tol SPEC. */
int g4sim_cmd_cmp(int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif /* G4SIM_PRIVATE_H */

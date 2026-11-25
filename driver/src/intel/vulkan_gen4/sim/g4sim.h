/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * g4sim: host-side simulator of the Gen4.5 (G45/GM45) execution unit.
 * Public interface of the core (P0 contract; design:
 * docs/design/eu-simulator.md, sections 3, 5 and 7).
 *
 * The core takes kernel bytes and a thread payload and knows nothing about
 * Vulkan.  Decoding, uncompaction, disassembly and validation are elk's
 * (libintel_compiler_elk); the semantics are implemented independently.
 *
 * Ownership of the implementation (one writer per file, see
 * sim/tests/README.md "Packages"):
 *
 *   g4sim_decode.c   P1  g4_kernel_decode, g4_kernel_finish, g4_kernel_insn_at
 *   g4sim_region.c   P1  operand fetch/store (g4sim_private.h)
 *   g4sim_alu.c      P1  ALU opcodes (g4sim_private.h)
 *   g4sim_mask.c     P1  Evaluate, predication, flags, flow control
 *   g4sim_exec.c     P1  g4_env_init, g4_thread_init, g4_thread_run,
 *                        g4_disasm_insn
 *   g4sim_check.c    P2  g4_report, g4_check_info, g4_chk_* (private)
 *   g4sim_quirks.c   P2  g4_quirks_*, g4_quirk_info
 *   g4sim_sf_math.c  P2  g4_sf_math
 *   g4sim_lint.c     P2  g4_lint_kernel, g4_lint_depth_scan
 *   g4sim_sf_dp.c    P5  g4_sf_dp_write (tier 1), g4_sf_dp_read (tier 2, P7)
 *   g4sim_sf_urb.c   P5  g4_sf_urb
 *   g4sim_util.c     P0  g4_status_name, g4_stage_name, g4_devinfo_init_g4x
 *
 * Conventions used by every prototype below:
 *
 *   - Status: functions return enum g4_status; G4_OK is success.  A
 *     function that is still a P0 stub returns G4_ERR_STUB and changes
 *     nothing.  Out parameters are written only on G4_OK.
 *   - Channels: channel c of an instruction is bit c of a 16-bit mask
 *     (bit 0 = channel 0).  "Enabled" means set in the instruction's EMask
 *     (PRM V4 14.1.3, design 3.4) for that half.
 *   - Byte masks: one bit per byte of a 32-byte register (bit b = byte b).
 *   - IP: a byte offset from the start of the kernel's program buffer
 *     (struct g4_kernel.code), not a graphics address.  All instructions
 *     start at a multiple of 8; uncompacted instructions at a multiple of
 *     16 (G45 rule, elk_eu_compact.c:23-31).
 *   - Ownership: the caller owns every struct it passes in; the core keeps
 *     no pointer past the call unless the prototype says so
 *     (g4_thread keeps kernel and env).
 */

#ifndef G4SIM_H
#define G4SIM_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "compiler/elk/elk_inst.h"     /* elk_inst, field accessors */
#include "compiler/elk/elk_isa_info.h" /* struct elk_isa_info, enum elk_opcode */
#include "compiler/elk/elk_reg_type.h" /* enum elk_reg_type */
#include "dev/intel_device_info.h"
#include "util/macros.h"               /* PRINTFLIKE */

#ifdef __cplusplus
extern "C" {
#endif

/* "g4sim <major>.<minor>": the major number changes with any change to
 * this header, g4sim_private.h, the two .def tables or the test-file
 * grammar (tests/README.md) that existing code or tests must follow.
 */
#define G4SIM_VERSION_MAJOR 0
#define G4SIM_VERSION_MINOR 1
#define G4SIM_VERSION_STRING "0.1"

/* PCI device id the simulator models (GM45, "g4x" in Mesa). */
#define G4SIM_PCI_ID 0x2a42

/* ------------------------------------------------------------------------
 * Status, stages, checks, quirks
 * ------------------------------------------------------------------------ */

enum g4_status {
   G4_OK = 0,
   /* The function is a P0 stub: not written yet. */
   G4_ERR_STUB,
   /* The input uses an instruction, operand mode or message outside the
    * model (design 3: "never guessed").  The report says which.
    */
   G4_ERR_UNIMPLEMENTED,
   /* g4_thread_run: the step budget was exceeded (G4_CHECK_HANG reported). */
   G4_ERR_HANG,
   /* g4_thread_run: IP left the kernel or illegal ran (G4_CHECK_NO_EOT). */
   G4_ERR_NO_EOT,
   /* g4_thread_run: a FATAL checker or a checker with env->stop_on_error
    * stopped the thread.
    */
   G4_ERR_CHECK,
   /* Malformed input: undecodable instruction, bad capture, bad test. */
   G4_ERR_INVALID,
   G4_ERR_IO,
   G4_ERR_NOMEM,
   /* Capture or test file of an unsupported format version. */
   G4_ERR_VERSION,
   G4_STATUS_COUNT,
};

/* "OK", "STUB", "UNIMPLEMENTED", ... (g4sim_util.c, P0). */
const char *g4_status_name(enum g4_status s);

/* Kernel kinds.  The numbers are also the on-disk stage numbers of the
 * capture format (G4C_STAGE_*, g4sim_capture_format.h).
 */
enum g4_stage {
   G4_STAGE_VS = 0,
   G4_STAGE_FS = 1,
   G4_STAGE_CLIP = 2,
   G4_STAGE_SF = 3,
   G4_STAGE_COUNT,
};

/* "vs", "fs", "clip", "sf" (g4sim_util.c, P0). */
const char *g4_stage_name(enum g4_stage s);

enum g4_check {
#define G4SIM_CHECK(id, sev, tier, by, desc) G4_CHECK_##id,
#include "g4sim_checks.def"
#undef G4SIM_CHECK
   G4_CHECK_COUNT,
};

enum g4_severity {
   G4_SEV_WARN,
   G4_SEV_ERROR,
   G4_SEV_FATAL,
};

struct g4_check_desc {
   const char *name;          /* "MRF_CLOBBER" */
   enum g4_severity severity;
   unsigned tier;
   const char *description;
};

/* Table entry of a checker; NULL for id >= G4_CHECK_COUNT (P2). */
const struct g4_check_desc *g4_check_info(enum g4_check id);
/* Inverse of g4_check_info()->name; G4_CHECK_COUNT if unknown (P2). */
enum g4_check g4_check_from_name(const char *name);

enum g4_quirk {
#define G4SIM_QUIRK(name, def, ev, mode, ref, desc) G4_QUIRK_##name,
#include "g4sim_quirks.def"
#undef G4SIM_QUIRK
   G4_QUIRK_COUNT,
};

/* One bool per registry entry, named as in g4sim_quirks.def. */
struct g4_quirks {
#define G4SIM_QUIRK(name, def, ev, mode, ref, desc) bool name;
#include "g4sim_quirks.def"
#undef G4SIM_QUIRK
};

enum g4_quirk_evidence { G4_EV_PRM, G4_EV_PRM_CONFLICT, G4_EV_MEASURED, G4_EV_GUESS };
enum g4_quirk_mode { G4_QM_MODEL, G4_QM_POISON };

struct g4_quirk_desc {
   const char *name;
   bool default_on;
   enum g4_quirk_evidence evidence;
   enum g4_quirk_mode mode;
   const char *reference;
   const char *description;
};

/* P2, g4sim_quirks.c. */
const struct g4_quirk_desc *g4_quirk_info(enum g4_quirk q);
/* Every entry to its registry default. */
void g4_quirks_set_defaults(struct g4_quirks *q);
/* Applies "+name,-name,name" (bare name = +) to *q in order.  Whitespace
 * around entries is ignored; an empty or NULL spec changes nothing.  On an
 * unknown name returns G4_ERR_INVALID, writes a message to err (if not
 * NULL, NUL-terminated, at most err_size bytes) and leaves *q unchanged.
 */
enum g4_status g4_quirks_parse(struct g4_quirks *q, const char *spec,
                               char *err, size_t err_size);
/* g4_quirks_parse(q, getenv("G4SIM_QUIRKS"), ...). */
enum g4_status g4_quirks_from_env(struct g4_quirks *q, char *err,
                                  size_t err_size);
/* Reads/writes a quirk by number (for loops over the registry). */
bool g4_quirk_get(const struct g4_quirks *q, enum g4_quirk id);
void g4_quirk_set(struct g4_quirks *q, enum g4_quirk id, bool on);

/* ------------------------------------------------------------------------
 * Registers
 * ------------------------------------------------------------------------ */

/* One 256-bit register (GRF, MRF, or a message/response register). */
typedef union {
   uint8_t ub[32];
   int8_t b[32];
   uint16_t uw[16];
   int16_t w[16];
   uint32_t ud[8];
   int32_t d[8];
   float f[8];
} g4_reg;

#define G4_NUM_GRF 128
#define G4_NUM_MRF 16

/* No MRF write recorded for the byte (since dispatch, or since the byte
 * was consumed by a SEND).
 */
#define G4_MRF_NO_WRITER UINT32_MAX

/* Per MRF register: what the checker helpers need for MRF_UNINIT,
 * MRF_CLOBBER and MRF_STALE (written only by g4_chk_write/g4_chk_send, P2).
 */
struct g4_mrf_track {
   /* Per byte: IP of the last instruction that wrote it and whose value no
    * SEND has consumed yet; G4_MRF_NO_WRITER if none.
    */
   uint32_t pending_ip[32];
   /* Per byte: IP of the last writer, consumed or not (MRF_STALE);
    * G4_MRF_NO_WRITER if never written.
    */
   uint32_t last_writer_ip[32];
   /* Bytes whose current contents are a whole-register copy of r0 (the
    * header idiom "mov(8) mN, g0"); overwriting those bytes is exempt from
    * MRF_CLOBBER (design 5.2).  Cleared per byte by any other write.
    */
   uint32_t r0copy_bytes;
   /* SFID and IP of the last SEND that consumed this register;
    * G4_MRF_NO_WRITER / 0 if none.
    */
   uint32_t last_send_ip;
   uint8_t last_send_sfid;
};

/* The accumulator: acc0 and acc1 (acc1 = second half of a compressed
 * instruction, design 3.7), up to 16 channels each (16 for word types,
 * 8 for dword and float types).  The value of a channel is kept in the
 * form of the last write (PRM V4 11.3.4.5: D/UD 64 bit, W/UW 33 bit,
 * F extended): is_float selects f, else i.  P1 defines the extended float
 * as double.
 */
struct g4_acc {
   int64_t i[2][16];
   double f[2][16];
   uint16_t is_float[2];       /* per channel */
   uint16_t def[2];            /* channel written since dispatch */
   uint16_t written_disabled[2]; /* last write happened with the channel disabled */
};

/* ------------------------------------------------------------------------
 * Decoded kernels
 * ------------------------------------------------------------------------ */

/* One operand of a pre-decoded instruction.  Filled by g4_kernel_decode()
 * through the elk_inst_* accessors with the g4x devinfo, never through own
 * bit masks (design 3.2).  Units are what the interpreter needs, not the
 * encoded values.
 */
struct g4_operand {
   enum elk_reg_file file;     /* ARF, FIXED_GRF, MRF, IMM (hardware values 0-3) */
   enum elk_reg_type type;     /* elk_inst_{dst,src0,src1}_type() */
   /* Register number as encoded: GRF 0-127, MRF 0-15 (COMPR4 bit removed,
    * see compr4), ARF the full byte (ELK_ARF_* | number, e.g.
    * ELK_ARF_ACCUMULATOR | 1 = acc1, ELK_ARF_MASK = mask0).
    */
   uint8_t nr;
   /* Byte offset in the register.  Align1: the encoded subregister number
    * (bytes, design 3.3).  Align16: the encoded bit times 16.
    */
   uint8_t subnr;
   /* Indirect (address mode 1): register = a0.<ia_subnr> + ia_imm, in
    * bytes; nr/subnr unused.
    */
   bool indirect;
   uint8_t ia_subnr;           /* a0 subregister (UW units) */
   int16_t ia_imm;             /* sign-extended 10-bit AddrImm, bytes */
   /* Align1 regions in elements: vstride 0,1,2,4,8,16,32; width 1,2,4,8,16;
    * hstride 0,1,2,4.  vstride_1d: VertStride encoding 0xF (VxH indirect).
    * Destination: hstride only.
    */
   uint8_t vstride, width, hstride;
   bool vstride_1d;
   /* Align16: source swizzle (component index per x, y, z, w) and
    * destination writemask (bit 0 = x).
    */
   uint8_t swizzle[4];
   uint8_t writemask;
   bool negate, abs;           /* source modifiers */
   /* Immediate (file IMM): DW3 as encoded (elk_inst_imm_ud); V/VF are
    * expanded by the region code, not here.
    */
   uint32_t imm;
   /* MRF destination with ELK_MRF_COMPR4 (bit 7 of the register number). */
   bool compr4;
};

/* One instruction, pre-decoded once per kernel. */
struct g4_insn {
   enum elk_opcode opcode;     /* elk_inst_opcode(): IR value, not hardware */
   uint8_t hw_opcode;          /* bits 6:0 */
   uint8_t exec_size;          /* channels: 1, 2, 4, 8, 16 */
   uint8_t access_mode;        /* ELK_ALIGN_1 / ELK_ALIGN_16 */
   uint8_t compression;        /* enum elk_compression: NONE, 2NDHALF, COMPRESSED */
   uint8_t pred_ctrl;          /* enum elk_predicate, interpreted per access mode */
   uint8_t cmod;               /* enum elk_conditional_mod; base_mrf for SEND */
   uint8_t flag_subreg;        /* 0 = f0.0, 1 = f0.1 (bit 89) */
   uint8_t thread_ctrl;        /* ELK_THREAD_* */
   uint8_t dep_ctrl;           /* ELK_DEPENDENCY_* (bits 11:10) */
   bool pred_inv, saturate;
   bool nomask;                /* MaskCtrl = NoMask */
   /* MaskCtrlEx (bit 28, G45 only).  [MaskCtrlEx, MaskCtrl] = 1x is
    * reserved (PRM V4 13.2.2): the interpreter stops with
    * G4_ERR_UNIMPLEMENTED.
    */
   bool mask_ctrl_ex;
   bool debug_ctrl;
   uint8_t num_srcs;           /* from elk_opcode_desc()->nsrc */
   struct g4_operand dst, src[2];
   /* Flow control (if, iff, else, endif, do, while, break, cont, halt,
    * jmpi): elk_inst_gfx4_jump_count() (16-byte units) and
    * elk_inst_gfx4_pop_count().
    */
   int16_t jump_count;
   uint8_t pop_count;
   /* SEND: elk_inst_send_desc() (24 bits: function control 15:0, rlen
    * 19:16, mlen 23:20), elk_inst_sfid(), elk_inst_mlen(), elk_inst_rlen(),
    * elk_inst_base_mrf(), elk_inst_eot().
    */
   uint32_t send_desc;
   uint8_t sfid, mlen, rlen, send_mrf;
   bool eot;
   uint32_t ip;                /* byte offset of the instruction */
   uint8_t length;             /* 8 (compacted) or 16 */
   elk_inst raw;               /* uncompacted, for the disassembler */
};

/* A decoded program buffer.  One per uploaded kernel; an FS buffer that
 * holds a SIMD8 and a SIMD16 program is decoded once and entered at
 * different IPs (prog_offset_16).
 */
struct g4_kernel {
   const struct intel_device_info *devinfo;
   const struct elk_isa_info *isa;
   enum g4_stage stage;
   const uint8_t *code;        /* not owned; must outlive the kernel */
   uint32_t size;              /* bytes */
   /* ip_to_index[ip / 8]: index into insns of the instruction starting at
    * ip, or -1 if ip is not an instruction boundary.  size / 8 entries.
    */
   int32_t *ip_to_index;
   struct g4_insn *insns;
   unsigned num_insns;
   /* GRF registers the unit state grants (16 x blocks); GRF_RANGE checks
    * against it.  0 = unknown, 128 assumed.
    */
   unsigned grf_count;
};

/* P1, g4sim_decode.c.
 *
 * Decodes code[0, size) into k: walks from offset 0, uncompacting every
 * instruction with CmptCtrl (bit 29) through elk_uncompact_instruction(),
 * until size.  Trailing bytes smaller than one instruction are ignored.
 * An instruction whose hardware opcode is unknown to the isa is decoded
 * with opcode ELK_OPCODE_ILLEGAL (executing it reports NO_EOT; decoding
 * still succeeds).  An uncompacted instruction at an offset that is not a
 * multiple of 16 is G4_ERR_INVALID.  devinfo and isa must outlive k; code
 * is not copied.  On success k->grf_count is 0.  Allocates with malloc;
 * free with g4_kernel_finish().
 */
enum g4_status g4_kernel_decode(struct g4_kernel *k,
                                const struct intel_device_info *devinfo,
                                const struct elk_isa_info *isa,
                                enum g4_stage stage,
                                const void *code, uint32_t size);
void g4_kernel_finish(struct g4_kernel *k);
/* The instruction starting at ip, or NULL if ip is not a boundary inside
 * the kernel.
 */
const struct g4_insn *g4_kernel_insn_at(const struct g4_kernel *k,
                                        uint32_t ip);

/* P0, g4sim_util.c: devinfo for G4SIM_PCI_ID
 * (intel_get_device_info_from_pci_id) and elk_init_isa_info() on it.
 * G4_ERR_INVALID if Mesa does not know the id.
 */
enum g4_status g4_devinfo_init_g4x(struct intel_device_info *devinfo,
                                   struct elk_isa_info *isa);

/* ------------------------------------------------------------------------
 * Threads, messages, environment
 * ------------------------------------------------------------------------ */

struct g4_thread;
struct g4_env;

/* One SEND as the shared function sees it (built by P1 in g4sim_exec.c
 * after the implied move).  The shared function reads payload, writes up
 * to rlen registers into response (with response_def bits) and returns.
 */
struct g4_msg {
   unsigned sfid;              /* enum elk_message_target */
   unsigned mlen, rlen;
   uint32_t desc;              /* g4_insn.send_desc */
   bool eot;
   uint32_t ip;                /* of the SEND */
   unsigned base_mrf;          /* m(n) */
   unsigned dst_nr;            /* response destination GRF (or null: rlen 0) */
   unsigned exec_size;         /* of the SEND instruction: 8 or 16 */
   /* EMask of the SEND (16 bits; for a dword-typed destination only the
    * low 8 bits travel, PRM V4 14.2.44 - P1 applies that before the call).
    */
   uint16_t emask;
   bool fp_alt;                /* cr0.0 bit 0, forwarded on the sideband */
   /* A snapshot of m(n)..m(n+mlen-1) and their shadow bits, taken after the
    * implied move.  payload[i] is m(n+i).
    */
   const g4_reg *payload;
   const uint32_t *payload_def;    /* byte masks, mlen entries */
   const uint32_t *payload_poison; /* byte masks, mlen entries */
   /* Filled by the shared function: rlen registers, written back by P1 to
    * GRF dst_nr.. with the def/poison masks given (a byte whose def bit is
    * clear is left untouched in the GRF).
    */
   g4_reg response[16];
   uint32_t response_def[16];
   uint32_t response_poison[16];
};

/* A shared function: G4_OK, G4_ERR_UNIMPLEMENTED (message outside the
 * model, report made), or another error.  NULL in the table = every
 * message to that SFID is G4_ERR_UNIMPLEMENTED.
 */
typedef enum g4_status (*g4_sfid_fn)(struct g4_thread *t, struct g4_msg *m);

/* One checker event, as handed to the report sink. */
struct g4_report_event {
   enum g4_check id;
   enum g4_severity severity;
   enum g4_stage stage;
   uint32_t ip;                /* UINT32_MAX: not tied to an instruction */
   int thread;                 /* g4_thread.index, -1 for static (lint) reports */
   int channel;                /* -1 if not channel-specific */
   char detail[256];           /* formatted message, NUL-terminated */
};

/* Allow-list entry: an event with this id (and this ip, unless ip is
 * UINT32_MAX) is counted as allowed and not passed to the sink.
 */
struct g4_allow {
   enum g4_check id;
   uint32_t ip;
};

#define G4_MAX_ALLOW 32
#define G4_DEFAULT_STEP_LIMIT 1000000u

struct g4_env {
   struct g4_quirks quirks;
   struct {
      g4_sfid_fn math;         /* ELK_SFID_MATH */
      g4_sfid_fn sampler;      /* ELK_SFID_SAMPLER (tier 2) */
      g4_sfid_fn dp_read;      /* ELK_SFID_DATAPORT_READ */
      g4_sfid_fn dp_write;     /* ELK_SFID_DATAPORT_WRITE */
      g4_sfid_fn urb;          /* ELK_SFID_URB */
   } sfid;
   /* Report sink; called by g4_report() for every event that is not
    * allow-listed.  NULL: events are only counted.
    */
   void (*report)(struct g4_env *env, const struct g4_report_event *ev);
   struct g4_allow allow[G4_MAX_ALLOW];
   unsigned num_allow;
   /* Counters maintained by g4_report(). */
   unsigned count[G4_CHECK_COUNT];     /* reported (not allowed) */
   unsigned allowed[G4_CHECK_COUNT];   /* matched an allow entry */
   /* Stop the thread at the first ERROR-severity event as well (FATAL ones
    * always stop).
    */
   bool stop_on_error;
   uint64_t step_limit;        /* per thread; G4_DEFAULT_STEP_LIMIT */
   uint64_t seed;              /* noise and math_fuzz seed */
   FILE *trace;                /* per-instruction trace, NULL = off */
   void *user;                 /* replay context: surfaces, targets, URB */
};

/* P1, g4sim_exec.c.  Zeroes *env, applies the registry defaults
 * (g4_quirks_set_defaults), sets step_limit = G4_DEFAULT_STEP_LIMIT, the
 * math entry to g4_sf_math, dp_write to g4_sf_dp_write, dp_read to
 * g4_sf_dp_read, urb to g4_sf_urb, sampler to NULL, report to NULL.
 */
void g4_env_init(struct g4_env *env);

/* Thread state (design 7.1).  Large (about 20 KiB): allocate it, do not
 * put many on the stack.
 */
struct g4_thread {
   g4_reg grf[G4_NUM_GRF], mrf[G4_NUM_MRF];
   /* Shadows, one bit per byte: written since dispatch / poisoned. */
   uint32_t grf_def[G4_NUM_GRF], mrf_def[G4_NUM_MRF];
   uint32_t grf_poison[G4_NUM_GRF], mrf_poison[G4_NUM_MRF];
   /* CMP_HIGH_BITS taint, one bit per byte: set on every byte of the
    * destination channels a cmp/cmpn wrote, cleared by any other write.
    * Reading a tainted byte reports CMP_HIGH_BITS unless the reader is
    * "and" with an immediate 1, cmp/cmpn, or a raw move (same type, no
    * modifier, no saturate), which carries the taint to its destination.
    */
   uint32_t grf_cmp_taint[G4_NUM_GRF];
   struct g4_mrf_track mrf_track[G4_NUM_MRF];
   struct g4_acc acc;
   uint16_t a0[8];
   uint16_t a0_def;            /* per subregister */
   uint16_t f0[2];             /* f0.0, f0.1 */
   uint16_t f0_def[2];         /* per channel */
   /* mask0 and sr0.1 (design 3.1).  DMask is the dispatch mask (initial
    * AMask), read-only through sr0.1[15:0].
    */
   uint16_t dmask, amask, imask, lmask, cmask;
   /* ms0: 16 per-channel 4-bit counters per stack (values 0-15 in the low
    * nibble); msd0: 4-bit depths.  Zero at dispatch unless the replay
    * applies quirk maskstack_persist.
    */
   uint8_t istack[16], lstack[16];
   uint8_t imsd, lmsd;
   /* cr0.0-cr0.3 and sr0.0-sr0.3.  cr0.0 bit 0 FP mode (1 = ALT), bit 1
    * accumulator disable, bit 2 single program flow (design 3.1).
    */
   uint32_t cr0[4], sr0[4];
   uint32_t ip;                /* byte offset of the next instruction */
   bool halted;                /* a halt cleared AMask (AMASK_AT_EOT) */
   bool ended;                 /* EOT executed */
   uint64_t steps, step_limit;
   int index;                  /* thread number in the replay, for reports */
   unsigned dispatch_width;    /* FS: 8 or 16; VS: 8 (SIMD4x2); others 8 */
   enum g4_stage stage;
   const struct g4_kernel *kernel;
   struct g4_env *env;
};

/* P1, g4sim_exec.c.  Resets *t for a new dispatch: everything zero and
 * undefined (no def bits), mrf_track entries to G4_MRF_NO_WRITER,
 * IMask = LMask = CMask = 0xffff, AMask = DMask = dmask, sr0.1 = dmask,
 * cr0.0 from fp_alt and spf, ip = entry_ip, step_limit = env->step_limit,
 * stage = k->stage.  The payload builders (P5) then fill registers and set
 * their def bits.
 */
void g4_thread_init(struct g4_thread *t, const struct g4_kernel *k,
                    struct g4_env *env, uint32_t entry_ip, uint16_t dmask,
                    bool fp_alt, bool spf);

/* P1, g4sim_exec.c.  Runs t until EOT (G4_OK), the step budget
 * (G4_ERR_HANG, HANG reported), the IP leaving the kernel or illegal
 * (G4_ERR_NO_EOT, NO_EOT reported), an instruction or message outside the
 * model (G4_ERR_UNIMPLEMENTED), or a stopping checker (G4_ERR_CHECK).  At
 * EOT calls g4_chk_eot() before returning.  Each executed instruction
 * counts one step; with env->trace set, prints the disassembly and the
 * registers it changed.
 */
enum g4_status g4_thread_run(struct g4_thread *t);

/* P1, g4sim_exec.c.  elk_disassemble_inst() of insn index i to out,
 * without a trailing newline; returns the number of characters written
 * or a negative value on error.
 */
int g4_disasm_insn(FILE *out, const struct g4_kernel *k, unsigned i);

/* ------------------------------------------------------------------------
 * Reports (P2, g4sim_check.c)
 * ------------------------------------------------------------------------ */

/* Records one checker event.  t may be NULL (static reports: pass k for
 * the stage; both NULL is allowed for non-kernel events); ip is the IP of
 * the instruction concerned or UINT32_MAX; channel -1 if not
 * channel-specific.  The event is matched against env->allow first
 * (counted in env->allowed, not passed on), else counted in env->count and
 * passed to env->report.  Returns true if the thread must stop: severity
 * FATAL, or ERROR with env->stop_on_error.  An allowed event never stops.
 */
bool g4_report(struct g4_env *env, enum g4_check id,
               const struct g4_thread *t, const struct g4_kernel *k,
               uint32_t ip, int channel, const char *fmt, ...)
   PRINTFLIKE(7, 8);

/* Adds "ID[@ip=0xNN]" (the allow: syntax of tests/README.md) to
 * env->allow.  G4_ERR_INVALID on a bad name or a full list.
 */
enum g4_status g4_allow_parse(struct g4_env *env, const char *spec);

/* A report sink that prints one line per event to stderr:
 * "g4sim: <ID> <stage> ip=0x<hex> thread=<n> ch=<n>: <detail>" (ip,
 * thread and ch omitted when not set).
 */
void g4_report_to_stderr(struct g4_env *env,
                         const struct g4_report_event *ev);

/* ------------------------------------------------------------------------
 * Shared functions (tier 1)
 * ------------------------------------------------------------------------ */

/* P2, g4sim_sf_math.c.  Extended math (SFID 1, design 3.8): descriptor
 * fields through elk_inst_math_msg_* semantics (function 3:0, signed 4,
 * precision 5, saturate 6, data type 7 = scalar), operand 0 = payload[0],
 * operand 1 = payload[1] (pow, int div), only the low 8 EMask bits, scalar
 * grouping per quirk math_scalar_group, MATH_SCALAR_NONUNIFORM, special
 * values per IEEE/ALT mode (m->fp_alt), math_fuzz.  rlen 1 or 2 (int div
 * quotient+remainder, sincos).
 */
enum g4_status g4_sf_math(struct g4_thread *t, struct g4_msg *m);

/* P5, g4sim_sf_dp.c.  Data port write (SFID 5): render-target write into
 * the replay's targets (env->user), OWord block / dual block write to
 * scratch.  Tier 1.
 */
enum g4_status g4_sf_dp_write(struct g4_thread *t, struct g4_msg *m);
/* P5 (scratch reads, tier 1) / P7 (buffer reads, tier 2), g4sim_sf_dp.c.
 * Data port read (SFID 4).
 */
enum g4_status g4_sf_dp_read(struct g4_thread *t, struct g4_msg *m);
/* P5, g4sim_sf_urb.c.  URB write (SFID 6): none/interleave/transpose
 * swizzle, allocate (tier 3a), complete/used tracking for URB_PROTOCOL.
 */
enum g4_status g4_sf_urb(struct g4_thread *t, struct g4_msg *m);

/* ------------------------------------------------------------------------
 * Static checks (P2, g4sim_lint.c)
 * ------------------------------------------------------------------------ */

struct g4_lint_options {
   /* Run elk_validate_instructions() over the whole buffer (ELK_VALIDATE). */
   bool elk_validate;
   /* Compare the independent depth scan with a re-implementation of the
    * driver's mask_stack_overflow() (DRIVER_SCAN_MISMATCH).
    */
   bool driver_scan;
   /* Entry points to scan from (FS: 0 and prog_offset_16); 0 entries =
    * offset 0 only.
    */
   uint32_t entry[2];
   unsigned num_entries;
};

/* Tier 0 over a decoded kernel: ELK_VALIDATE, MASKSTACK_WRAP by nesting
 * (if/iff: 1 level, do: 2 levels; more than 16 levels), SEND_DESC,
 * SEND_EOT_DST, MRF_WRAP, COMPR_RULE, F01_USED, MUL_DD_DST, NO_EOT (no
 * reachable EOT send), and a straight-line MRF_CLOBBER/MRF_UNINIT scan
 * within basic blocks.  Reports through g4_report(env, ..., NULL, k, ...).
 * Returns G4_OK when the scan completed (whether or not anything was
 * reported); the number of events is in env->count.
 */
enum g4_status g4_lint_kernel(const struct g4_kernel *k, struct g4_env *env,
                              const struct g4_lint_options *opt);

/* The independent depth scan alone: deepest if nesting and loop nesting
 * reachable from entry, following the jump counts (not a linear opcode
 * count like the driver's).
 */
enum g4_status g4_lint_depth_scan(const struct g4_kernel *k, uint32_t entry,
                                  unsigned *max_if_depth,
                                  unsigned *max_loop_depth);

#ifdef __cplusplus
}
#endif

#endif /* G4SIM_H */

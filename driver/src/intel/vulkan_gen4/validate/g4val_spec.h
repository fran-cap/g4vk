/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  Used by every package.
 *
 * Access to Mesa's genxml tables for Gen4.5 (intel_spec: gen45.xml merged
 * over gen40.xml), the command whitelist, the hand-coded MI commands that
 * Gen4 genxml lacks, and field handles resolved once at load
 * (docs/design/batch-validator.md section 2.2).
 *
 * The validator unpacks through these tables; the driver and the tests pack
 * with genX_pack.h.  The two are independent implementations of the same
 * layout, which is deliberate.
 */

#ifndef G4VAL_SPEC_H
#define G4VAL_SPEC_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

struct intel_spec;
struct intel_group;

/* --- hand-coded MI commands (G45 PRM V1b s.1.4/1.5; genX_cmd_buffer.c) -- */

/* Command Type (31:29) 0 is MI; MI Command Opcode is 28:23. */
#define G4VAL_CMD_TYPE(h)        (((h) >> 29) & 0x7u)
#define G4VAL_MI_OPCODE(h)       (((h) >> 23) & 0x3fu)

/* MI_NOOP: MI opcode 0, one dword.  Bits 21:0 may carry an identification
 * number (bit 22 enables writing it); any such header is an MI_NOOP.
 */
#define G4VAL_MI_OPCODE_NOOP     0x00u
/* MI_BATCH_BUFFER_END: MI opcode 0Ah, one dword. */
#define G4VAL_MI_OPCODE_BBE      0x0Au
#define G4VAL_MI_BBE             (0x0Au << 23)
/* MI_BATCH_BUFFER_START: MI opcode 31h, two dwords (DWord Length 0 with a
 * bias of 2), bit 7 Memory Space Select (1 = GTT), bit 8 Buffer Security
 * Indicator (1 = non-secure), DW1 31:6 the 64-byte aligned address.
 */
#define G4VAL_MI_OPCODE_BBS      0x31u
#define G4VAL_MI_BBS_GTT         (1u << 7)
#define G4VAL_MI_BBS_NON_SECURE  (1u << 8)
#define G4VAL_MI_BBS_LENGTH_MASK 0x3fu   /* bits 5:0; bit 7 is the GTT bit */
#define G4VAL_MI_BBS_ADDR_MASK   0xffffffc0u
/* The header g4vk writes (genX_cmd_buffer.c G4VK_MI_BATCH_BUFFER_START). */
#define G4VAL_MI_BBS             ((0x31u << 23) | G4VAL_MI_BBS_NON_SECURE | \
                                  G4VAL_MI_BBS_GTT)

/* --- command whitelist ----------------------------------------------------
 *
 * Everything g4vk emits (grep of g4vk_emit( and emit_dwords( in the driver
 * at the P0 commit), in genxml naming.  A command the driver starts to emit
 * needs one line here; the walker reports C-01 for anything else.
 *
 *    X(ident, "genxml name")
 */
#define G4VAL_CMD_LIST(X)                                                     \
   X(MI_FLUSH,                          "MI_FLUSH")                           \
   X(PIPELINE_SELECT,                   "PIPELINE_SELECT")                    \
   X(PIPE_CONTROL,                      "PIPE_CONTROL")                       \
   X(STATE_SIP,                         "STATE_SIP")                          \
   X(STATE_BASE_ADDRESS,                "STATE_BASE_ADDRESS")                 \
   X(URB_FENCE,                         "URB_FENCE")                          \
   X(CS_URB_STATE,                      "CS_URB_STATE")                       \
   X(CONSTANT_BUFFER,                   "CONSTANT_BUFFER")                    \
   X(3DSTATE_AA_LINE_PARAMETERS,        "3DSTATE_AA_LINE_PARAMETERS")         \
   X(3DSTATE_POLY_STIPPLE_OFFSET,       "3DSTATE_POLY_STIPPLE_OFFSET")        \
   X(3DSTATE_VF_STATISTICS,             "3DSTATE_VF_STATISTICS")              \
   X(3DSTATE_PIPELINED_POINTERS,        "3DSTATE_PIPELINED_POINTERS")         \
   X(3DSTATE_BINDING_TABLE_POINTERS,    "3DSTATE_BINDING_TABLE_POINTERS")     \
   X(3DSTATE_CONSTANT_COLOR,            "3DSTATE_CONSTANT_COLOR")             \
   X(3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP, "3DSTATE_GLOBAL_DEPTH_OFFSET_CLAMP")  \
   X(3DSTATE_DEPTH_BUFFER,              "3DSTATE_DEPTH_BUFFER")               \
   X(3DSTATE_DRAWING_RECTANGLE,         "3DSTATE_DRAWING_RECTANGLE")          \
   X(3DSTATE_VERTEX_ELEMENTS,           "3DSTATE_VERTEX_ELEMENTS")            \
   X(3DSTATE_VERTEX_BUFFERS,            "3DSTATE_VERTEX_BUFFERS")             \
   X(3DSTATE_INDEX_BUFFER,              "3DSTATE_INDEX_BUFFER")               \
   X(3DPRIMITIVE,                       "3DPRIMITIVE")                        \
   X(XY_SRC_COPY_BLT,                   "XY_SRC_COPY_BLT")                    \
   X(XY_COLOR_BLT,                      "XY_COLOR_BLT")

/* Indirect-state structures the resolver and the rules read. */
#define G4VAL_STRUCT_LIST(X)                                                  \
   X(VS_STATE,                   "VS_STATE")                                  \
   X(GS_STATE,                   "GS_STATE")                                  \
   X(CLIP_STATE,                 "CLIP_STATE")                                \
   X(SF_STATE,                   "SF_STATE")                                  \
   X(WM_STATE,                   "WM_STATE")                                  \
   X(COLOR_CALC_STATE,           "COLOR_CALC_STATE")                          \
   X(SF_VIEWPORT,                "SF_VIEWPORT")                               \
   X(SCISSOR_RECT,               "SCISSOR_RECT")                              \
   X(CLIP_VIEWPORT,              "CLIP_VIEWPORT")                             \
   X(CC_VIEWPORT,                "CC_VIEWPORT")                               \
   X(RENDER_SURFACE_STATE,       "RENDER_SURFACE_STATE")                      \
   X(SAMPLER_STATE,              "SAMPLER_STATE")                             \
   X(SAMPLER_BORDER_COLOR_STATE, "SAMPLER_BORDER_COLOR_STATE")                \
   X(VERTEX_BUFFER_STATE,        "VERTEX_BUFFER_STATE")                       \
   X(VERTEX_ELEMENT_STATE,       "VERTEX_ELEMENT_STATE")

/* Commands: the three hand-coded MI commands, then the whitelist. */
enum g4val_cmd {
   G4VAL_CMD_UNKNOWN = 0,     /* not in genxml, or not whitelisted */
   G4VAL_CMD_MI_NOOP,
   G4VAL_CMD_MI_BATCH_BUFFER_END,
   G4VAL_CMD_MI_BATCH_BUFFER_START,
#define G4VAL_X(id, name) G4VAL_CMD_##id,
   G4VAL_CMD_LIST(G4VAL_X)
#undef G4VAL_X
   G4VAL_CMD_COUNT,
};

/* First and last whitelisted genxml command. */
#define G4VAL_CMD_FIRST_GENXML G4VAL_CMD_MI_FLUSH
#define G4VAL_CMD_IS_GENXML(c) ((c) >= G4VAL_CMD_FIRST_GENXML && (c) < G4VAL_CMD_COUNT)

enum g4val_struct {
#define G4VAL_X(id, name) G4VAL_STRUCT_##id,
   G4VAL_STRUCT_LIST(G4VAL_X)
#undef G4VAL_X
   G4VAL_STRUCT_COUNT,
};

/* A field group is a command or a struct; field handles name their group
 * with one of these (commands first, then structs).
 */
enum g4val_group {
#define G4VAL_X(id, name) G4VAL_GROUP_##id,
   G4VAL_CMD_LIST(G4VAL_X)
   G4VAL_STRUCT_LIST(G4VAL_X)
#undef G4VAL_X
   G4VAL_GROUP_COUNT,
};

/* Field handle ids (g4val_fields.def). */
enum g4val_field_id {
#define G4VAL_FIELD(group, ident, name) G4VAL_F_##group##_##ident,
#include "g4val_fields.def"
#undef G4VAL_FIELD
   G4VAL_FIELD_COUNT,
};

/* Field type (mirrors intel_type kinds). */
enum g4val_field_type {
   G4VAL_TYPE_UNKNOWN = 0,
   G4VAL_TYPE_INT,
   G4VAL_TYPE_UINT,
   G4VAL_TYPE_BOOL,
   G4VAL_TYPE_FLOAT,
   G4VAL_TYPE_ADDRESS,   /* masked in place: g4val_get_addr() */
   G4VAL_TYPE_OFFSET,    /* masked in place, base-relative */
   G4VAL_TYPE_STRUCT,
   G4VAL_TYPE_UFIXED,
   G4VAL_TYPE_SFIXED,
   G4VAL_TYPE_MBO,
   G4VAL_TYPE_MBZ,
   G4VAL_TYPE_ENUM,
};

/* A resolved field: bits lo..hi of the little-endian bit string that
 * starts at dword @dword of the command or struct.  hi may exceed 31 for
 * fields that span two dwords (64-bit immediates, SCISSOR_RECT in
 * SF_VIEWPORT); width = hi - lo + 1 <= 64.
 */
struct g4val_field {
   uint16_t dword;
   uint8_t lo, hi;
   uint8_t type;             /* enum g4val_field_type */
   uint8_t group;            /* enum g4val_group */
   const char *name;         /* genxml name */
};

static inline uint64_t
g4val_get(const uint32_t *dw, const struct g4val_field *f)
{
   const uint32_t width = (uint32_t)f->hi - f->lo + 1;
   uint64_t v = dw[f->dword];
   if (f->hi > 31)
      v |= (uint64_t)dw[f->dword + 1] << 32;
   v >>= f->lo;
   return width >= 64 ? v : v & ((UINT64_C(1) << width) - 1);
}

/* Signed field (type INT / SFIXED raw bits): sign-extended. */
static inline int64_t
g4val_get_signed(const uint32_t *dw, const struct g4val_field *f)
{
   const uint32_t width = (uint32_t)f->hi - f->lo + 1;
   const uint64_t v = g4val_get(dw, f);
   if (width >= 64)
      return (int64_t)v;
   const uint64_t sign = UINT64_C(1) << (width - 1);
   return (int64_t)((v ^ sign) - sign);
}

static inline bool
g4val_get_bool(const uint32_t *dw, const struct g4val_field *f)
{
   return g4val_get(dw, f) != 0;
}

/* FLOAT fields: the 32-bit IEEE value. */
static inline float
g4val_get_float(const uint32_t *dw, const struct g4val_field *f)
{
   const uint32_t u = (uint32_t)g4val_get(dw, f);
   float x;
   memcpy(&x, &u, sizeof(x));
   return x;
}

/* ADDRESS / OFFSET fields: the bits of the field in place (not shifted),
 * i.e. the graphics address or offset they encode.
 */
static inline uint64_t
g4val_get_addr(const uint32_t *dw, const struct g4val_field *f)
{
   return g4val_get(dw, f) << f->lo;
}

/* Writes @v into the field (test mutations). */
static inline void
g4val_set(uint32_t *dw, const struct g4val_field *f, uint64_t v)
{
   const uint32_t width = (uint32_t)f->hi - f->lo + 1;
   const uint64_t mask = width >= 64 ? ~UINT64_C(0) : (UINT64_C(1) << width) - 1;
   uint64_t cur = dw[f->dword];
   if (f->hi > 31)
      cur |= (uint64_t)dw[f->dword + 1] << 32;
   cur = (cur & ~(mask << f->lo)) | ((v & mask) << f->lo);
   dw[f->dword] = (uint32_t)cur;
   if (f->hi > 31)
      dw[f->dword + 1] = (uint32_t)(cur >> 32);
}

/* Pointer dwords of a group: every ADDRESS field (dword and bit mask),
 * used by the resolver (K-04) and the canonicaliser (masking, section 4.2).
 */
#define G4VAL_MAX_PTRS 8
struct g4val_ptr_list {
   uint32_t count;
   struct {
      uint16_t dword;
      uint32_t mask;          /* bits of the address in that dword */
      const char *name;
   } ptr[G4VAL_MAX_PTRS];
};

/* Decoded header (g4val_spec_decode). */
struct g4val_decoded {
   enum g4val_cmd cmd;              /* UNKNOWN if not decodable/whitelisted */
   const struct intel_group *group; /* genxml group, NULL for MI_NOOP/BBE/BBS
                                     * and unknown headers */
   const char *name;                /* genxml or hand-coded name, or NULL */
   uint32_t length;                 /* dwords per the header (genxml length
                                     * or the DWord Length field + bias); 0
                                     * when unknown */
   uint32_t expected_length;        /* fixed genxml length, 0 if variable */
   bool whitelisted;
};

struct g4val_spec {
   uint32_t pci_id;
   uint32_t verx10;                 /* 45 */
   struct intel_spec *spec;         /* owned */
   const struct intel_group *cmd_group[G4VAL_CMD_COUNT];
   const struct intel_group *struct_group[G4VAL_STRUCT_COUNT];
   uint32_t struct_length[G4VAL_STRUCT_COUNT];    /* dwords */
   struct g4val_ptr_list cmd_ptrs[G4VAL_CMD_COUNT];
   struct g4val_ptr_list struct_ptrs[G4VAL_STRUCT_COUNT];
   struct g4val_field field[G4VAL_FIELD_COUNT];
};

/* Loads the tables for @pci_id (0: 0x2a42, GM45) and resolves every
 * command, struct and field handle.  NULL on failure, with the first
 * missing name in @err.
 */
struct g4val_spec *g4val_spec_load(uint32_t pci_id, char *err, size_t err_size);
void g4val_spec_destroy(struct g4val_spec *spec);

/* Handle accessor; F() inside rule files. */
#define G4VAL_F(spec, group, ident) (&(spec)->field[G4VAL_F_##group##_##ident])

const char *g4val_cmd_name(enum g4val_cmd cmd);
const char *g4val_struct_name(enum g4val_struct s);
const char *g4val_group_name(enum g4val_group g);

/* Decodes the command header at @p with @avail dwords readable from @p.
 * Hand-coded MI commands first, then genxml (render engine).  Returns
 * out->cmd.  A genxml command that is not whitelisted gets cmd UNKNOWN
 * with group and name set.
 */
enum g4val_cmd g4val_spec_decode(const struct g4val_spec *spec,
                                 const uint32_t *p, uint32_t avail,
                                 struct g4val_decoded *out);

/* Self-test: every handle resolved, inside its group's length, width <= 64,
 * types plausible, whitelist commands decodable from their own default
 * header.  Prints one line per failure to @log (may be NULL) and returns
 * the number of failures.
 */
int g4val_spec_selftest(const struct g4val_spec *spec, FILE *log);

#ifdef __cplusplus
}
#endif

#endif /* G4VAL_SPEC_H */

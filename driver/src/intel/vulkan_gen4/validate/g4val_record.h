/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P5 (records and differential mode).  Layout fixed by P0 as the
 * contract; P5 may add components and event types at the end of the enums
 * and bumps G4VAL_RECORD_VERSION on any change.
 *
 * Canonical, address-free record of the resolved state of every draw, BLT
 * and post-sync PIPE_CONTROL (docs/design/batch-validator.md sections
 * 4.2-4.4), and the .g4rec file.
 *
 * File (.g4rec), little endian, the same chunk framing as .g4x
 * (g4val_capture.h: { u32 tag, u32 flags, u64 length } + payload padded to
 * 8 bytes; unknown tags skipped):
 *
 *    header  16 bytes  "G4REC1\0\0", u32 version, u32 flags (0)
 *    HEAD    u32 pci_id, u32 reserved, u64 seed, u32 debug_len, debug
 *            string (the G4VK_DEBUG value of the run, not NUL-terminated)
 *    BLOB    u64 hash, u32 kind (enum g4val_rec_blob), u32 codec (0 raw,
 *            1 zstd), u32 raw_len, u32 stored_len, bytes.  Each distinct
 *            blob once, before the first event that references it.
 *    NAME    u32 name, u32 tiling, u32 stride, u32 reserved, u64 size:
 *            definition of an alpha-renamed data object, before first use.
 *    SITE    u32 index, u32 line, u32 file_len, u32 func_len, strings.
 *    EXEC    struct g4val_rec_exec
 *    EVNT    struct g4val_rec_event_hdr, then comp_count x
 *            struct g4val_rec_comp
 *    END_    closes an EXEC
 *
 * Hashes are XXH64 (util/xxhash.h, seed 0) of the canonical bytes: struct
 * dwords with every genxml ADDRESS field zeroed (g4val_ptr_list), followed
 * by the child hashes in a fixed order.
 */

#ifndef G4VAL_RECORD_H
#define G4VAL_RECORD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define G4VAL_RECORD_MAGIC    "G4REC1"     /* 8 bytes with NUL padding */
#define G4VAL_RECORD_VERSION  1
#define G4VAL_RECORD_EXT      ".g4rec"

/* Kind of a blob (BLOB chunk). */
enum g4val_rec_blob {
   G4VAL_BLOB_UNIT = 1,          /* masked unit state + child hashes */
   G4VAL_BLOB_KERNEL,            /* kernel bytes of the extent */
   G4VAL_BLOB_SAMPLER,           /* masked SAMPLER_STATE + border hash */
   G4VAL_BLOB_BORDER,            /* 12 dwords */
   G4VAL_BLOB_VIEWPORT,          /* SF (with scissor), CLIP or CC viewport */
   G4VAL_BLOB_SURFACE,           /* masked SURFACE_STATE */
   G4VAL_BLOB_CURBE,             /* CURBE bytes */
   G4VAL_BLOB_DATA,              /* stream-object extent (VB data etc.) */
   G4VAL_BLOB_DWORDS,            /* raw command dwords (prim, VE, rect, ...) */
};

/* Record event types. */
enum g4val_rec_event_type {
   G4VAL_REC_DRAW = 1,
   G4VAL_REC_BLT,
   G4VAL_REC_POSTSYNC,
   G4VAL_REC_FLUSHGAP,           /* flushes between two events: three
                                  * booleans, compared as information only */
};

/* Components of an event, in this order within a DRAW (relevance
 * predicates leave components out; section 4.2).  `sub` numbers repeated
 * components (sampler i, binding-table entry i, VB index i).
 */
enum g4val_rec_component {
   G4VAL_RC_PRIM = 1,            /* 6 dwords after host patching, or
                                  * SKIPPED (kind ABSENT) */
   G4VAL_RC_SELECT,
   G4VAL_RC_SIP,
   G4VAL_RC_AA_LINE,
   G4VAL_RC_POLY_STIPPLE_OFFSET,
   G4VAL_RC_VF_STATISTICS,
   G4VAL_RC_URB,                 /* 5 fences + cs_urb */
   G4VAL_RC_CURBE,               /* INVALID or { length, hash } */
   G4VAL_RC_UNIT_VS,             /* G4VAL_RC_UNIT_VS + enum g4val_unit */
   G4VAL_RC_UNIT_GS,
   G4VAL_RC_UNIT_CLIP,
   G4VAL_RC_UNIT_SF,
   G4VAL_RC_UNIT_WM,
   G4VAL_RC_UNIT_CC,
   G4VAL_RC_KERNEL,              /* sub = stage */
   G4VAL_RC_SAMPLER_VS,          /* sub = index */
   G4VAL_RC_SAMPLER_PS,
   G4VAL_RC_SF_VIEWPORT,
   G4VAL_RC_CLIP_VIEWPORT,
   G4VAL_RC_CC_VIEWPORT,
   G4VAL_RC_SCRATCH,             /* sub = stage, REF */
   G4VAL_RC_BT_VS,               /* sub = index: NULL or surface hash */
   G4VAL_RC_BT_PS,
   G4VAL_RC_SURFACE_BO_VS,       /* sub = index, REF (name, offset) */
   G4VAL_RC_SURFACE_BO_PS,
   G4VAL_RC_CONSTANT_COLOR,
   G4VAL_RC_DEPTH_CLAMP,
   G4VAL_RC_DEPTH_BUFFER,        /* masked 6 dwords */
   G4VAL_RC_DEPTH_BO,            /* REF */
   G4VAL_RC_DRAWING_RECT,
   G4VAL_RC_VE,
   G4VAL_RC_VB,                  /* sub = VB index: pitch, access, max index
                                  * + REF */
   G4VAL_RC_IB,                  /* format, cut index, REF, length */
   /* BLT and POSTSYNC events */
   G4VAL_RC_BLT_OP,              /* opcode, ROP, colour, rectangle, pitches,
                                  * tiling bits (DWORDS blob) */
   G4VAL_RC_BLT_DST,             /* REF */
   G4VAL_RC_BLT_SRC,             /* REF */
   G4VAL_RC_POSTSYNC_OP,         /* operation, immediate */
   G4VAL_RC_POSTSYNC_DST,        /* REF */
   G4VAL_RC_FLUSH_BITS,          /* FLUSHGAP: render flushed, texture
                                  * invalidated, state/instruction
                                  * invalidated (bits 0-2 of value) */
   G4VAL_RC_COUNT,
};

/* How a component's value is encoded (struct g4val_rec_comp::kind). */
enum g4val_rec_value {
   G4VAL_RV_ABSENT = 0,          /* not relevant / skipped */
   G4VAL_RV_INVALID,             /* never sent in this execbuf */
   G4VAL_RV_HASH,                /* value = blob hash */
   G4VAL_RV_REF,                 /* value = name (alpha-renamed object),
                                  * offset = bytes into it */
   G4VAL_RV_INLINE,              /* value = up to 64 bits inline */
   G4VAL_RV_NULL,                /* NULL surface / disabled unit */
};

struct g4val_rec_exec {
   uint64_t stream, seq;
   uint32_t flags;               /* reserved, 0 */
   uint32_t event_count;
};

struct g4val_rec_event_hdr {
   uint32_t type;                /* enum g4val_rec_event_type */
   uint32_t ordinal;             /* draw ordinal (DRAW), event ordinal else */
   uint32_t site;                /* SITE index or UINT32_MAX */
   uint32_t comp_count;
};

struct g4val_rec_comp {
   uint16_t component;           /* enum g4val_rec_component */
   uint16_t sub;
   uint32_t kind;                /* enum g4val_rec_value */
   uint64_t value;
   uint32_t offset;              /* REF only */
   uint32_t age;                 /* draw ordinal at which this run last
                                  * emitted the component (UINT32_MAX:
                                  * unknown) */
};

#ifdef __cplusplus
}
#endif

#endif /* G4VAL_RECORD_H */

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
 * 4.2-4.4 and 11), and the .g4rec file.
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
 *    NAME    u32 name, u32 tiling, u32 stride, u32 reserved, u64 size,
 *            u64 content: definition of an alpha-renamed data object
 *            (content = XXH64 of its bytes at the first reference, 0 when
 *            the capture does not hold them), before first use.
 *    SITE    u32 index, u32 line, u32 file_len, u32 func_len, strings.
 *    EXEC    struct g4val_rec_exec
 *    EVNT    struct g4val_rec_event_hdr, then comp_count x
 *            struct g4val_rec_comp
 *    END_    closes an EXEC
 *
 * Within one EXEC .. END_ the BLOB, NAME and SITE chunks it introduces come
 * first, then its EVNT chunks.
 *
 * Hashes are XXH64 (util/xxhash.h, seed 0) of the canonical bytes: struct
 * or command dwords with every bit that is not part of a relevant genxml
 * field cleared (address and offset fields, MBZ fields and bits no field
 * covers), and pointers replaced by components of their own.
 */

#ifndef G4VAL_RECORD_H
#define G4VAL_RECORD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define G4VAL_RECORD_MAGIC    "G4REC1"     /* 8 bytes with NUL padding */
#define G4VAL_RECORD_VERSION  2
#define G4VAL_RECORD_EXT      ".g4rec"

/* Kind of a blob (BLOB chunk). */
enum g4val_rec_blob {
   G4VAL_BLOB_UNIT = 1,          /* masked unit state (pointers are their
                                  * own components) */
   G4VAL_BLOB_KERNEL,            /* kernel bytes of the extent */
   G4VAL_BLOB_SAMPLER,           /* masked SAMPLER_STATE (4 dw) + border
                                  * colour hash (2 dw) */
   G4VAL_BLOB_BORDER,            /* 12 dwords */
   G4VAL_BLOB_VIEWPORT,          /* SF (with scissor), CLIP or CC viewport */
   G4VAL_BLOB_SURFACE,           /* masked SURFACE_STATE */
   G4VAL_BLOB_CURBE,             /* CURBE bytes */
   G4VAL_BLOB_DATA,              /* stream-object extent (VB data etc.) */
   G4VAL_BLOB_DWORDS,            /* masked command dwords (prim, VE, rect, ...) */
};

/* Record event types. */
enum g4val_rec_event_type {
   G4VAL_REC_DRAW = 1,
   G4VAL_REC_BLT,
   G4VAL_REC_POSTSYNC,
   G4VAL_REC_FLUSHGAP,           /* not written (version 2): the flushes
                                  * before an event are its FLUSH_BITS
                                  * component, so that the event sequence
                                  * does not depend on them */
};

/* Components of an event, in this order within a DRAW (relevance
 * predicates leave components out; section 4.2).  `sub` numbers repeated
 * components (sampler i, binding-table entry i, VB index i).
 */
enum g4val_rec_component {
   G4VAL_RC_PRIM = 1,            /* 3DPRIMITIVE dwords after host patching,
                                  * or SKIPPED (kind ABSENT) */
   G4VAL_RC_SELECT,
   G4VAL_RC_SIP,
   G4VAL_RC_AA_LINE,
   G4VAL_RC_POLY_STIPPLE_OFFSET,
   G4VAL_RC_VF_STATISTICS,
   G4VAL_RC_URB,                 /* URB_FENCE + CS_URB_STATE dwords */
   G4VAL_RC_CURBE,               /* INVALID, NULL (Valid clear) or hash */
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
   G4VAL_RC_VB,                  /* sub = VB index: masked VERTEX_BUFFER_STATE
                                  * (pitch, access, max index, step rate) */
   G4VAL_RC_IB,                  /* masked 3DSTATE_INDEX_BUFFER + length */
   /* BLT and POSTSYNC events */
   G4VAL_RC_BLT_OP,              /* masked BLT command dwords */
   G4VAL_RC_BLT_DST,             /* REF */
   G4VAL_RC_BLT_SRC,             /* REF */
   G4VAL_RC_POSTSYNC_OP,         /* masked PIPE_CONTROL dwords */
   G4VAL_RC_POSTSYNC_DST,        /* REF */
   G4VAL_RC_FLUSH_BITS,          /* information only (G4VAL_RC_F_INFO):
                                  * render cache flushed, texture cache
                                  * invalidated, state/instruction cache
                                  * invalidated, STATE_BASE_ADDRESS (bits
                                  * 0-3 of value) since the previous event */
   /* version 2 */
   G4VAL_RC_VB_BO,               /* sub = VB index: REF of the start */
   G4VAL_RC_IB_BO,               /* REF of the start */
   G4VAL_RC_COUNT,
};

/* How a component's value is encoded (struct g4val_rec_comp::kind). */
enum g4val_rec_value {
   G4VAL_RV_ABSENT = 0,          /* not relevant / skipped */
   G4VAL_RV_INVALID,             /* never sent in this execbuf, or the
                                  * pointer does not resolve */
   G4VAL_RV_HASH,                /* value = blob hash */
   G4VAL_RV_REF,                 /* value = name (alpha-renamed object),
                                  * offset = bytes into it */
   G4VAL_RV_INLINE,              /* value = up to 64 bits inline */
   G4VAL_RV_NULL,                /* NULL surface / disabled unit */
};

/* struct g4val_rec_exec::flags */
#define G4VAL_REC_EXEC_WALK_COMPLETE  (1u << 0)

struct g4val_rec_exec {
   uint64_t stream, seq;
   uint32_t flags;               /* G4VAL_REC_EXEC_* */
   uint32_t event_count;
   uint64_t exec_flags;          /* drm_i915_gem_execbuffer2::flags (not
                                  * compared: NO_RELOC differs by design) */
   uint32_t packets, draws;      /* walked commands, draws */
   uint32_t bo_count;            /* exec objects (not compared) */
   uint32_t reserved;
};

struct g4val_rec_event_hdr {
   uint32_t type;                /* enum g4val_rec_event_type */
   uint32_t ordinal;             /* draw ordinal (DRAW), event ordinal else */
   uint32_t site;                /* SITE index or UINT32_MAX */
   uint32_t comp_count;
   /* version 2: where the event's command is */
   uint32_t seq;                 /* packet ordinal, UINT32_MAX for a skipped
                                  * placeholder */
   uint32_t bo;                  /* exec index of its batch object */
   uint32_t offset;              /* bytes in that object */
   uint32_t sba_seq;             /* STATE_BASE_ADDRESS in force, or NONE */
};

/* struct g4val_rec_comp::flags */
#define G4VAL_RC_F_INFO      (1u << 0)   /* never compared */
#define G4VAL_RC_F_PARTIAL   (1u << 1)   /* the hashed extent is a lower
                                          * bound (no exact size known) */
#define G4VAL_RC_F_UNSTORED  (1u << 2)   /* contents not in the capture */

struct g4val_rec_comp {
   uint16_t component;           /* enum g4val_rec_component */
   uint16_t sub;
   uint32_t kind;                /* enum g4val_rec_value */
   uint64_t value;
   uint32_t offset;              /* REF only */
   uint32_t age;                 /* draw ordinal at which this run last
                                  * emitted the component (UINT32_MAX:
                                  * unknown) */
   /* version 2: the packet that put the component in force */
   uint32_t seq;                 /* packet ordinal, or UINT32_MAX */
   uint32_t pkt_bo;              /* its exec object */
   uint32_t pkt_offset;          /* bytes in it */
   uint32_t site;                /* SITE index or UINT32_MAX */
   uint32_t flags;               /* G4VAL_RC_F_* */
   uint32_t reserved;
};

/* --- reader (g4val_record.c) ----------------------------------------------
 *
 * A file read into memory: a ralloc tree under the caller's context.
 */

struct g4val_rec_blob_info {
   uint64_t hash;
   uint32_t kind;                /* enum g4val_rec_blob */
   uint32_t len;
   const uint8_t *data;
};

struct g4val_rec_name {
   uint32_t name;
   uint32_t tiling, stride;
   uint64_t size;
   uint64_t content;
};

struct g4val_rec_site {
   const char *file, *func;
   uint32_t line;
};

struct g4val_rec_event {
   struct g4val_rec_event_hdr hdr;
   const struct g4val_rec_comp *comps;
};

struct g4val_rec_execbuf {
   struct g4val_rec_exec hdr;
   uint32_t event_count;
   const struct g4val_rec_event *events;
};

struct hash_table_u64;

struct g4val_rec_file {
   const char *path;
   uint32_t version, pci_id;
   uint64_t seed;
   const char *debug;            /* NUL-terminated copy */
   uint32_t exec_count;
   const struct g4val_rec_execbuf *execs;
   struct hash_table_u64 *blobs;         /* hash -> g4val_rec_blob_info */
   uint32_t name_count;
   const struct g4val_rec_name *names;   /* by name */
   uint32_t site_count;
   const struct g4val_rec_site *sites;   /* by index */
   uint64_t draws, blts, postsyncs;
};

int g4val_record_read_file(const char *path, void *mem_ctx,
                           struct g4val_rec_file **out);
int g4val_record_read_mem(const void *data, size_t size, void *mem_ctx,
                          struct g4val_rec_file **out);

const struct g4val_rec_blob_info *g4val_rec_blob(const struct g4val_rec_file *f,
                                                 uint64_t hash);
const struct g4val_rec_name *g4val_rec_name_get(const struct g4val_rec_file *f,
                                                uint32_t name);

const char *g4val_rec_component_name(uint32_t component);
const char *g4val_rec_event_name(uint32_t type);

#ifdef __cplusplus
}
#endif

#endif /* G4VAL_RECORD_H */

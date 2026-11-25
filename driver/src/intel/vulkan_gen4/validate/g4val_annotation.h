/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0 (contract).  Producer: P6 (driver, G4VK_DEBUG=annotate).
 * Consumer: P1 (shim receiver, copies it into the capture), P2 (walker).
 *
 * Annotation channel from the driver to the validator shim
 * (docs/design/batch-validator.md section 1.4).  The driver and the shim
 * are in one process.  Under G4VK_DEBUG=annotate the driver looks the
 * receiver up once at device creation:
 *
 *    g4val_annotate_fn fn = (g4val_annotate_fn)
 *       dlsym(RTLD_DEFAULT, G4VAL_ANNOTATE_SYMBOL);
 *
 * (NULL when the shim is not loaded: then nothing is recorded) and calls
 * it immediately before each DRM_IOCTL_I915_GEM_EXECBUFFER2, on the thread
 * that makes the ioctl.  The shim attaches the annotation to the next
 * execbuf made on that thread and drops it if that thread's next ioctl is
 * not an execbuf.
 *
 * Lifetime: everything reachable from the annotation is valid only for the
 * duration of the call.  The receiver copies what it keeps (sites are
 * interned by content).  The driver may reuse its arrays afterwards.
 *
 * The validator treats every field as a claim to verify, not as truth
 * (rules K-05, K-09, K-11).
 *
 * This header is included by the driver: C99, no Mesa headers.
 */

#ifndef G4VAL_ANNOTATION_H
#define G4VAL_ANNOTATION_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bumped on any layout change of the structures below.  The receiver
 * ignores (and reports once) an annotation whose version or size it does
 * not know.
 */
#define G4VAL_ANNOTATION_VERSION 2   /* 2: g4val_ann_alloc::hash */

/* Exported by libg4vk_val_drm_shim.so. */
#define G4VAL_ANNOTATE_SYMBOL "g4val_annotate"

/* Emitting source location.  The driver builds one static const instance
 * per hook from __FILE__ (basename or path, the receiver keeps what it is
 * given), __func__ and __LINE__.
 */
struct g4val_site {
   const char *file;
   const char *func;
   uint32_t line;
};

/* Role of an exec object (struct g4val_ann_bo::role). */
enum g4val_bo_role {
   G4VAL_ROLE_UNKNOWN = 0,  /* not annotated */
   G4VAL_ROLE_BATCH,        /* g4vk_batch_bo of the command stream */
   G4VAL_ROLE_STATE,        /* g4vk_batch_bo holding indirect state */
   G4VAL_ROLE_TEMP,         /* driver-internal transient data (e.g. upload) */
   G4VAL_ROLE_KERNEL,       /* compiled program */
   G4VAL_ROLE_SCRATCH,      /* per-thread scratch space */
   G4VAL_ROLE_APP,          /* application memory: images, buffers, queries */
   G4VAL_ROLE_COUNT,
};

/* Kind of a range patched at submit time (struct g4val_ann_hostop::kind). */
enum g4val_hostop_kind {
   G4VAL_HOSTOP_NONE = 0,
   G4VAL_HOSTOP_PRIM,    /* 6-dword 3DPRIMITIVE placeholder (MI_NOOP until
                          * genX(host_op_indirect_draw) writes it) */
   G4VAL_HOSTOP_PARAMS,  /* 4-dword draw-parameter VB data in a state BO */
   G4VAL_HOSTOP_COUNT,
};

/* Fixed-function stage of a kernel (struct g4val_ann_kernel::stage). */
enum g4val_ann_stage {
   G4VAL_ANN_STAGE_VS = 0,
   G4VAL_ANN_STAGE_GS,
   G4VAL_ANN_STAGE_CLIP,
   G4VAL_ANN_STAGE_SF,
   G4VAL_ANN_STAGE_WM,
   G4VAL_ANN_STAGE_COUNT,
};

/* struct g4val_annotation::flags */
#define G4VAL_ANN_TRIVIAL_BATCH  (1u << 0)  /* BBE + NOOP only (no work) */
#define G4VAL_ANN_LAST_SEGMENT   (1u << 1)  /* last execbuf of the cmd buffer */
#define G4VAL_ANN_RESUBMIT       (1u << 2)  /* cmd buffer submitted before */

/* One exec object, by GEM handle. */
struct g4val_ann_bo {
   uint32_t handle;
   uint8_t role;           /* enum g4val_bo_role */
   uint32_t used;          /* bytes the driver wrote from offset 0 (batch and
                            * state BOs); 0 = whole object */
};

/* One command written by g4vk_emit / g4vk_cmd_buffer_emit_dwords. */
struct g4val_ann_packet {
   uint32_t handle;        /* batch BO */
   uint32_t offset;        /* bytes */
   uint32_t dwords;
   const struct g4val_site *site;
};

/* One indirect-state allocation (state_alloc / state_commit).
 *
 * hash (rule K-07, "never rewrite a state allocation in place"): XXH64,
 * seed 0, of the allocation's `size` bytes as the driver last wrote them
 * when it committed the allocation (record time); 0 = not hashed.  The
 * validator compares it with the same bytes in the capture (submit time):
 * a difference outside host-op ranges means the allocation was rewritten
 * after a draw had referenced it.  Only the driver can produce it: the
 * shim sees the bytes once, at the execbuf.
 */
struct g4val_ann_alloc {
   uint32_t handle;        /* state BO */
   uint32_t offset;        /* bytes */
   uint32_t size;          /* bytes, without alignment padding */
   uint32_t align;
   const struct g4val_site *site;
   uint64_t hash;
};

/* One range patched by run_host_ops before the ioctl. */
struct g4val_ann_hostop {
   uint32_t handle;
   uint32_t offset;        /* bytes */
   uint32_t dwords;
   uint8_t kind;           /* enum g4val_hostop_kind */
};

/* One kernel the batch can reach. */
struct g4val_ann_kernel {
   uint32_t handle;
   uint32_t offset;        /* bytes; the KSP points here */
   uint32_t size;          /* bytes of program */
   uint8_t stage;          /* enum g4val_ann_stage */
};

/* Sampler/surface pairing of one draw, as the shader uses them.  Needed
 * by M-02 (sample_c on a cube or array surface), which the command stream
 * alone cannot see.
 */
#define G4VAL_ANN_PAIR_SHADOW   (1u << 0)   /* the message is sample_c */
#define G4VAL_ANN_PAIR_LD       (1u << 1)   /* ld (no sampler state used) */

struct g4val_ann_pair {
   uint8_t stage;          /* enum g4val_ann_stage: VS or WM */
   uint8_t surface;        /* binding-table index */
   uint8_t sampler;        /* sampler index (ignored with PAIR_LD) */
   uint8_t flags;          /* G4VAL_ANN_PAIR_* */
};

/* struct g4val_ann_draw::flags */
#define G4VAL_ANN_DRAW_INTERNAL  (1u << 0)  /* clear, resolve, blit, copy */
#define G4VAL_ANN_DRAW_INDIRECT  (1u << 1)  /* host-patched placeholder */

/* One 3DPRIMITIVE (or placeholder), by its position in the batch. */
struct g4val_ann_draw {
   uint32_t handle;        /* batch BO */
   uint32_t offset;        /* bytes, of the 3DPRIMITIVE */
   uint8_t rt_count;       /* PS binding-table entries 0..rt_count-1 are
                            * render targets */
   uint8_t flags;          /* G4VAL_ANN_DRAW_* */
   uint16_t pair_count;
   const struct g4val_ann_pair *pairs;
};

struct g4val_annotation {
   uint32_t version;       /* G4VAL_ANNOTATION_VERSION */
   uint32_t size;          /* sizeof(struct g4val_annotation) */

   uint64_t cmd_buffer_id; /* serial, not a pointer */
   uint32_t segment, segment_count;
   uint32_t flags;         /* G4VAL_ANN_* */

   uint32_t bo_count;
   const struct g4val_ann_bo *bos;
   uint32_t packet_count;  /* every command in the passed batch BOs, in
                            * stream order */
   const struct g4val_ann_packet *packets;
   uint32_t alloc_count;   /* every allocation in the passed state BOs */
   const struct g4val_ann_alloc *allocs;
   uint32_t hostop_count;
   const struct g4val_ann_hostop *hostops;
   uint32_t kernel_count;
   const struct g4val_ann_kernel *kernels;
   uint32_t draw_count;
   const struct g4val_ann_draw *draws;

   const char *label;      /* G4VK_VALIDATE_LABEL, or NULL */
};

typedef void (*g4val_annotate_fn)(const struct g4val_annotation *a);

#ifdef __cplusplus
}
#endif

#endif /* G4VAL_ANNOTATION_H */

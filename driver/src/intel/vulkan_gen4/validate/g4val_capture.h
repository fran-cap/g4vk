/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  Producers: P1 (shim, at EXECBUFFER2), P8 (laptop dumper),
 * tests (g4t_builder).  Consumers: everything else.
 *
 * Capture model: one execbuf as the kernel saw it, self-contained
 * (docs/design/batch-validator.md section 2.1), and the .g4x file format.
 *
 * A capture is a ralloc tree: g4val_capture_create() returns the root,
 * every array and string hangs off it, ralloc_free(cap) (or freeing the
 * parent context) releases it all.  Producers fill the structures directly
 * or through the g4val_capture_add_* helpers; consumers treat a capture as
 * read-only.
 *
 * File format (.g4x, "G4X execbuf capture"; .g4c belongs to the shader
 * simulator g4sim, .g4rec to differential records).  Little endian:
 *
 *    file header  16 bytes   "G4XCAP1\0", u32 version (1), u32 flags (0)
 *    chunks       each { u32 tag, u32 flags, u64 length } then `length`
 *                 payload bytes, then zero padding to 8 bytes.  Unknown
 *                 tags are skipped.  A file holds any number of execbufs,
 *                 each one an EXEC chunk followed by its BOBJ, RELO, DATA,
 *                 ANNx chunks and closed by an END_ chunk.
 *
 *    EXEC  u32 pci_id, batch_start, batch_len, num_cliprects; u64 stream,
 *          seq, exec_flags, cliprects_ptr, rsvd1; u32 flags (bit 0 moved,
 *          bit 1 relocs_skipped), bo_count.
 *    BOBJ  u32 count, then per object: u32 handle, flags; u64 gtt,
 *          offset_in, size, exec_flags, used, create_ordinal; u32 tiling,
 *          stride, role, reloc_count, has_contents, reserved.
 *    RELO  u32 bo_index, count, then per entry: u32 offset, delta,
 *          target_index, read_domains, write_domain, applied; u64
 *          presumed_in.
 *    DATA  u32 bo_index, codec (0 raw, 1 zstd); u64 raw_size (== the
 *          object's size), stored_size; the bytes.
 *    SITE  u32 count, then per site: u32 line, file_len, func_len and the
 *          two strings (not NUL-terminated).
 *    ANN_  the annotation: u64 cmd_buffer_id; u32 segment, segment_count,
 *          flags, then six tables (bos, packets, allocs, hostops, kernels,
 *          draws), each u32 count and fixed records of u32 fields in the
 *          order of struct g4val_cap_ann_* (bos: handle, bo_index, role,
 *          reserved, u64 used; draws: bo_index, offset, rt_count, flags,
 *          pair_count, followed by pair_count x 4 bytes stage, surface,
 *          sampler, flags).
 *    AHSH  after ANN_, only when an allocation carries a hash: u32 count
 *          (== the ANN_ alloc count), then count x u64, the record-time
 *          content hash of each allocation (g4val_ann_alloc::hash, K-07).
 *          Readers that do not know the tag skip it.
 *    LABL  u32 length then the label string.
 *    END_  empty.
 *
 * g4val_capture_read_*() / g4val_capture_write() are the only code that
 * knows the layout.  A format change bumps G4VAL_CAPTURE_VERSION; readers
 * refuse newer versions.
 */

#ifndef G4VAL_CAPTURE_H
#define G4VAL_CAPTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "g4val_annotation.h"

#ifdef __cplusplus
extern "C" {
#endif

#define G4VAL_CAPTURE_MAGIC   "G4XCAP1"     /* 8 bytes with the NUL */
#define G4VAL_CAPTURE_VERSION 1
#define G4VAL_CAPTURE_EXT     ".g4x"

/* Return codes of the library (also used by g4val.h). */
enum g4val_status {
   G4VAL_OK = 0,
   G4VAL_ERR_IO = -1,              /* errno is set */
   G4VAL_ERR_FORMAT = -2,          /* malformed or truncated input */
   G4VAL_ERR_NOMEM = -3,
   G4VAL_ERR_NOT_IMPLEMENTED = -4, /* stub of a later package */
   G4VAL_ERR_UNSUPPORTED = -5,     /* newer version, unknown codec, ... */
   G4VAL_ERR_INVALID = -6,         /* invalid argument */
};

const char *g4val_status_string(int status);

/* No index / no site / no ordinal. */
#define G4VAL_NONE UINT32_MAX

/* struct g4val_bo::flags */
#define G4VAL_BO_USED_ANNOTATED  (1u << 0)  /* `used` came from annotation */
#define G4VAL_BO_BOUND_NOW       (1u << 1)  /* got its GTT node in this execbuf */
#define G4VAL_BO_MOVED           (1u << 2)  /* gtt != offset_in */

/* One relocation entry (drm_i915_gem_relocation_entry, with the target as
 * an exec-object index: HANDLE_LUT, as g4vk always passes it).
 */
struct g4val_reloc {
   uint32_t offset;          /* bytes, of the dword in its object */
   uint32_t delta;
   uint32_t target_index;    /* index into g4val_capture::bos; G4VAL_NONE
                              * when the driver passed an invalid index */
   uint32_t read_domains;
   uint32_t write_domain;
   uint64_t presumed_in;     /* presumed_offset as the driver passed it */
   bool applied;             /* the kernel model rewrote the dword */
};

/* One exec object.  Index 0 is the first batch object (BATCH_FIRST). */
struct g4val_bo {
   uint32_t handle;          /* GEM handle (diagnostics, annotation lookup) */
   uint64_t gtt;             /* final GTT address (written back) */
   uint64_t offset_in;       /* exec_object.offset as the driver passed it */
   uint64_t size;            /* object size, bytes */
   uint64_t exec_flags;      /* EXEC_OBJECT_* as passed */
   uint8_t tiling;           /* I915_TILING_NONE/X/Y (kernel's view) */
   uint32_t stride;          /* tiling stride, bytes (0 for NONE) */
   uint8_t role;             /* enum g4val_bo_role, UNKNOWN unless annotated */
   uint64_t used;            /* bytes written (annotated), else size */
   uint64_t create_ordinal;  /* shim GEM_CREATE counter; diagnostics only */
   uint32_t flags;           /* G4VAL_BO_* */

   /* Contents after relocation processing, `size` bytes; NULL when the
    * producer did not store them (metadata-only object).
    */
   const uint8_t *map;

   uint32_t reloc_count;
   const struct g4val_reloc *relocs;
};

/* Annotation as stored in a capture: pointer-free copy of struct
 * g4val_annotation with handles resolved to exec indices (G4VAL_NONE when
 * the handle is not in the execbuf) and sites as indices into
 * g4val_capture::sites (G4VAL_NONE when absent).
 */
struct g4val_cap_ann_bo      { uint32_t handle, bo_index; uint8_t role; uint64_t used; };
struct g4val_cap_ann_packet  { uint32_t bo_index, offset, dwords, site; };
struct g4val_cap_ann_alloc   { uint32_t bo_index, offset, size, align, site;
                               uint64_t hash;   /* record-time XXH64, 0 = none */ };
struct g4val_cap_ann_hostop  { uint32_t bo_index, offset, dwords; uint8_t kind; };
struct g4val_cap_ann_kernel  { uint32_t bo_index, offset, size; uint8_t stage; };
struct g4val_cap_ann_draw {
   uint32_t bo_index, offset;
   uint8_t rt_count, flags;
   uint32_t pair_count;
   const struct g4val_ann_pair *pairs;
};

struct g4val_cap_ann {
   uint64_t cmd_buffer_id;
   uint32_t segment, segment_count;
   uint32_t flags;           /* G4VAL_ANN_* */
   uint32_t bo_count;       const struct g4val_cap_ann_bo *bos;
   uint32_t packet_count;   const struct g4val_cap_ann_packet *packets;
   uint32_t alloc_count;    const struct g4val_cap_ann_alloc *allocs;
   uint32_t hostop_count;   const struct g4val_cap_ann_hostop *hostops;
   uint32_t kernel_count;   const struct g4val_cap_ann_kernel *kernels;
   uint32_t draw_count;     const struct g4val_cap_ann_draw *draws;
};

struct g4val_capture {
   uint32_t pci_id;
   uint64_t stream;          /* ordinal of the DRM fd open in the process */
   uint64_t seq;             /* ordinal of the execbuf on that fd */

   uint64_t exec_flags;      /* drm_i915_gem_execbuffer2::flags */
   uint32_t batch_start, batch_len;
   uint32_t num_cliprects;   /* as passed (fence count with FENCE_ARRAY) */
   uint64_t cliprects_ptr;   /* pointer value as passed; 0 or not, nothing
                              * is dereferenced */
   uint64_t rsvd1;           /* context id */

   bool moved;               /* any object's gtt != offset_in */
   bool relocs_skipped;      /* NO_RELOC and !moved: lists not processed */

   uint32_t bo_count;
   struct g4val_bo *bos;

   /* Interned sites, referenced by index from the annotation. */
   uint32_t site_count;
   const struct g4val_site *sites;

   const struct g4val_cap_ann *ann;   /* NULL: not annotated */
   const char *label;                 /* NULL: none */
};

/* --- construction ----------------------------------------------------- */

/* A zeroed capture, child of @mem_ctx (may be NULL). */
struct g4val_capture *g4val_capture_create(void *mem_ctx);

/* Appends an object; returns its index or G4VAL_NONE on allocation
 * failure.  The returned pointer of g4val_capture_bo() stays valid only
 * until the next g4val_capture_add_bo().
 */
uint32_t g4val_capture_add_bo(struct g4val_capture *cap, uint32_t handle,
                              uint64_t size, uint64_t gtt);

/* Copies @size bytes of contents (size must equal the object's size). */
int g4val_capture_set_contents(struct g4val_capture *cap, uint32_t bo_index,
                               const void *data, uint64_t size);

/* Copies @count relocation entries, replacing any earlier list. */
int g4val_capture_set_relocs(struct g4val_capture *cap, uint32_t bo_index,
                             const struct g4val_reloc *relocs, uint32_t count);

/* Interns a site by content; returns its index or G4VAL_NONE. */
uint32_t g4val_capture_intern_site(struct g4val_capture *cap,
                                   const char *file, const char *func,
                                   uint32_t line);

/* Copies @a into the capture (handles resolved against the objects added
 * so far, so call it after the last g4val_capture_add_bo()).  Replaces an
 * earlier annotation.  Ignores an annotation of an unknown version
 * (returns G4VAL_ERR_UNSUPPORTED).
 */
int g4val_capture_set_annotation(struct g4val_capture *cap,
                                 const struct g4val_annotation *a);

/* Deep copy of @src under @mem_ctx. */
struct g4val_capture *g4val_capture_clone(void *mem_ctx,
                                          const struct g4val_capture *src);

/* Writable contents of an object (for producers and test mutations): the
 * map, allocated zero-filled on first use.  NULL on allocation failure.
 */
uint8_t *g4val_capture_map_rw(struct g4val_capture *cap, uint32_t bo_index);

/* --- lookup ------------------------------------------------------------ */

static inline struct g4val_bo *
g4val_capture_bo(const struct g4val_capture *cap, uint32_t index)
{
   return index < cap->bo_count ? &cap->bos[index] : NULL;
}

/* Exec index of @handle, or G4VAL_NONE. */
uint32_t g4val_capture_find_handle(const struct g4val_capture *cap,
                                   uint32_t handle);

/* Exec index of the object whose [gtt, gtt + size) holds @addr, or
 * G4VAL_NONE; *@offset (optional) receives addr - gtt.
 */
uint32_t g4val_capture_find_addr(const struct g4val_capture *cap,
                                 uint64_t addr, uint64_t *offset);

/* Pointer to @size bytes at @offset of object @bo_index, or NULL when the
 * object has no stored contents or the range is outside it.
 */
const void *g4val_capture_ptr(const struct g4val_capture *cap,
                              uint32_t bo_index, uint64_t offset,
                              uint64_t size);

/* Site string "file:line func" for messages ("?" for G4VAL_NONE). */
const char *g4val_capture_site_string(const struct g4val_capture *cap,
                                      uint32_t site, char *buf, size_t size);

/* --- file I/O ------------------------------------------------------------ */

/* g4val_capture_write() flags */
#define G4VAL_WRITE_NO_COMPRESS  (1u << 0)  /* store DATA raw */
#define G4VAL_WRITE_NO_CONTENTS  (1u << 1)  /* metadata only */

/* Appends one execbuf to @f; the file header is written when @f is at
 * position 0.  Returns G4VAL_OK or an error.
 */
int g4val_capture_write(FILE *f, const struct g4val_capture *cap,
                        unsigned flags);

/* Writes @count captures to a new file at @path. */
int g4val_capture_write_file(const char *path,
                             const struct g4val_capture *const *caps,
                             uint32_t count, unsigned flags);

/* Parses every execbuf of a file image.  On success *@caps is a ralloc
 * array (child of @mem_ctx) of *@count captures.
 */
int g4val_capture_read_mem(const void *data, size_t size, void *mem_ctx,
                           struct g4val_capture ***caps, uint32_t *count);

int g4val_capture_read_file(const char *path, void *mem_ctx,
                            struct g4val_capture ***caps, uint32_t *count);

/* Field-by-field comparison, contents included.  On a difference returns
 * false and describes the first one in @why.
 */
bool g4val_capture_equal(const struct g4val_capture *a,
                         const struct g4val_capture *b,
                         char *why, size_t why_size);

#ifdef __cplusplus
}
#endif

#endif /* G4VAL_CAPTURE_H */

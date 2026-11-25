/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * The .g4c draw capture format (P0 contract; design
 * docs/design/eu-simulator.md section 6.2).  Shared by the writer in the
 * driver (../g4vk_capture.c, P3) and the reader in the simulator
 * (g4sim_capture_read.c, P3).  Plain C, no Mesa headers: the on-disk
 * layout is defined here and nowhere else.
 *
 * File
 * ----
 * One file per captured draw, named draw-<pid>-<seq>.g4c (seq: decimal,
 * per process, from 0) in $G4VK_CAPTURE_DIR.  Little-endian throughout.
 *
 * The file is a sequence of chunks.  Each chunk is a struct g4c_chunk
 * header (8 bytes) followed by `size` payload bytes and 0-3 zero bytes of
 * padding to the next multiple of 4 (padding not counted in size).  The
 * first chunk is HEAD; chunks may then appear in any order; KERN, UNIT and
 * SURF/SAMP may repeat (one per stage / per binding).  A reader skips
 * chunks with an unknown fourcc and ignores payload bytes beyond the
 * structure size it knows (forward compatibility within one major
 * version).
 *
 * Every structure below has only 32-bit fields (no 64-bit fields, no
 * bitfields, no pointers, no implicit padding), so a payload at a 4-byte
 * aligned address can be read in place.  64-bit values are split into
 * _lo/_hi words.
 *
 * Variable-length data in a chunk is placed after the fixed structure and
 * located by (offset, size) pairs; offsets are in bytes from the start of
 * the chunk payload, 4-byte aligned, and lie inside the payload.
 *
 * Enum values: G4C_* values are defined here.  Values said to be "VkFormat"
 * or other Vk* enums are the numeric values of the Vulkan API enums (stable
 * by the API); "pipe_format" values are Mesa's enum pipe_format at the
 * pinned Mesa commit (the HEAD chunk records the build, the reader treats
 * them as valid only for a capture whose format version matches).
 * Hardware encodings (isl surface formats, SAMPLER_STATE dwords) are as
 * programmed into the hardware.
 *
 * Versioning: G4C_FORMAT_MAJOR changes when a structure changes
 * incompatibly; a reader rejects other majors (G4_ERR_VERSION).
 * G4C_FORMAT_MINOR changes when fields are appended to a structure or a new
 * chunk is defined.
 *
 * Driver side (P3): G4VK_DEBUG=capture (bit 9, see tests/README.md)
 * enables the hook; G4VK_CAPTURE_DIR (default ".") is the directory,
 * G4VK_CAPTURE_MAX the maximum number of files per process (default
 * unlimited), G4VK_CAPTURE_FILTER=app|internal|all which draws (default
 * app: application draws only, not clears/blits/resolves),
 * G4VK_CAPTURE_NOTE free text copied into the NOTE chunk,
 * G4VK_CAPTURE_MAX_BYTES the cap on VERT/SURF data per draw (default 16
 * MiB; a draw above it is written with G4C_DRAW_TRUNCATED and no VERT
 * data), G4VK_CAPTURE_RANGE "a-b", "a-" or "a": only draws numbered a to b
 * (inclusive).  Draws are numbered per process from 0 in execution order,
 * over the executed draws the filter selects (a command buffer submitted
 * twice gives two numbers; an indirect draw one per command); the number
 * is <seq> of the file name and g4c_head.seq.  A draw the driver refuses
 * is meant to be written with G4C_DRAW_REFUSED and the reason in NOTE; the
 * P3 writer does not do that yet (a refused draw's command buffer is never
 * submitted).
 */

#ifndef G4SIM_CAPTURE_FORMAT_H
#define G4SIM_CAPTURE_FORMAT_H

#include <stdint.h>

#define G4C_FORMAT_MAJOR 1
#define G4C_FORMAT_MINOR 0

#define G4C_FOURCC(a, b, c, d)                                              \
   ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) |          \
    ((uint32_t)(d) << 24))

#define G4C_CHUNK_HEAD G4C_FOURCC('H', 'E', 'A', 'D')
#define G4C_CHUNK_KERN G4C_FOURCC('K', 'E', 'R', 'N')
#define G4C_CHUNK_UNIT G4C_FOURCC('U', 'N', 'I', 'T')
#define G4C_CHUNK_CURB G4C_FOURCC('C', 'U', 'R', 'B')
#define G4C_CHUNK_VERT G4C_FOURCC('V', 'E', 'R', 'T')
#define G4C_CHUNK_SURF G4C_FOURCC('S', 'U', 'R', 'F')
#define G4C_CHUNK_SAMP G4C_FOURCC('S', 'A', 'M', 'P')
#define G4C_CHUNK_RAST G4C_FOURCC('R', 'A', 'S', 'T')
#define G4C_CHUNK_NOTE G4C_FOURCC('N', 'O', 'T', 'E')

/* Stage numbers: equal to enum g4_stage (g4sim.h). */
#define G4C_STAGE_VS   0
#define G4C_STAGE_FS   1
#define G4C_STAGE_CLIP 2
#define G4C_STAGE_SF   3
#define G4C_NUM_STAGES 4

struct g4c_chunk {
   uint32_t fourcc;
   uint32_t size;               /* payload bytes, without padding */
};

/* ---- HEAD (exactly one, first) ---------------------------------------- */

/* g4c_head.draw_flags */
#define G4C_DRAW_INTERNAL     (1u << 0) /* clear, blit, resolve, copy */
#define G4C_DRAW_REFUSED      (1u << 1) /* driver refused it; NOTE has the reason */
#define G4C_DRAW_TRUNCATED    (1u << 2) /* VERT/SURF data over the cap: not recorded */
#define G4C_DRAW_TILED_ABSENT (1u << 3) /* some image contents absent (tiled, on hardware) */
#define G4C_DRAW_SHIM         (1u << 4) /* written under the no-op DRM shim */
#define G4C_DRAW_INDEXED      (1u << 5)
#define G4C_DRAW_INDIRECT     (1u << 6) /* parameters read back from the indirect buffer */

struct g4c_head {
   uint32_t format_major;       /* G4C_FORMAT_MAJOR */
   uint32_t format_minor;       /* G4C_FORMAT_MINOR */
   uint32_t pci_id;             /* 0x2a42 */
   uint32_t verx10;             /* 45 */
   uint32_t g4vk_debug;         /* G4VK_DEBUG bits in effect */
   uint32_t draw_flags;         /* G4C_DRAW_* */
   uint32_t seq;                /* draw number within the process (see above) */
   uint32_t view;               /* multiview: the view this draw renders */
   /* GNU build-id of libvulkan_intel_gen4.so (util/build_id.h), zero-padded;
    * build_id_size bytes valid.
    */
   uint32_t build_id_size;
   uint8_t build_id[20];
   char mesa_version[32];       /* PACKAGE_VERSION, NUL-padded */
};

/* ---- KERN (one per stage present) -------------------------------------- */

/* g4c_kern.flags */
#define G4C_KERN_DISPATCH_8    (1u << 0)  /* FS */
#define G4C_KERN_DISPATCH_16   (1u << 1)  /* FS */
#define G4C_KERN_USES_KILL     (1u << 2)  /* FS */
#define G4C_KERN_USES_SRC_DEPTH (1u << 3) /* FS */
#define G4C_KERN_USES_SRC_W    (1u << 4)  /* FS */
#define G4C_KERN_USES_OMASK    (1u << 5)  /* FS */
#define G4C_KERN_DUAL_SRC_BLEND (1u << 6) /* FS */
#define G4C_KERN_USE_ALT_MODE  (1u << 7)  /* VS/FS: prog_data->base.use_alt_mode */
#define G4C_KERN_USES_VERTEXID (1u << 8)  /* VS */
#define G4C_KERN_USES_INSTANCEID (1u << 9) /* VS */
#define G4C_KERN_USES_FIRSTVERTEX (1u << 10) /* VS */
#define G4C_KERN_USES_BASEINSTANCE (1u << 11) /* VS */
#define G4C_KERN_USES_DRAWID   (1u << 12) /* VS */
#define G4C_KERN_USES_IS_INDEXED (1u << 13) /* VS */
#define G4C_KERN_HAS_UBO_PULL  (1u << 14) /* VS/FS */
#define G4C_KERN_SPILLS        (1u << 15) /* scratch in use (total_scratch > 0) */

/* The serialised prog_data fields the replay needs (design 6.2), one
 * structure for all stages; a field not defined for the stage is 0.
 * Source of each field: elk_compiler.h at the pinned commit.
 */
struct g4c_kern {
   uint32_t stage;              /* G4C_STAGE_* */
   uint32_t flags;              /* G4C_KERN_* */
   /* Program bytes exactly as uploaded to the kernel BO (compacted G45
    * code; an FS buffer holds the SIMD8 program at 0 and the SIMD16
    * program at prog_offset_16).
    */
   uint32_t code_offset, code_size;
   /* The variant key the driver looked the kernel up with: for CLIP and
    * SF the struct elk_clip_prog_key / elk_sf_prog_key bytes as passed to
    * elk; for VS and FS the driver's struct g4vk_vs_key / g4vk_fs_key
    * (g4vk_private.h), which begin with the struct elk_vs_prog_key /
    * elk_fs_prog_key passed to elk, followed by the driver's own lowering
    * state.  Pinned-commit layouts; the reader only prints it.
    */
   uint32_t key_offset, key_size;
   /* prog_data->param[], nr_params uint32 values (VS/FS). */
   uint32_t param_offset, nr_params;

   /* All stages */
   uint32_t program_size;       /* prog_data program_size / variant program_size */
   uint32_t dispatch_grf_start_reg; /* VS/FS: base.dispatch_grf_start_reg; CLIP 1; SF 3 (unit state values) */
   uint32_t curb_read_length;   /* VS/FS: base.curb_read_length; CLIP: curb_read_length */
   uint32_t urb_read_length;    /* VS/CLIP/SF */
   uint32_t total_grf;          /* VS/CLIP/SF: total_grf (registers) */
   uint32_t total_scratch;      /* VS/FS: base.total_scratch (bytes) */
   uint32_t binding_table_size; /* entries the driver programmed for the stage */

   /* FS (struct elk_fs_prog_data) */
   uint32_t dispatch_grf_start_reg_16;
   uint32_t prog_offset_16;
   uint32_t reg_blocks_8, reg_blocks_16; /* as encoded by elk (blocks of 16 - 1) */
   uint32_t num_varying_inputs;
   uint32_t computed_depth_mode;  /* enum elk_pixel_shader_computed_depth_mode */
   uint32_t color_outputs_written;
   uint32_t barycentric_interp_modes;
   uint32_t flat_inputs;
   uint32_t inputs_lo, inputs_hi;
   /* urb_setup[]: int32 values, count entries (VARYING_SLOT_MAX of the
    * build); -1 = slot not read.
    */
   uint32_t urb_setup_offset, urb_setup_count;
   /* urb_setup_attribs[]: uint8 values, count entries. */
   uint32_t urb_setup_attribs_offset, urb_setup_attribs_count;

   /* VS (struct elk_vs_prog_data / elk_vue_prog_data) */
   uint32_t inputs_read_lo, inputs_read_hi;
   uint32_t nr_attribute_slots;
   uint32_t clip_distance_mask, cull_distance_mask;
   uint32_t urb_entry_size;     /* VS/SF */

   /* VUE map: VS output map (stage VS), the map the FS/CLIP/SF variant was
    * compiled against (other stages).
    */
   uint32_t vue_slots_valid_lo, vue_slots_valid_hi;
   uint32_t vue_layout;         /* enum intel_vue_layout */
   uint32_t vue_num_slots;
   /* slot_to_varying[] and varying_to_slot[]: int8 values. */
   uint32_t vue_slot_to_varying_offset, vue_slot_to_varying_count;
   uint32_t vue_varying_to_slot_offset, vue_varying_to_slot_count;

   /* CLIP (struct elk_clip_prog_data) */
   uint32_t clip_mode;          /* enum elk_clip_mode */
};

/* ---- UNIT (one per stage present) -------------------------------------- */

/* g4c_unit.flags */
#define G4C_UNIT_FP_ALT          (1u << 0)  /* FloatingPointMode = Alternate */
#define G4C_UNIT_SPF             (1u << 1)  /* SingleProgramFlow */
#define G4C_UNIT_ENABLE          (1u << 2)  /* VS Enable / WM ThreadDispatchEnable */
#define G4C_UNIT_WM_DISPATCH_8   (1u << 3)
#define G4C_UNIT_WM_DISPATCH_16  (1u << 4)
#define G4C_UNIT_WM_DISPATCH_32  (1u << 5)
#define G4C_UNIT_WM_KILL         (1u << 6)  /* PixelShaderKillsPixel */
#define G4C_UNIT_WM_COMPUTED_DEPTH (1u << 7)
#define G4C_UNIT_WM_SRC_DEPTH    (1u << 8)  /* PixelShaderUsesSourceDepth */
#define G4C_UNIT_WM_EARLY_DEPTH  (1u << 9)
#define G4C_UNIT_WM_DEPTH_OFFSET (1u << 10) /* GlobalDepthOffsetEnable */
#define G4C_UNIT_CLIP_GUARDBAND  (1u << 11)
#define G4C_UNIT_CLIP_VP_XY      (1u << 12)
#define G4C_UNIT_CLIP_VP_Z       (1u << 13)
#define G4C_UNIT_CLIP_API_D3D    (1u << 14)
#define G4C_UNIT_CLIP_NEG_W      (1u << 15)
#define G4C_UNIT_SF_VIEWPORT_TRANSFORM (1u << 16)
#define G4C_UNIT_SF_SCISSOR      (1u << 17)
#define G4C_UNIT_SF_FRONT_CCW    (1u << 18) /* FrontWinding = 1 */

/* The fields of VS/CLIP/SF/WM unit state that shape the payload, as the
 * driver programmed them (genX_draw.c emit_*_unit), decoded to plain
 * units.  A field not defined for the stage is 0.
 */
struct g4c_unit {
   uint32_t stage;              /* G4C_STAGE_* */
   uint32_t flags;              /* G4C_UNIT_* */
   uint32_t grf_count;          /* registers: (GRFRegisterCount + 1) * 16 */
   uint32_t dispatch_grf_start_reg; /* DispatchGRFStartRegisterFor{URBData,ConstantSetupData0} */
   uint32_t curbe_read_offset;  /* ConstantURBEntryReadOffset as programmed */
   uint32_t curbe_read_length;  /* ConstantURBEntryReadLength (registers) */
   uint32_t urb_read_offset;    /* VertexURBEntryReadOffset / SetupURBEntryReadOffset */
   uint32_t urb_read_length;    /* VertexURBEntryReadLength / SetupURBEntryReadLength */
   uint32_t urb_entries;        /* NumberofURBEntries */
   uint32_t urb_entry_alloc_size; /* URBEntryAllocationSize + 1 (512-bit rows) */
   uint32_t max_threads;        /* MaximumNumberofThreads + 1 */
   uint32_t binding_table_entries;
   uint32_t sampler_count;      /* as programmed (WM: groups of 4) */
   uint32_t scratch_per_thread; /* bytes, 0 = none */
   /* WM */
   uint32_t ksp0_simd_width;    /* elk_wm_state_simd_width_for_ksp(wm, 0) */
   uint32_t depth_coef_urb_read_offset;
   uint32_t iz_lookup;          /* elk_fs_prog_key iz_lookup bits (ELK_WM_IZ_*) */
   uint32_t depth_offset_constant, depth_offset_scale; /* float bits */
   /* CLIP */
   uint32_t clip_mode;          /* ClipMode as programmed */
   uint32_t userclip_enable_mask; /* UserClipDistanceClipTestEnableBitmask */
   uint32_t nr_userclip;        /* key nr_userclip */
   /* SF */
   uint32_t cull_mode;          /* CullMode as programmed */
   uint32_t provoking_vertex;   /* bits 1:0 tri strip/list, 3:2 tri fan, 5:4 line */
   uint32_t line_width, point_width; /* float bits */
   uint32_t dest_origin_bias_x, dest_origin_bias_y; /* float bits */
};

/* ---- CURB (zero or one) ------------------------------------------------ */

/* The CONSTANT_BUFFER contents as packed for the draw (VS parameters,
 * clip planes, FS parameters).  Offsets in 256-bit registers from the start
 * of the data, as genX_draw.c's curbe layout computed them.
 */
struct g4c_curb {
   uint32_t total_regs;         /* data size / 32 */
   uint32_t vs_start, clip_start, wm_start; /* registers */
   uint32_t vs_regs, clip_regs, wm_regs;
   uint32_t data_offset, data_size; /* bytes, data_size = 32 * total_regs */
};

/* ---- VERT (zero or one; absent when TRUNCATED) ------------------------- */

/* One VERTEX_ELEMENT_STATE as programmed, including the driver's extra
 * elements (vertex/instance id through component control, draw
 * parameters from an internal buffer).
 */
#define G4C_VE_COMPONENT_NOSTORE    0
#define G4C_VE_COMPONENT_STORE_SRC  1
#define G4C_VE_COMPONENT_STORE_0    2
#define G4C_VE_COMPONENT_STORE_1_FP 3
#define G4C_VE_COMPONENT_STORE_1_INT 4
#define G4C_VE_COMPONENT_STORE_VID  5
#define G4C_VE_COMPONENT_STORE_IID  6

struct g4c_vertex_element {
   uint32_t buffer_index;       /* VertexBufferIndex */
   uint32_t valid;
   uint32_t isl_format;         /* SourceElementFormat (enum isl_format) */
   uint32_t pipe_format;        /* the same format as enum pipe_format */
   uint32_t source_offset;      /* SourceElementOffset, bytes */
   uint32_t component[4];       /* hardware Component Control 0-3 values (G4C_VE_COMPONENT_* equal them) */
   uint32_t dest_offset;        /* DestinationElementOffset (dwords) */
};

/* One VERTEX_BUFFER_STATE and the bytes the draw can reach. */
struct g4c_vertex_buffer {
   uint32_t index;              /* VertexBufferIndex */
   uint32_t pitch;              /* BufferPitch, bytes */
   uint32_t instanced;          /* 0 = per vertex, 1 = per instance */
   uint32_t step_rate;          /* InstanceDataStepRate */
   uint32_t max_index;          /* MaxIndex as programmed */
   /* data[0] is buffer byte base_offset (the start address of the
    * programmed range plus base_offset).
    */
   uint32_t base_offset;
   uint32_t data_offset, data_size;
};

struct g4c_vert {
   uint32_t topology;           /* VkPrimitiveTopology */
   uint32_t hw_topology;        /* 3DPRIMITIVE PrimitiveTopologyType */
   uint32_t vertex_count;       /* VertexCountPerInstance */
   uint32_t instance_count;
   uint32_t start_vertex;       /* StartVertexLocation */
   uint32_t start_instance;
   int32_t base_vertex;         /* BaseVertexLocation (indexed) */
   uint32_t index_size;         /* 0 (not indexed), 1, 2, 4 bytes */
   uint32_t primitive_restart;  /* 0/1 */
   uint32_t restart_index;
   uint32_t num_elements, elements_offset; /* struct g4c_vertex_element[] */
   uint32_t num_buffers, buffers_offset;   /* struct g4c_vertex_buffer[] */
   /* Index bytes the draw reads, starting at the first index. */
   uint32_t index_offset, index_data_size;
};

/* ---- SURF (tier 2, P7; zero or more, one per binding-table entry) ------ */

#define G4C_SURF_NULL    0
#define G4C_SURF_BUFFER  1
#define G4C_SURF_IMAGE   2
#define G4C_SURF_RT      3              /* render target slot */

/* g4c_surf.flags */
#define G4C_SURF_CONTENTS_ABSENT (1u << 0) /* tiled on hardware: bytes not recorded */

struct g4c_surf {
   uint32_t stage;              /* G4C_STAGE_* */
   uint32_t bt_index;           /* binding table entry */
   uint32_t kind;               /* G4C_SURF_* */
   uint32_t flags;
   uint32_t isl_format;         /* SURFACE_STATE SurfaceFormat */
   uint32_t vk_format;          /* VkFormat of the view, 0 for buffers */
   uint32_t dim;                /* SURFTYPE_* as programmed */
   uint32_t width, height, depth; /* as programmed + 1 (elements) */
   uint32_t levels;             /* MIPCountLOD + 1 */
   uint32_t min_lod;            /* SurfaceMinLOD */
   uint32_t array_base;         /* MinimumArrayElement */
   uint32_t pitch;              /* bytes, of the recorded (linear) data */
   uint32_t hw_tiling;          /* tiling of the real surface (0 linear, 1 X, 2 Y) */
   uint32_t cube_face_enables;
   /* Recorded bytes, always linear (detiled by the capture), all levels
    * and layers in isl's layout for a linear surface of these parameters;
    * buffers: the range from the surface base.
    */
   uint32_t data_offset, data_size;
};

/* ---- SAMP (tier 2, P7; zero or more) ----------------------------------- */

struct g4c_samp {
   uint32_t stage;
   uint32_t index;              /* sampler state index */
   uint32_t dw[4];              /* SAMPLER_STATE as packed */
   uint32_t border[4];          /* border colour as programmed (float or int bits) */
   uint32_t border_is_int;
};

/* ---- RAST (exactly one) ------------------------------------------------ */

#define G4C_MAX_RT 8

struct g4c_rt {
   uint32_t vk_format;          /* VkFormat of the attachment view */
   uint32_t isl_format;         /* as programmed */
   uint32_t width, height;
   uint32_t samples;            /* API sample count (4x = supersampled) */
   uint32_t write_mask;         /* VkColorComponentFlags */
   uint32_t blend_enable;
   uint32_t src_color, dst_color, color_op;   /* VkBlendFactor / VkBlendOp */
   uint32_t src_alpha, dst_alpha, alpha_op;
};

struct g4c_rast {
   uint32_t viewport[6];        /* x, y, width, height, minDepth, maxDepth (float bits) */
   int32_t scissor[4];          /* x, y, width, height */
   uint32_t draw_rect[4];       /* DRAWING_RECTANGLE xmin, ymin, xmax, ymax */
   uint32_t cull_mode;          /* VkCullModeFlags */
   uint32_t front_face;         /* VkFrontFace */
   uint32_t polygon_mode;       /* VkPolygonMode */
   uint32_t depth_bias_enable;
   uint32_t depth_bias[3];      /* constant, clamp, slope (float bits) */
   uint32_t depth_test, depth_write, depth_compare; /* VkCompareOp */
   uint32_t depth_format;       /* VkFormat, 0 = none */
   uint32_t stencil_test;
   uint32_t stencil_front[7];   /* fail, pass, depthFail, compare, compareMask, writeMask, reference */
   uint32_t stencil_back[7];
   uint32_t logic_op_enable, logic_op; /* VkLogicOp */
   uint32_t blend_constants[4]; /* float bits */
   uint32_t samples;            /* rasterization samples */
   uint32_t num_rt;
   struct g4c_rt rt[G4C_MAX_RT];
};

/* ---- NOTE (zero or one) ------------------------------------------------- */

/* Payload: UTF-8 text, size bytes, not NUL-terminated: G4VK_CAPTURE_NOTE,
 * then (if refused) a newline and "refused: <reason>".
 */

/* ---- size checks ------------------------------------------------------- */

#if !defined(__cplusplus)
_Static_assert(sizeof(struct g4c_chunk) == 8, "g4c_chunk");
_Static_assert(sizeof(struct g4c_head) == 88, "g4c_head");
_Static_assert(sizeof(struct g4c_kern) % 4 == 0, "g4c_kern");
_Static_assert(sizeof(struct g4c_unit) % 4 == 0, "g4c_unit");
_Static_assert(sizeof(struct g4c_vertex_element) == 40, "g4c_vertex_element");
_Static_assert(sizeof(struct g4c_vertex_buffer) == 32, "g4c_vertex_buffer");
_Static_assert(sizeof(struct g4c_rt) == 52, "g4c_rt");
#endif

#endif /* G4SIM_CAPTURE_FORMAT_H */

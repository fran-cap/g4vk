/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * The per-variant texture lowering of g4vk_nir_tex.c and the key it reads.
 * Self-contained (NIR and the Vulkan headers only), so that the
 * lowering-equivalence harness (driver/harness/texemu/, toolchain
 * texemu.sh) can compile the same file into lavapipe and execute the
 * lowered shaders there.
 */

#ifndef G4VK_NIR_TEX_H
#define G4VK_NIR_TEX_H

#include <stdbool.h>
#include <stdint.h>

#include "nir.h"

/* Slots of struct g4vk_tex_key (checked in g4vk_private.h): ELK_MAX_SAMPLERS
 * binding-table indices; G4VK_MAX_SAMPLER_SLOTS sampler key slots (one per
 * sampler of the application, shared by its SAMPLER_STATE entries of every
 * lookup class); G4VK_MAX_STAGE_SAMPLERS SAMPLER_STATE entries (a texture
 * instruction's sampler_index).
 */
#define G4VK_TEX_KEY_SLOTS     32
#define G4VK_TEX_KEY_LOD_SLOTS 16
#define G4VK_TEX_KEY_ENTRIES   96

/* Driver texture state of a variant key: G4VK_IB_SAMPLER_* and G4VK_TS_*
 * by sampler key slot, G4VK_IB_TEX_* and G4VK_TX_* by binding-table index.
 * (Not in elk's gfx6_gather_wa: that is a PACKED enum, one byte.)
 */
struct g4vk_tex_key {
   uint32_t samp[G4VK_TEX_KEY_LOD_SLOTS];
   uint32_t tex[G4VK_TEX_KEY_SLOTS];
   /* G4VK_SHADER_TEX_EMU: mipLodBias, minLod, maxLod by sampler key slot. */
   float lod[G4VK_TEX_KEY_LOD_SLOTS][3];
   /* The key slot of each sampler index: 0 for "the sampler index is its
    * key slot" (the harness, whose sampler indices are below
    * G4VK_TEX_KEY_LOD_SLOTS), else slot + 1, or 0xff for none (the
    * driver's internal sampler).  The driver fills it from the shader's
    * bind map on its copy of the key for the lowering only; the hashed
    * variant key keeps it zero.
    */
   uint8_t entry_slot[G4VK_TEX_KEY_ENTRIES];
};

/* Key slot of sampler index @index in @gk, -1 for none. */
static inline int
g4vk_tex_key_slot(const struct g4vk_tex_key *gk, uint32_t index)
{
   if (index >= G4VK_TEX_KEY_ENTRIES)
      return -1;
   const uint8_t s = gk->entry_slot[index];
   if (s == 0)
      return index < G4VK_TEX_KEY_LOD_SLOTS ? (int)index : -1;
   return s == 0xff || s - 1u >= G4VK_TEX_KEY_LOD_SLOTS ? -1 : (int)s - 1;
}

/* Integer border colours in the shader (genX_draw.c texture_key,
 * g4vk_shader.c apply_int_border), carried in struct g4vk_tex_key (until
 * M5b part 2 in elk's gfx6_gather_wa[], a one-byte PACKED enum that
 * dropped the texture bits, so the substitution never ran).  Per sampler
 * index: the CLAMP_TO_BORDER axes and the border colour; per texture
 * (binding-table) index: integer format and channel count.
 */
#define G4VK_IB_SAMPLER_AXES      0x7       /* bit c: axis c clamps to border */
#define G4VK_IB_SAMPLER_KIND_SHIFT 3        /* 0 transparent black, 1 opaque
                                             * black, 2 opaque white */
#define G4VK_IB_SAMPLER_VALID     (1u << 5)
#define G4VK_IB_TEX_CHANNELS_SHIFT 16       /* 1-4 */
#define G4VK_IB_TEX_INT           (1u << 20)
/* For shaders with G4VK_SHADER_TEX_EMU (g4vk_nir_tex.c), per sampler index:
 * compare op, filters, address modes (3 bits per axis); per texture index:
 * a UNORM depth format (Dref clamped), and the channel count above for
 * every format.
 */
#define G4VK_TS_CMP_OP_SHIFT      6         /* VkCompareOp */
#define G4VK_TS_MAG_LINEAR        (1u << 10)  /* magFilter LINEAR */
#define G4VK_TS_MIN_LINEAR        (1u << 11)  /* minFilter LINEAR */
#define G4VK_TS_MIP_LINEAR        (1u << 12)  /* mipmapMode LINEAR */
#define G4VK_TS_VALID             (1u << 13)
#define G4VK_TX_DEPTH_UNORM       (1u << 19)
#define G4VK_TS_WRAP_SHIFT        21        /* VkSamplerAddressMode u, v, w */
/* The view's base level is not a power of two on an axis its type
 * addresses (1D: width; 2D, cube and arrays: width, height; 3D: all three).
 */
#define G4VK_TX_NPOT              (1u << 28)
#define G4VK_TX_CUBE_BASE         (1u << 29)  /* native cube view, base level > 0 */
#define G4VK_TX_CUBE_ARRAY        (1u << 30)  /* cube view sampled as 2D array */
#define G4VK_TX_DEPTH             (1u << 31)  /* depth/stencil view: (D, 0, 0, 1) */

/* g4vk_nir_lower_tex_emu() flags. */
/* nir_lower_idiv on what the lowering creates (the driver: elk's Gen4
 * math box is wrong for a uniform first operand).
 */
#define G4VK_TEX_EMU_LOWER_IDIV   (1u << 0)
/* Filtered cube lookups always take the software (ld) path instead of the
 * hardware filter inside a face, and wrapped explicit-LOD lookups
 * (lower_npot_wrap) take it for every pixel and also on power-of-two views
 * (G4VK_DEBUG=cubesoft, the harness).
 */
#define G4VK_TEX_EMU_CUBE_SOFT    (1u << 1)
/* The wrap-edge filter (lower_npot_wrap) rounds its texel weights to the
 * device's subTexelPrecisionBits and its level weight to
 * mipmapPrecisionBits (both G4VK_TEX_EMU_WEIGHT_BITS, g4vk_device.c).  The
 * explicit-LOD verifier of the CTS accepts only weights on that grid
 * (hw-int14: exact weights fell between two grid steps).  The driver sets
 * it; the harness does not (lavapipe reports 8 bits).
 */
#define G4VK_TEX_EMU_QUANTIZE     (1u << 2)
#define G4VK_TEX_EMU_WEIGHT_BITS  4

/* A lookup that g4vk_nir_tex.c lower_npot_wrap may filter in the shader
 * (with the sampler and view state of the variant): textureLod (LOD not
 * constant 0) or textureGrad of a float 1D/2D/3D texture or 1D/2D array,
 * no depth compare.  Such shaders are keyed (G4VK_SHADER_TEX_EMU).
 */
static inline bool
g4vk_tex_is_npot_wrap_candidate(const nir_tex_instr *tex)
{
   if ((tex->sampler_dim != GLSL_SAMPLER_DIM_1D &&
        tex->sampler_dim != GLSL_SAMPLER_DIM_2D &&
        tex->sampler_dim != GLSL_SAMPLER_DIM_3D) || tex->is_shadow ||
       nir_alu_type_get_base_type(tex->dest_type) != nir_type_float)
      return false;
   if (tex->op == nir_texop_txd)
      return true;
   if (tex->op != nir_texop_txl)
      return false;
   const int i = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   return !(i >= 0 && nir_src_is_const(tex->src[i].src) &&
            nir_src_as_float(tex->src[i].src) == 0.0f);
}

/* Lowers the texture operations Gen4 has no message for (see
 * g4vk_nir_tex.c), with @swizzles (elk's key swizzles by binding-table
 * index, G4VK_TEX_KEY_SLOTS entries, NULL for none) and @gk.  NULL, or
 * what the sampler state does not allow.
 */
const char *g4vk_nir_lower_tex_emu(nir_shader *nir, const uint16_t *swizzles,
                                   const struct g4vk_tex_key *gk,
                                   uint32_t flags);

#endif

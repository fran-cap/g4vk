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

/* Slots of struct g4vk_tex_key: ELK_MAX_SAMPLERS binding-table / sampler
 * indices, and G4VK_MAX_STAGE_SAMPLERS for the LOD parameters (checked in
 * g4vk_private.h).
 */
#define G4VK_TEX_KEY_SLOTS     32
#define G4VK_TEX_KEY_LOD_SLOTS 16

/* Driver texture state of a variant key: G4VK_IB_SAMPLER_* and G4VK_TS_*
 * by sampler index, G4VK_IB_TEX_* and G4VK_TX_* by binding-table index.
 * (Not in elk's gfx6_gather_wa: that is a PACKED enum, one byte.)
 */
struct g4vk_tex_key {
   uint32_t samp[G4VK_TEX_KEY_SLOTS];
   uint32_t tex[G4VK_TEX_KEY_SLOTS];
   /* G4VK_SHADER_TEX_EMU: mipLodBias, minLod, maxLod by sampler index. */
   float lod[G4VK_TEX_KEY_LOD_SLOTS][3];
};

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
#define G4VK_TX_CUBE_BASE         (1u << 29)  /* native cube view, base level > 0 */
#define G4VK_TX_CUBE_ARRAY        (1u << 30)  /* cube view sampled as 2D array */
#define G4VK_TX_DEPTH             (1u << 31)  /* depth/stencil view: (D, 0, 0, 1) */

/* g4vk_nir_lower_tex_emu() flags. */
/* nir_lower_idiv on what the lowering creates (the driver: elk's Gen4
 * math box is wrong for a uniform first operand).
 */
#define G4VK_TEX_EMU_LOWER_IDIV   (1u << 0)
/* Filtered cube lookups always take the software (ld) path instead of the
 * hardware filter inside a face (G4VK_DEBUG=cubesoft, the harness).
 */
#define G4VK_TEX_EMU_CUBE_SOFT    (1u << 1)

/* Lowers the texture operations Gen4 has no message for (see
 * g4vk_nir_tex.c), with @swizzles (elk's key swizzles by binding-table
 * index, G4VK_TEX_KEY_SLOTS entries, NULL for none) and @gk.  NULL, or
 * what the sampler state does not allow.
 */
const char *g4vk_nir_lower_tex_emu(nir_shader *nir, const uint16_t *swizzles,
                                   const struct g4vk_tex_key *gk,
                                   uint32_t flags);

#endif

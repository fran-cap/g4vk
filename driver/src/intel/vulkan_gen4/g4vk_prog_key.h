/*
 * Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * The inputs of a draw's programs and the variant keys made from them.
 *
 * Two steps, so that the program cache cannot miss an input:
 *
 *  1. The inputs are gathered into struct g4vk_prog_inputs, from the command
 *     buffer, the draw state and the descriptors
 *     (genX_draw_programs.c gather_inputs).
 *  2. The g4vk_prog_*_key() functions build the VS, FS, CLIP and SF keys from
 *     that struct, and from the prog_data of the variants the earlier keys
 *     selected.  They see no command buffer, draw state or descriptor.
 *
 * The program cache compares what step 1 gathered (struct g4vk_prog_sig and
 * the descriptor words).  A key that needs one more input can only get it
 * through a new field here, which is then compared as well.
 *
 * Nothing here depends on the hardware generation or on a command buffer:
 * the keys can be built wherever the inputs are known.
 */

#ifndef G4VK_PROG_KEY_H
#define G4VK_PROG_KEY_H

#include "compiler/elk/elk_compiler.h"

#include "g4vk_private.h"

enum g4vk_prog_stage {
   G4VK_PROG_VS,
   G4VK_PROG_FS,
   G4VK_PROG_STAGES,
};

/* Upper bound of the descriptor words of both stages.  More than
 * G4VK_PROG_DESC_WORDS are gathered and drawn with, but not cached.
 */
#define G4VK_PROG_MAX_DESC_WORDS \
   (G4VK_PROG_STAGES * (G4VK_MAX_STAGE_SURFACES + G4VK_MAX_SAMPLER_SLOTS))

/* Everything the keys of a draw are made from, besides what is immutable for
 * the life of a shader (its NIR info and bind map, reached through sig.vs and
 * sig.fs and identified by their serials).
 *
 * Compared by the program cache: @sig, and @ndesc words of @desc.  The words
 * are, for the VS and then the FS, one per texture or input attachment slot
 * (g4vk_next_key_texture; g4vk_prog_texture_word) and then one per sampler
 * key slot (g4vk_next_key_sampler): the serial of the sampler, 0 for none.
 * With sig.internal_tex there are none.
 *
 * Not compared, because the compared part determines them: @desc_start (the
 * shaders) and @samp (the samplers' serials; a sampler's key never changes).
 *
 * Only @sig is zeroed.  Of the arrays, only the words and the sampler slots
 * the bind maps use are written; the key builders read the same ones.
 */
struct g4vk_prog_inputs {
   struct g4vk_prog_sig sig;
   uint32_t ndesc;
   uint32_t desc_start[G4VK_PROG_STAGES];
   uint64_t desc[G4VK_PROG_MAX_DESC_WORDS];
   /* By sampler key slot; NULL: no sampler, which adds nothing. */
   const struct g4vk_sampler_key *samp[G4VK_PROG_STAGES][G4VK_MAX_SAMPLER_SLOTS];
};

/* The first surface of @map from @i on that contributes a texture word;
 * surface_count if there is none.
 */
static inline uint32_t
g4vk_next_key_texture(const struct g4vk_bind_map *map, uint32_t i)
{
   while (i < map->surface_count &&
          map->surfaces[i].kind != G4VK_BIND_TEXTURE &&
          map->surfaces[i].kind != G4VK_BIND_INPUT_ATTACHMENT)
      i++;
   return i;
}

/* The key slot of the first sampler entry of @map from *@i on that
 * contributes to the key, with *@i set to it; -1 if there is none.  The
 * entries of one sampler for several dimensionality classes share a slot and
 * count once: @done holds the slots seen, 0 at first.
 */
static inline int
g4vk_next_key_sampler(const struct g4vk_bind_map *map, uint32_t *i,
                      uint32_t *done)
{
   for (; *i < map->sampler_count; (*i)++) {
      const int slot = g4vk_sampler_key_slot(map, *i);
      if (map->samplers[*i].set == G4VK_BIND_SET_INTERNAL || slot < 0 ||
          (*done & (1u << slot)))
         continue;
      *done |= 1u << slot;
      return slot;
   }
   return -1;
}

/* What a view contributes, by value, so that views of the same format and
 * swizzle compare equal: the swizzle and the bits for shaders with (@emu) or
 * without G4VK_SHADER_TEX_EMU.  0: nothing.
 */
#define G4VK_PROG_TEXTURE_WORD_VALID (1ull << 63)

static inline uint64_t
g4vk_prog_texture_word(const struct g4vk_view_key *key, bool emu)
{
   /* (An unsupported format is refused by the surface packing.) */
   if (!key->valid)
      return 0;
   return G4VK_PROG_TEXTURE_WORD_VALID | (uint64_t)key->swizzle << 32 |
          (emu ? key->tex_emu : key->tex);
}

void g4vk_prog_vs_key(const struct g4vk_prog_inputs *in,
                      struct g4vk_vs_key *key);

/* @vue_map: of the VS variant the VS key selects. */
void g4vk_prog_fs_key(const struct g4vk_prog_inputs *in,
                      const struct intel_vue_map *vue_map,
                      struct g4vk_fs_key *key);

/* Turns @key into that of the variant that discards by the clip distances
 * @clip_distance_mask, for a VUE too large for the CLIP kernel.
 */
void g4vk_prog_fs_key_clip_discard(struct g4vk_fs_key *key,
                                   uint8_t clip_distance_mask);

/* @view_volume_only: the FS clips the clip distances by discard. */
void g4vk_prog_clip_key(const struct g4vk_prog_inputs *in,
                        const struct elk_vs_prog_data *vs_pd,
                        const struct elk_fs_prog_data *fs_pd,
                        bool view_volume_only,
                        struct elk_clip_prog_key *key);

void g4vk_prog_sf_key(const struct g4vk_prog_inputs *in,
                      const struct elk_vs_prog_data *vs_pd,
                      const struct elk_fs_prog_data *fs_pd,
                      struct elk_sf_prog_key *key);

#endif /* G4VK_PROG_KEY_H */

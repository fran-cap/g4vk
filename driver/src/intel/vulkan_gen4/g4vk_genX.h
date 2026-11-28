/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Per-generation entry points, included once per generation with genX()
 * defined (see g4vk_private.h and genxml/gen_macros.h), as hasvk does with
 * anv_genX.h.  No include guard on purpose.
 */

struct g4vk_cmd_buffer;
struct g4vk_batch_bo;
struct g4vk_image;

/* Called when recording starts.  Gen4 keeps no usable state between
 * batches (docs/research/04 section 2, docs/research/07 E3): the 3D state a
 * command needs is emitted in the same command buffer, lazily, by the
 * first command that needs it (genX_draw.c).
 */
void genX(cmd_buffer_begin_batch)(struct g4vk_cmd_buffer *cmd);

/* Terminates the command buffer: MI_BATCH_BUFFER_END, QWord padded. */
void genX(cmd_buffer_end_batch)(struct g4vk_cmd_buffer *cmd);

/* Writes MI_BATCH_BUFFER_START at the end of @from, jumping to the start of
 * @to, QWord padded.  @from must have G4VK_BATCH_RESERVED bytes free.
 */
void genX(batch_bo_chain)(struct g4vk_cmd_buffer *cmd,
                          struct g4vk_batch_bo *from,
                          struct g4vk_batch_bo *to);

/* Fills @map with MI_BATCH_BUFFER_END + MI_NOOP; returns the byte length. */
uint32_t genX(emit_trivial_batch)(uint32_t *map);

/* vkCmdPipelineBarrier2: a full MI_FLUSH plus the texture cache
 * invalidation; also used by the driver's own render-then-sample paths
 * (resolves, blits, depth/stencil copies).
 */
void genX(cmd_buffer_emit_barrier)(struct g4vk_cmd_buffer *cmd);

/* genX_draw.c */
struct g4vk_draw {
   uint32_t vertex_count;     /* vertices or indices per instance */
   uint32_t instance_count;
   uint32_t first;            /* first vertex, or first index */
   uint32_t first_instance;
   int32_t vertex_offset;     /* indexed draws only */
   bool indexed;
};

void genX(cmd_buffer_draw)(struct g4vk_cmd_buffer *cmd,
                           const struct g4vk_draw *draw);

/* MI_FLUSH + PIPELINE_SELECT(3D) and the per-command-buffer 3D state,
 * unless already emitted in this command buffer or segment: for 3D
 * commands recorded outside a draw (query PIPE_CONTROLs).
 */
void genX(cmd_buffer_ensure_render_context)(struct g4vk_cmd_buffer *cmd);

/* vkCmdDraw(Indexed)Indirect(Count): @count commands (the maximum, for
 * the Count variants), @stride bytes apart, at @offset in @bo; with
 * @count_bo, only the first as many as the uint32 at @count_offset there
 * (else @count_bo is NULL and @count_offset UINT64_MAX).  Read at submit
 * time by genX(host_op_indirect_draw).
 */
void genX(cmd_buffer_draw_indirect)(struct g4vk_cmd_buffer *cmd,
                                    struct g4vk_bo *bo, uint64_t offset,
                                    uint32_t count, uint32_t stride,
                                    bool indexed, struct g4vk_bo *count_bo,
                                    uint64_t count_offset);
void genX(host_op_indirect_draw)(const struct g4vk_host_op *op);

/* What a clear draw writes: the colour attachments in color_rts (all to
 * @color) and/or the depth and stencil aspects of the depth/stencil
 * attachment.  In a multiview rendering every view of the view mask is
 * cleared; otherwise layers base_layer .. base_layer + layer_count - 1
 * (layer_count 0 is 1).
 */
struct g4vk_clear_params {
   uint32_t color_rts;
   VkClearColorValue color;
   VkImageAspectFlags ds_aspects;
   float depth;
   uint32_t stencil;
   uint32_t base_layer, layer_count;
};

/* Clears @rects of the current rendering with a driver draw (no blorp on
 * Gen4).
 */
void genX(cmd_buffer_clear)(struct g4vk_cmd_buffer *cmd,
                            const struct g4vk_clear_params *c,
                            uint32_t rect_count, const VkRect2D *rects);

/* Depth/stencil copy draws (genX_draw.c, used by genX_blt.c): @temp is
 * a linear single-level 2D image of an integer format.  read: temp =
 * (texel of @src level/layer at temp coords + @offset, as @raw) >> shift &
 * mask.  write: depth of @rect in @dst (level 0, layer 0) from the temp
 * texel at the same position minus rect.offset.
 */
/* At the end (or suspension) of a rendering: the depth layers redirected
 * to layer-0 temporaries (computed depth, genX_draw.c) copied back.
 */
void genX(cmd_buffer_ds_redirect_end)(struct g4vk_cmd_buffer *cmd);

/* Resolves @area (logical pixels of the source, at the same place in the
 * destination) of layer @src_layer of 4-sample @src into @dst.
 */
void genX(cmd_buffer_resolve)(struct g4vk_cmd_buffer *cmd,
                              struct g4vk_image *src, VkFormat src_format,
                              uint32_t src_layer, VkOffset2D src_offset,
                              struct g4vk_image *dst, VkFormat dst_format,
                              uint32_t dst_level, uint32_t dst_layer,
                              VkRect2D dst_rect, bool sample_zero);
void genX(cmd_buffer_ds_read)(struct g4vk_cmd_buffer *cmd,
                              const struct g4vk_image *src,
                              enum isl_format raw, uint32_t level,
                              uint32_t layer, VkOffset2D offset,
                              uint32_t mask, uint32_t shift,
                              struct g4vk_image *temp, VkFormat temp_format);
void genX(cmd_buffer_ds_write)(struct g4vk_cmd_buffer *cmd,
                               struct g4vk_image *dst, uint32_t level,
                               uint32_t layer, VkRect2D rect,
                               const struct g4vk_image *temp,
                               enum isl_format raw, uint32_t mask,
                               float scale, bool bitcast);
/* Stencil upload from an R8_UINT @temp (texel (0,0) at @rect.offset): the
 * rect's stencil is cleared, then each of the 8 bit planes is written by a
 * pass whose FS discards where the bit is 0 and whose stencil write mask
 * is that bit (a Gen4 FS cannot output stencil).
 */
void genX(cmd_buffer_stencil_write)(struct g4vk_cmd_buffer *cmd,
                                    struct g4vk_image *dst, uint32_t level,
                                    uint32_t layer, VkRect2D rect,
                                    const struct g4vk_image *temp);

/* A PIPE_CONTROL post-sync write to @bo at @offset: PS_DEPTH_COUNT (with
 * a depth stall) if @depth_count, else the 64-bit @imm (g4vk_query.c).
 */
void genX(cmd_buffer_query_write)(struct g4vk_cmd_buffer *cmd,
                                  struct g4vk_bo *bo, uint32_t offset,
                                  bool depth_count, uint64_t imm);

/* A PIPE_CONTROL post-sync write of the 64-bit TIMESTAMP register to @bo
 * at @offset, after an MI_FLUSH if @flush (g4vk_query.c).
 */
void genX(cmd_buffer_query_timestamp)(struct g4vk_cmd_buffer *cmd,
                                      struct g4vk_bo *bo, uint32_t offset,
                                      bool flush);

/* genX_blt.c: copies on the BLT commands of the render ring. */
void genX(cmd_buffer_copy_buffer)(struct g4vk_cmd_buffer *cmd,
                                  struct g4vk_bo *src, uint64_t src_offset,
                                  struct g4vk_bo *dst, uint64_t dst_offset,
                                  uint64_t size);
void genX(cmd_buffer_fill_buffer)(struct g4vk_cmd_buffer *cmd,
                                  struct g4vk_bo *dst, uint64_t offset,
                                  uint64_t size, uint32_t data);
void genX(cmd_buffer_update_buffer)(struct g4vk_cmd_buffer *cmd,
                                    struct g4vk_bo *dst, uint64_t offset,
                                    uint64_t size, const void *data);
/* vkCmdClearColorImage range of a non-renderable colour format (BLT). */
void genX(cmd_buffer_clear_color_blt)(struct g4vk_cmd_buffer *cmd,
                                      struct g4vk_image *image,
                                      const VkClearColorValue *color,
                                      const VkImageSubresourceRange *range);
/* G4VK_DEBUG=xbltclear (experiment): the load-op clear of a whole colour
 * attachment level (@layer_count layers from @layer, seen as @format) with
 * XY_COLOR_BLT.  False, with nothing emitted, where the BLT cannot express
 * it (the caller then draws the clear).
 */
bool genX(cmd_buffer_clear_attachment_blt)(struct g4vk_cmd_buffer *cmd,
                                           struct g4vk_image *image,
                                           VkFormat format, uint32_t level,
                                           uint32_t layer,
                                           uint32_t layer_count,
                                           const VkClearColorValue *color);
/* @to_image: buffer -> image, else image -> buffer. */
void genX(cmd_buffer_copy_buffer_image)(struct g4vk_cmd_buffer *cmd,
                                        struct g4vk_bo *buffer_bo,
                                        uint64_t buffer_offset,
                                        struct g4vk_image *image,
                                        const VkBufferImageCopy2 *region,
                                        bool to_image);
void genX(cmd_buffer_copy_image)(struct g4vk_cmd_buffer *cmd,
                                 struct g4vk_image *src,
                                 struct g4vk_image *dst,
                                 const VkImageCopy2 *region);
/* vkCmdCopyImage2 region of an uncompressed colour format as 1:1 nearest
 * blits of raw UINT views, for images the BLT cannot address (pitch).
 * False if the formats do not allow it (nothing recorded).
 */
bool genX(cmd_buffer_copy_image_draw)(struct g4vk_cmd_buffer *cmd,
                                      struct g4vk_image *src,
                                      struct g4vk_image *dst,
                                      const VkImageCopy2 *region);
/* vkCmdBlitImage2, one region: a textured rect per destination layer or
 * 3D slice (nearest source slice in Z), with the sampler's filter.
 */
void genX(cmd_buffer_blit_image)(struct g4vk_cmd_buffer *cmd,
                                 struct g4vk_image *src,
                                 struct g4vk_image *dst,
                                 const VkImageBlit2 *region,
                                 VkFilter filter);

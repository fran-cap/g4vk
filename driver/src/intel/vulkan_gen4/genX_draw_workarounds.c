/* Copyright © 2026 g4vk contributors
 * SPDX-License-Identifier: MIT
 *
 * What some application draws need done before them, because the hardware
 * cannot do it as asked: vertex strides above the pitch field, computed
 * depth into a layer or level other than 0, and samples of several faces or
 * levels of a native cube image.
 */

#include "genX_draw_internal.h"

#include "vk_command_pool.h"

/* ------------------------------------------------------------------------
 * Vertex strides above the pitch field (STATUS open item 12)
 *
 * VERTEX_BUFFER_STATE.BufferPitch is U11 (PRM V2), maxVertexInputBindingStride
 * is 2048 (the Vulkan 1.1 minimum).  A binding of stride 2048 is repacked
 * for each draw: a CPU job (it runs at submit time, after every GPU command
 * recorded before the draw) copies the attributes of the binding that the
 * draw fetches into a temporary buffer of a legal stride (the attributes
 * packed at 4-byte aligned offsets, at most 16 x 16 bytes), and the draw
 * reads that buffer with the attribute offsets rebased.  Row r of the
 * temporary is vertex (or instance) index r of the source, so the draw's
 * indices and parameters stay as they are.  The rows copied: the vertex
 * range of a non-indexed draw, the instance range of a per-instance
 * binding, the index range found by scanning the index buffer of an indexed
 * draw, every row of the bound range for indirect draws.  The temporary has
 * a row for every index whose attributes lie inside the bound range, so
 * MaxIndex, and with it robustBufferAccess, is as before; at least two rows,
 * the extra ones zero.  Cost: a batch split per such draw and the copy on
 * the CPU through the write-combined maps.
 * ------------------------------------------------------------------------ */

enum vb_repack_rows {
   VB_ROWS_RANGE,      /* [first, first + count) */
   VB_ROWS_INDICES,    /* the indices of the index buffer range */
   VB_ROWS_ALL,        /* every row of the bound range */
};

struct vb_repack {
   struct g4vk_bo *src, *dst;
   uint64_t src_offset;
   uint32_t src_stride, dst_stride;
   uint32_t rows, alloc_rows;
   uint32_t attr_count;
   struct {
      uint32_t src, dst, size;
   } attr[MESA_VK_MAX_VERTEX_ATTRIBUTES];
   enum vb_repack_rows mode;
   uint32_t first, count;
   struct g4vk_bo *ib;
   uint64_t ib_offset, ib_size;
   uint32_t index_size;
   int32_t vertex_offset;
   bool restart;
   bool check;
};

static uint32_t
vb_read_index(const struct vb_repack *j, const uint8_t *p, uint64_t i)
{
   switch (j->index_size) {
   case 1: return p[i];
   case 2: { uint16_t v; memcpy(&v, p + 2 * i, 2); return v; }
   default: { uint32_t v; memcpy(&v, p + 4 * i, 4); return v; }
   }
}

/* The indices of an indexed draw that fetch row @row of the binding, as an
 * int64 (an index plus the vertex offset), or -1 for a restart index.
 */
static int64_t
vb_index_row(const struct vb_repack *j, const uint8_t *p, uint64_t i)
{
   const uint32_t v = vb_read_index(j, p, i);
   const uint32_t restart = j->index_size == 1 ? 0xff :
                            j->index_size == 2 ? 0xffff : 0xffffffffu;
   if (j->restart && v == restart)
      return -1;
   return (int64_t)v + j->vertex_offset;
}

/* The index buffer range of the draw: its first index, and the number of
 * indices that lie inside the bound index buffer.
 */
static uint64_t
vb_index_count(const struct vb_repack *j, const uint8_t **p)
{
   const uint64_t start = (uint64_t)j->first * j->index_size;
   *p = (const uint8_t *)j->ib->map + j->ib_offset + start;
   if (start >= j->ib_size)
      return 0;
   return MIN2((uint64_t)j->count, (j->ib_size - start) / j->index_size);
}

static void
vb_rows(const struct vb_repack *j, uint64_t *lo, uint64_t *hi)
{
   *lo = 0;
   *hi = j->rows;
   if (j->mode == VB_ROWS_RANGE) {
      *lo = j->first;
      *hi = (uint64_t)j->first + j->count;
   } else if (j->mode == VB_ROWS_INDICES) {
      const uint8_t *p;
      const uint64_t n = vb_index_count(j, &p);
      int64_t min = INT64_MAX, max = -1;
      for (uint64_t i = 0; i < n; i++) {
         const int64_t r = vb_index_row(j, p, i);
         if (r < 0)
            continue;
         min = MIN2(min, r);
         max = MAX2(max, r);
      }
      *lo = max < 0 ? 0 : (uint64_t)min;
      *hi = max < 0 ? 0 : (uint64_t)max + 1;
   }
   *hi = MIN2(*hi, (uint64_t)j->rows);
   *lo = MIN2(*lo, *hi);
}

static void
vb_copy_row(const struct vb_repack *j, uint64_t r)
{
   const uint8_t *src = (const uint8_t *)j->src->map + j->src_offset +
                        r * j->src_stride;
   uint8_t *dst = (uint8_t *)j->dst->map + r * j->dst_stride;
   for (uint32_t a = 0; a < j->attr_count; a++)
      memcpy(dst + j->attr[a].dst, src + j->attr[a].src, j->attr[a].size);
}

/* G4VK_DEBUG=checkrepack: every row the draw fetches (each index of an
 * indexed draw, found again from the index buffer) compared with the
 * source attribute it stands for.
 */
static void
vb_check(const struct vb_repack *j)
{
   uint64_t fetched = 0, bad = 0;
   const uint8_t *p = NULL;
   const uint64_t n = j->mode == VB_ROWS_INDICES ? vb_index_count(j, &p) :
                      j->mode == VB_ROWS_RANGE ? j->count : j->rows;
   for (uint64_t i = 0; i < n; i++) {
      const int64_t r = j->mode == VB_ROWS_INDICES ? vb_index_row(j, p, i) :
                        j->mode == VB_ROWS_RANGE ? (int64_t)j->first + (int64_t)i :
                        (int64_t)i;
      if (r < 0 || r >= j->rows)
         continue;
      fetched++;
      const uint8_t *src = (const uint8_t *)j->src->map + j->src_offset +
                           (uint64_t)r * j->src_stride;
      const uint8_t *dst = (const uint8_t *)j->dst->map +
                           (uint64_t)r * j->dst_stride;
      for (uint32_t a = 0; a < j->attr_count; a++) {
         if (memcmp(dst + j->attr[a].dst, src + j->attr[a].src,
                    j->attr[a].size) != 0)
            bad++;
      }
   }
   /* The rows past the source's are zero. */
   uint64_t tail_bad = 0;
   for (uint64_t b = (uint64_t)j->rows * j->dst_stride;
        b < (uint64_t)j->alloc_rows * j->dst_stride; b++)
      tail_bad += ((const uint8_t *)j->dst->map)[b] != 0;
   mesa_log(bad || tail_bad ? MESA_LOG_ERROR : MESA_LOG_INFO, MESA_LOG_TAG,
      "g4vk: checkrepack: stride %u -> %u, %u attributes, %u rows, "
      "%" PRIu64 " fetches checked, %" PRIu64 " attribute mismatches, "
      "%" PRIu64 " nonzero tail bytes", j->src_stride, j->dst_stride,
      j->attr_count, j->rows, fetched, bad, tail_bad);
}

static VkResult
vb_repack_execute(struct g4vk_device *device, void *data)
{
   const struct vb_repack *j = data;
   if (j->alloc_rows > j->rows) {
      memset((uint8_t *)j->dst->map + (uint64_t)j->rows * j->dst_stride, 0,
             (uint64_t)(j->alloc_rows - j->rows) * j->dst_stride);
   }
   uint64_t lo, hi;
   vb_rows(j, &lo, &hi);
   for (uint64_t r = lo; r < hi; r++)
      vb_copy_row(j, r);
   if (unlikely(j->check))
      vb_check(j);
   return VK_SUCCESS;
}

static void
vb_repack_destroy(struct g4vk_device *device, void *data)
{
   vk_free(&device->vk.alloc, data);
}

/* vb_repack for a draw state with such a binding. */
const struct draw_state *
genX(vb_repack_bindings)(struct g4vk_cmd_buffer *cmd,
                         const struct draw_state *ds,
                         const struct g4vk_draw *draw, struct draw_state *out)
{
   uint32_t todo = 0;
   u_foreach_bit(a, ds->attribs_valid) {
      const uint32_t b = ds->ve[a].binding;
      if (ds->vb[b].stride > VB_PITCH_MAX && ds->vb[b].bo != NULL)
         todo |= BITFIELD_BIT(b);
   }
   if (likely(todo == 0))
      return ds;

   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   *out = *ds;
   u_foreach_bit(b, todo) {
      const struct draw_vb *vb = &ds->vb[b];
      struct vb_repack *j = vk_zalloc(&device->vk.alloc, sizeof(*j), 8,
                                      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (j == NULL) {
         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         return NULL;
      }
      uint32_t packed = 0, src_end = 0;
      u_foreach_bit(a, ds->attribs_valid) {
         if (ds->ve[a].binding != b)
            continue;
         const uint32_t size = isl_format_get_layout(ds->ve[a].format)->bpb / 8;
         j->attr[j->attr_count].src = ds->ve[a].offset;
         j->attr[j->attr_count].dst = packed;
         j->attr[j->attr_count].size = size;
         j->attr_count++;
         out->ve[a].offset = packed;
         packed += align(size, 4);
         src_end = MAX2(src_end, ds->ve[a].offset + size);
      }
      j->src = vb->bo;
      j->src_offset = vb->offset;
      j->src_stride = vb->stride;
      j->dst_stride = MAX2(packed, 4);
      const uint64_t rows = vb->size >= src_end ?
         (vb->size - src_end) / vb->stride + 1 : 0;
      j->rows = (uint32_t)MIN2(rows, UINT32_MAX / j->dst_stride);
      j->alloc_rows = MAX2(j->rows, 2);
      j->check = (g4vk_debug & G4VK_DEBUG_CHECKREPACK) != 0;
      if (draw == NULL) {
         j->mode = VB_ROWS_ALL;
      } else if (vb->per_instance) {
         j->mode = VB_ROWS_RANGE;
         j->first = draw->first_instance;
         j->count = draw->instance_count;
      } else if (draw->indexed) {
         const struct g4vk_ib_binding *ib = &cmd->state.ib;
         j->mode = VB_ROWS_INDICES;
         j->first = draw->first;
         j->count = draw->vertex_count;
         j->ib = ib->bo;
         j->ib_offset = ib->offset;
         j->ib_size = ib->size;
         j->index_size = ib->type == VK_INDEX_TYPE_UINT8_KHR ? 1 :
                         ib->type == VK_INDEX_TYPE_UINT16 ? 2 : 4;
         j->vertex_offset = draw->vertex_offset;
         j->restart = ds->primitive_restart;
      } else {
         j->mode = VB_ROWS_RANGE;
         j->first = draw->first;
         j->count = draw->vertex_count;
      }

      VkResult result = g4vk_bo_map(device, j->src);
      if (result == VK_SUCCESS && j->mode == VB_ROWS_INDICES) {
         result = j->ib == NULL ? VK_ERROR_UNKNOWN : g4vk_bo_map(device, j->ib);
      }
      j->dst = result == VK_SUCCESS ?
         g4vk_cmd_buffer_temp_bo(cmd, (uint64_t)j->alloc_rows * j->dst_stride) :
         NULL;
      if (j->dst != NULL)
         result = g4vk_bo_map(device, j->dst);
      if (result != VK_SUCCESS || j->dst == NULL) {
         if (j->mode == VB_ROWS_INDICES && j->ib == NULL)
            refuse(cmd, "an indexed draw without an index buffer");
         else if (result != VK_SUCCESS)
            vk_command_buffer_set_error(&cmd->vk, result);
         vk_free(&device->vk.alloc, j);
         return NULL;
      }

      out->vb[b] = (struct draw_vb) {
         .bo = j->dst,
         .offset = 0,
         .size = (uint64_t)j->alloc_rows * j->dst_stride,
         .stride = j->dst_stride,
         .per_instance = vb->per_instance,
      };
      const struct g4vk_cpu_job job = {
         .execute = vb_repack_execute,
         .destroy = vb_repack_destroy,
         .data = j,
      };
      if (!g4vk_cmd_buffer_add_cpu_job(cmd, &job))
         return NULL;
      g4vk_stat_cmd(cmd, vb_repacks, 1);
   }
   /* What the batch holds now is the repacked state: the next draw runs
    * every group (it repacks again, or reads the bindings as bound).
    */
   cmd->state.dirty |= G4VK_DIRTY_ALL;
   return out;
}

/* ------------------------------------------------------------------------
 * Computed depth into a layer or level other than 0 (STATUS open item 16)
 *
 * An application pixel shader computing depth into a depth surface at
 * Minimum Array Element or LOD other than 0 hung the G45 (measured, see
 * emit_wm_unit); at layer 0 of level 0 it does not, and neither does the
 * driver's internal depth write (ds_write) at layers 1-15 and LODs 1-6.  So
 * before the first such draw of a rendering, the attachment's layer (per
 * view in multiview) is copied into a single-level, single-layer
 * temporary of the level's size (render area only; depth, and stencil when
 * the rendering has a stencil attachment) through the depth/stencil copy
 * path (ds_read + ds_write and the stencil passes, genX_blt.c), and every
 * later draw and clear of that layer in the rendering goes to the
 * temporary (emit_framebuffer).  The rendering's end or suspension copies
 * it back the same way (genX(cmd_buffer_ds_redirect_end)); a resumed
 * rendering redirects again at its first such draw.  Cost: two copies per
 * rendering and layer that has such draws.  Load-op clears happened in the
 * real layer before the copy in; vkCmdClearAttachments after it clear the
 * temporary.  4-sample attachments: the temporary is a 4-sample image
 * (its 2W x 2H surface).  Input attachments read the real layer, which
 * equals the temporary while depth writes are off (the only way a pass may
 * read the depth attachment it renders to).
 * ------------------------------------------------------------------------ */

/* A single-level, single-layer depth/stencil image like level @level of
 * @real, on a temporary BO of @cmd.
 */
static struct g4vk_image *
ds_temp_create(struct g4vk_cmd_buffer *cmd, const struct g4vk_image *real,
               uint32_t level)
{
   struct g4vk_device *device = g4vk_cmd_buffer_device(cmd);
   struct g4vk_image *t = vk_zalloc(&cmd->vk.pool->alloc, sizeof(*t), 8,
                                    VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (t == NULL ||
       !g4vk_dynarray_push(&cmd->temp_images, struct g4vk_image *, t)) {
      if (t != NULL)
         vk_free(&cmd->vk.pool->alloc, t);
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return NULL;
   }
   const struct isl_surf_init_info info = {
      .dim = ISL_SURF_DIM_2D,
      .format = real->surf.format,
      .width = u_minify(real->surf.logical_level0_px.width, level),
      .height = u_minify(real->surf.logical_level0_px.height, level),
      .depth = 1,
      .levels = 1,
      .array_len = 1,
      .samples = 1,
      .usage = real->surf.usage,
      .tiling_flags = 1u << real->surf.tiling,
   };
   if (!isl_surf_init_s(&device->physical->isl_dev, &t->surf, &info)) {
      refuse(cmd, "a depth/stencil temporary ISL cannot lay out");
      return NULL;
   }
   t->bo = g4vk_cmd_buffer_temp_bo(cmd, t->surf.size_B);
   if (t->bo == NULL)
      return NULL;
   t->offset = 0;
   t->vk.image_type = VK_IMAGE_TYPE_2D;
   t->vk.format = real->vk.format;
   t->vk.aspects = real->vk.aspects;
   t->vk.usage = real->vk.usage;
   t->vk.samples = real->vk.samples;
   t->vk.extent = vk_image_mip_level_extent(&real->vk, level);
   t->vk.extent.depth = 1;
   t->vk.mip_levels = 1;
   t->vk.array_layers = 1;
   return t;
}

/* Copies the render area of depth layer @layer of the current rendering
 * between the attachment and @temp (@in: into the temporary).  The draws of
 * the copy leave the rendering as it is (meta_begin).
 */
static void
ds_redirect_copy(struct g4vk_cmd_buffer *cmd, struct g4vk_image *temp,
                 uint32_t layer, bool in)
{
   const struct g4vk_rendering *r = &cmd->state.rendering;
   struct g4vk_image *real = r->ds.image;
   VkImageAspectFlags aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
   if (r->has_stencil && vk_format_has_stencil(real->vk.format))
      aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
   const VkExtent3D ext = vk_image_mip_level_extent(&real->vk, r->ds.level);
   const int32_t x0 = MAX2(r->area.offset.x, 0);
   const int32_t y0 = MAX2(r->area.offset.y, 0);
   const int64_t x1 = MIN2((int64_t)r->area.offset.x + r->area.extent.width,
                           (int64_t)ext.width);
   const int64_t y1 = MIN2((int64_t)r->area.offset.y + r->area.extent.height,
                           (int64_t)ext.height);
   if (x1 <= x0 || y1 <= y0)
      return;
   const VkImageCopy2 region = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2,
      .srcSubresource = {
         .aspectMask = aspects,
         .mipLevel = in ? r->ds.level : 0,
         .baseArrayLayer = in ? layer : 0,
         .layerCount = 1,
      },
      .srcOffset = { x0, y0, 0 },
      .dstSubresource = {
         .aspectMask = aspects,
         .mipLevel = in ? 0 : r->ds.level,
         .baseArrayLayer = in ? 0 : layer,
         .layerCount = 1,
      },
      .dstOffset = { x0, y0, 0 },
      .extent = { (uint32_t)(x1 - x0), (uint32_t)(y1 - y0), 1 },
   };
   /* The rendering so far reaches memory and the sampler sees it. */
   genX(cmd_buffer_emit_barrier)(cmd);
   genX(cmd_buffer_copy_image)(cmd, in ? real : temp, in ? temp : real,
                               &region);
   genX(cmd_buffer_emit_barrier)(cmd);
}

/* The depth layer the next application draw renders to (attachment layer
 * plus layer offset) is redirected if the bound pixel shader computes
 * depth and the layer or level is not 0 (and not a face of a cube-layout
 * image, which is reached through tile offsets).  False on failure.
 */
bool
genX(ds_redirect_begin)(struct g4vk_cmd_buffer *cmd)
{
   struct g4vk_rendering *r = &cmd->state.rendering;
   const struct g4vk_shader *fs = cmd->state.fs;
   if (r->ds.image == NULL || !r->has_depth || fs == NULL ||
       !(fs->nir->info.outputs_written & BITFIELD64_BIT(FRAG_RESULT_DEPTH)) ||
       unlikely(g4vk_debug & G4VK_DEBUG_XDEPTHLAYER))
      return true;
   const uint32_t layer = r->ds.layer + r->layer_offset;
   if ((r->ds.level == 0 && layer == 0) ||
       r->ds.image->surf.dim_layout == ISL_DIM_LAYOUT_GFX4_3D ||
       ds_redirect_temp(r, layer) != NULL)
      return true;
   if (r->ds_redirect_count == ARRAY_SIZE(r->ds_redirect)) {
      /* Not reachable: one layer per view, maxMultiviewViewCount views. */
      refuse(cmd, "a pixel shader computing depth into more depth layers "
                  "than views");
      return false;
   }

   struct g4vk_image *temp = ds_temp_create(cmd, r->ds.image, r->ds.level);
   if (temp == NULL)
      return false;
   ds_redirect_copy(cmd, temp, layer, true);
   r->ds_redirect[r->ds_redirect_count].layer = layer;
   r->ds_redirect[r->ds_redirect_count].temp = temp;
   r->ds_redirect_count++;
   /* Another depth buffer. */
   cmd->state.fb_emitted = false;
   cmd->state.dirty |= G4VK_DIRTY_ALL;
   g4vk_stat_cmd(cmd, ds_redirects, 1);
   return !vk_command_buffer_has_error(&cmd->vk);
}

/* ------------------------------------------------------------------------
 * Shadow copies
 *
 * A 2D or 2D-array view of several faces or levels of a native cube image
 * (struct g4vk_image_view::shadowed) samples the image's 2D-array shadow.
 * Before an application draw whose VS or FS reads such a view, the image is
 * copied into the shadow with the BLT (every level and face: XY_SRC_COPY_BLT
 * per face and level, genX(cmd_buffer_copy_image), whose draw fallback for
 * wide pitches leaves the pass's rendering alone too), between barriers that
 * flush the render cache before and invalidate the texture cache after.
 * The copy is skipped when the same command buffer copied the image since
 * the last barrier or rendering begin/end (state.shadow_epoch): valid
 * usage orders every write of an image before such a read with one of
 * those.  Draws without such a view pay one atomic read
 * (device->shadow_views).  Cost when it triggers: the image's size in BLT
 * bandwidth plus two full barriers per draw-and-epoch, and every state group
 * of the draw again.
 * ------------------------------------------------------------------------ */

static bool
shadow_synced(const struct g4vk_cmd_buffer *cmd, const struct g4vk_image *image)
{
   util_dynarray_foreach(&cmd->shadow_synced, struct g4vk_shadow_sync, s) {
      if (s->image == image && s->epoch == cmd->state.shadow_epoch)
         return true;
   }
   return false;
}

static bool
shadow_copy(struct g4vk_cmd_buffer *cmd, struct g4vk_image *image)
{
   struct g4vk_image shadow;
   g4vk_image_shadow_alias(image, &shadow);
   /* The barriers of the copy order no application write. */
   const uint32_t epoch = cmd->state.shadow_epoch;
   genX(cmd_buffer_emit_barrier)(cmd);
   for (uint32_t l = 0; l < image->vk.mip_levels; l++) {
      const VkExtent3D ext = vk_image_mip_level_extent(&image->vk, l);
      const VkImageCopy2 region = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2,
         .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, 0,
                             image->vk.array_layers },
         .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, l, 0,
                             image->vk.array_layers },
         .extent = { ext.width, ext.height, 1 },
      };
      genX(cmd_buffer_copy_image)(cmd, image, &shadow, &region);
      if (vk_command_buffer_has_error(&cmd->vk))
         return false;
   }
   genX(cmd_buffer_emit_barrier)(cmd);
   cmd->state.shadow_epoch = epoch;
   const struct g4vk_shadow_sync s = {
      .image = image,
      .epoch = epoch,
   };
   if (!g4vk_dynarray_push(&cmd->shadow_synced, struct g4vk_shadow_sync, s)) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return false;
   }
   return true;
}

/* The shadow copies the next application draw needs.  False on failure. */
bool
genX(shadow_sync_draw)(struct g4vk_cmd_buffer *cmd)
{
   if (likely(p_atomic_read(&g4vk_cmd_buffer_device(cmd)->shadow_views) == 0))
      return true;
   const struct g4vk_shader *stages[2] = { cmd->state.vs, cmd->state.fs };
   bool copied = false;
   for (uint32_t s = 0; s < 2; s++) {
      if (stages[s] == NULL)
         continue;
      const struct g4vk_bind_map *map = &stages[s]->bind;
      for (uint32_t i = 0; i < map->surface_count; i++) {
         const struct g4vk_bind_entry *e = &map->surfaces[i];
         if (e->kind != G4VK_BIND_TEXTURE || e->set >= G4VK_MAX_SETS)
            continue;
         /* (A set that is not bound is refused by the draw itself.) */
         const struct g4vk_descriptor_set *set = cmd->state.desc.sets[e->set];
         if (set == NULL || e->binding >= set->layout->binding_count)
            continue;
         const struct g4vk_descriptor_set_binding_layout *bl =
            &set->layout->bindings[e->binding];
         if (e->element >= bl->descriptor_count)
            continue;
         const struct g4vk_image_view *view =
            set->descriptors[bl->descriptor_index + e->element].image.image_view;
         if (view == NULL || !view->shadowed)
            continue;
         struct g4vk_image *image =
            container_of(view->vk.image, struct g4vk_image, vk);
         if (shadow_synced(cmd, image))
            continue;
         if (!shadow_copy(cmd, image))
            return false;
         copied = true;
      }
   }
   if (copied) {
      /* Conservative after BLTs alone, which change no 3D state (a draw
       * fallback has marked both already, meta_end).
       */
      cmd->state.fb_emitted = false;
      cmd->state.dirty |= G4VK_DIRTY_ALL;
   }
   return true;
}

void
genX(cmd_buffer_ds_redirect_end)(struct g4vk_cmd_buffer *cmd)
{
   struct g4vk_rendering *r = &cmd->state.rendering;
   for (uint32_t i = 0; i < r->ds_redirect_count; i++) {
      ds_redirect_copy(cmd, r->ds_redirect[i].temp, r->ds_redirect[i].layer,
                       false);
   }
   /* The attachment's own layers again: another depth buffer. */
   r->ds_redirect_count = 0;
   cmd->state.fb_emitted = false;
   cmd->state.dirty |= G4VK_DIRTY_ALL;
}

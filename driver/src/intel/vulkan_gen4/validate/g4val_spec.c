/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0.  intel_spec wrappers, field handles and their self-test
 * (g4val_spec.h).
 */

#include "g4val_spec.h"

#include <assert.h>
#include <stdlib.h>

#include "decoder/intel_decoder.h"
#include "dev/intel_device_info.h"
#include "util/hash_table.h"
#include "util/macros.h"

#define G4VAL_GM45_PCI_ID 0x2a42

/* Number of whitelisted genxml commands (the first groups). */
#define G4VAL_GROUP_CMD_COUNT (G4VAL_CMD_COUNT - G4VAL_CMD_FIRST_GENXML)
static_assert(G4VAL_GROUP_CMD_COUNT + G4VAL_STRUCT_COUNT == G4VAL_GROUP_COUNT,
              "groups are the whitelisted commands, then the structs");

static const char *const cmd_names[G4VAL_CMD_COUNT] = {
   [G4VAL_CMD_UNKNOWN] = "UNKNOWN",
   [G4VAL_CMD_MI_NOOP] = "MI_NOOP",
   [G4VAL_CMD_MI_BATCH_BUFFER_END] = "MI_BATCH_BUFFER_END",
   [G4VAL_CMD_MI_BATCH_BUFFER_START] = "MI_BATCH_BUFFER_START",
#define G4VAL_X(id, name) [G4VAL_CMD_##id] = name,
   G4VAL_CMD_LIST(G4VAL_X)
#undef G4VAL_X
};

static const char *const struct_names[G4VAL_STRUCT_COUNT] = {
#define G4VAL_X(id, name) [G4VAL_STRUCT_##id] = name,
   G4VAL_STRUCT_LIST(G4VAL_X)
#undef G4VAL_X
};

static const char *const group_names[G4VAL_GROUP_COUNT] = {
#define G4VAL_X(id, name) [G4VAL_GROUP_##id] = name,
   G4VAL_CMD_LIST(G4VAL_X)
   G4VAL_STRUCT_LIST(G4VAL_X)
#undef G4VAL_X
};

static const struct {
   uint8_t group;
   const char *name;
   const char *ident;
} field_defs[G4VAL_FIELD_COUNT] = {
#define G4VAL_FIELD(group, ident, name) \
   [G4VAL_F_##group##_##ident] = { G4VAL_GROUP_##group, name, #group "." #ident },
#include "g4val_fields.def"
#undef G4VAL_FIELD
};

const char *
g4val_cmd_name(enum g4val_cmd cmd)
{
   return (unsigned)cmd < G4VAL_CMD_COUNT ? cmd_names[cmd] : "INVALID";
}

const char *
g4val_struct_name(enum g4val_struct s)
{
   return (unsigned)s < G4VAL_STRUCT_COUNT ? struct_names[s] : "INVALID";
}

const char *
g4val_group_name(enum g4val_group g)
{
   return (unsigned)g < G4VAL_GROUP_COUNT ? group_names[g] : "INVALID";
}

static const struct intel_group *
group_of(const struct g4val_spec *spec, uint32_t group)
{
   if (group < G4VAL_GROUP_CMD_COUNT)
      return spec->cmd_group[G4VAL_CMD_FIRST_GENXML + group];
   return spec->struct_group[group - G4VAL_GROUP_CMD_COUNT];
}

static uint8_t
convert_type(const struct intel_field *f)
{
   switch (f->type.kind) {
   case INTEL_TYPE_INT:     return G4VAL_TYPE_INT;
   case INTEL_TYPE_UINT:    return G4VAL_TYPE_UINT;
   case INTEL_TYPE_BOOL:    return G4VAL_TYPE_BOOL;
   case INTEL_TYPE_FLOAT:   return G4VAL_TYPE_FLOAT;
   case INTEL_TYPE_ADDRESS: return G4VAL_TYPE_ADDRESS;
   case INTEL_TYPE_OFFSET:  return G4VAL_TYPE_OFFSET;
   case INTEL_TYPE_STRUCT:  return G4VAL_TYPE_STRUCT;
   case INTEL_TYPE_UFIXED:  return G4VAL_TYPE_UFIXED;
   case INTEL_TYPE_SFIXED:  return G4VAL_TYPE_SFIXED;
   case INTEL_TYPE_MBO:     return G4VAL_TYPE_MBO;
   case INTEL_TYPE_MBZ:     return G4VAL_TYPE_MBZ;
   case INTEL_TYPE_ENUM:    return G4VAL_TYPE_ENUM;
   default:                 return G4VAL_TYPE_UNKNOWN;
   }
}

static uint32_t
bit_mask(uint32_t lo, uint32_t hi)
{
   return (hi >= 31 ? ~0u : ((1u << (hi + 1)) - 1)) & ~((1u << lo) - 1);
}

/* Every ADDRESS and OFFSET field at the top level of @g. */
static void
build_ptr_list(const struct intel_group *g, struct g4val_ptr_list *list)
{
   list->count = 0;
   for (const struct intel_field *f = g->fields; f != NULL; f = f->next) {
      if (f->array != NULL)
         continue;
      if (f->type.kind != INTEL_TYPE_ADDRESS && f->type.kind != INTEL_TYPE_OFFSET)
         continue;
      for (int start = f->start; start <= f->end && list->count < G4VAL_MAX_PTRS;) {
         const int dword = start / 32;
         const int end = MIN2(f->end, dword * 32 + 31);
         list->ptr[list->count].dword = (uint16_t)dword;
         list->ptr[list->count].mask = bit_mask(start % 32, end % 32);
         list->ptr[list->count].name = f->name;
         list->count++;
         start = end + 1;
      }
   }
}

struct g4val_spec *
g4val_spec_load(uint32_t pci_id, char *err, size_t err_size)
{
   if (pci_id == 0)
      pci_id = G4VAL_GM45_PCI_ID;

   struct intel_device_info devinfo;
   if (!intel_get_device_info_from_pci_id((int)pci_id, &devinfo)) {
      snprintf(err, err_size, "unknown PCI id 0x%04x", pci_id);
      return NULL;
   }
   if (devinfo.verx10 != 45) {
      snprintf(err, err_size, "PCI id 0x%04x is Gfx %u.%u, not 4.5", pci_id,
               devinfo.verx10 / 10, devinfo.verx10 % 10);
      return NULL;
   }

   struct g4val_spec *spec = calloc(1, sizeof(*spec));
   if (spec == NULL) {
      snprintf(err, err_size, "out of memory");
      return NULL;
   }
   spec->pci_id = pci_id;
   spec->verx10 = devinfo.verx10;
   spec->spec = intel_spec_load(&devinfo);
   if (spec->spec == NULL) {
      snprintf(err, err_size, "intel_spec_load failed for Gfx %u",
               devinfo.verx10);
      free(spec);
      return NULL;
   }

   for (unsigned c = G4VAL_CMD_FIRST_GENXML; c < G4VAL_CMD_COUNT; c++) {
      struct hash_entry *e =
         _mesa_hash_table_search(spec->spec->commands, cmd_names[c]);
      if (e == NULL) {
         snprintf(err, err_size, "genxml has no command %s", cmd_names[c]);
         g4val_spec_destroy(spec);
         return NULL;
      }
      spec->cmd_group[c] = e->data;
      build_ptr_list(spec->cmd_group[c], &spec->cmd_ptrs[c]);
   }
   for (unsigned s = 0; s < G4VAL_STRUCT_COUNT; s++) {
      spec->struct_group[s] = intel_spec_find_struct(spec->spec, struct_names[s]);
      if (spec->struct_group[s] == NULL) {
         snprintf(err, err_size, "genxml has no struct %s", struct_names[s]);
         g4val_spec_destroy(spec);
         return NULL;
      }
      spec->struct_length[s] = spec->struct_group[s]->dw_length;
      build_ptr_list(spec->struct_group[s], &spec->struct_ptrs[s]);
   }

   for (unsigned i = 0; i < G4VAL_FIELD_COUNT; i++) {
      const struct intel_group *g = group_of(spec, field_defs[i].group);
      const struct intel_field *f =
         intel_group_find_field((struct intel_group *)g, field_defs[i].name);
      if (f == NULL) {
         snprintf(err, err_size, "genxml %s has no field \"%s\" (%s)",
                  group_names[field_defs[i].group], field_defs[i].name,
                  field_defs[i].ident);
         g4val_spec_destroy(spec);
         return NULL;
      }
      const int dword = f->start / 32;
      const int hi = f->end - dword * 32;
      if (f->end < f->start || hi > 63 || f->end - f->start + 1 > 64) {
         snprintf(err, err_size, "field %s.%s has unsupported bits %d..%d",
                  group_names[field_defs[i].group], field_defs[i].name,
                  f->start, f->end);
         g4val_spec_destroy(spec);
         return NULL;
      }
      spec->field[i] = (struct g4val_field) {
         .dword = (uint16_t)dword,
         .lo = (uint8_t)(f->start % 32),
         .hi = (uint8_t)hi,
         .type = convert_type(f),
         .group = field_defs[i].group,
         .name = field_defs[i].name,
      };
   }
   return spec;
}

void
g4val_spec_destroy(struct g4val_spec *spec)
{
   if (spec == NULL)
      return;
   if (spec->spec != NULL)
      intel_spec_destroy(spec->spec);
   free(spec);
}

enum g4val_cmd
g4val_spec_decode(const struct g4val_spec *spec, const uint32_t *p,
                  uint32_t avail, struct g4val_decoded *out)
{
   memset(out, 0, sizeof(*out));
   out->cmd = G4VAL_CMD_UNKNOWN;
   if (avail == 0)
      return out->cmd;

   const uint32_t h = p[0];
   if (G4VAL_CMD_TYPE(h) == 0) {
      switch (G4VAL_MI_OPCODE(h)) {
      case G4VAL_MI_OPCODE_NOOP:
         out->cmd = G4VAL_CMD_MI_NOOP;
         out->length = out->expected_length = 1;
         break;
      case G4VAL_MI_OPCODE_BBE:
         out->cmd = G4VAL_CMD_MI_BATCH_BUFFER_END;
         out->length = out->expected_length = 1;
         break;
      case G4VAL_MI_OPCODE_BBS:
         out->cmd = G4VAL_CMD_MI_BATCH_BUFFER_START;
         out->length = (h & G4VAL_MI_BBS_LENGTH_MASK) + 2;
         out->expected_length = 2;
         break;
      default:
         break;
      }
      if (out->cmd != G4VAL_CMD_UNKNOWN) {
         out->name = cmd_names[out->cmd];
         out->whitelisted = true;
         return out->cmd;
      }
   }

   const struct intel_group *g =
      intel_spec_find_instruction(spec->spec, INTEL_ENGINE_CLASS_RENDER, p);
   const int len = intel_group_get_length(g, p);
   out->length = len > 0 ? (uint32_t)len : 0;
   if (g == NULL)
      return out->cmd;

   out->group = g;
   out->name = g->name;
   out->expected_length = g->dw_length;
   for (unsigned c = G4VAL_CMD_FIRST_GENXML; c < G4VAL_CMD_COUNT; c++) {
      if (spec->cmd_group[c] == g) {
         out->cmd = (enum g4val_cmd)c;
         out->whitelisted = true;
         break;
      }
   }
   return out->cmd;
}

/* ------------------------------------------------------------------------
 * Self-test
 * ------------------------------------------------------------------------ */

#define FAIL(...)                                                            \
   do {                                                                      \
      failures++;                                                            \
      if (log != NULL) {                                                     \
         fprintf(log, "g4val spec: " __VA_ARGS__);                           \
         fputc('\n', log);                                                   \
      }                                                                      \
   } while (0)

/* Layout facts the design relies on (docs/design/batch-validator.md
 * sections 2.2-2.5 and rules C-15, S-*, U-*), checked against the loaded
 * tables: gen45.xml must override gen40.xml where G45 differs.
 */
static const struct {
   uint8_t group;
   uint32_t dwords;
} expected_lengths[] = {
   { G4VAL_GROUP_3DSTATE_DEPTH_BUFFER, 6 },       /* 5 on the 965 */
   { G4VAL_GROUP_3DPRIMITIVE, 6 },
   { G4VAL_GROUP_3DSTATE_PIPELINED_POINTERS, 7 },
   { G4VAL_GROUP_3DSTATE_BINDING_TABLE_POINTERS, 6 },
   { G4VAL_GROUP_STATE_BASE_ADDRESS, 6 },
   { G4VAL_GROUP_URB_FENCE, 3 },
   { G4VAL_GROUP_CS_URB_STATE, 2 },
   { G4VAL_GROUP_CONSTANT_BUFFER, 2 },
   { G4VAL_GROUP_PIPE_CONTROL, 4 },
   { G4VAL_GROUP_XY_SRC_COPY_BLT, 8 },
   { G4VAL_GROUP_XY_COLOR_BLT, 6 },
   { G4VAL_GROUP_VS_STATE, 7 },
   { G4VAL_GROUP_GS_STATE, 7 },
   { G4VAL_GROUP_CLIP_STATE, 11 },
   { G4VAL_GROUP_SF_STATE, 8 },
   { G4VAL_GROUP_WM_STATE, 8 },
   { G4VAL_GROUP_COLOR_CALC_STATE, 8 },
   { G4VAL_GROUP_SF_VIEWPORT, 8 },
   { G4VAL_GROUP_SCISSOR_RECT, 2 },
   { G4VAL_GROUP_CLIP_VIEWPORT, 4 },
   { G4VAL_GROUP_CC_VIEWPORT, 2 },
   { G4VAL_GROUP_RENDER_SURFACE_STATE, 6 },      /* 5 on the 965 */
   { G4VAL_GROUP_SAMPLER_STATE, 4 },
   { G4VAL_GROUP_SAMPLER_BORDER_COLOR_STATE, 12 },
   { G4VAL_GROUP_VERTEX_BUFFER_STATE, 4 },
   { G4VAL_GROUP_VERTEX_ELEMENT_STATE, 2 },
};

/* Pointer fields: the resolver follows them as absolute graphics
 * addresses (ADDRESS) or Surface-State-Base-relative offsets (OFFSET).
 */
static const struct {
   uint16_t field;
   uint8_t type;
} expected_types[] = {
   { G4VAL_F_VS_STATE_KSP, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_GS_STATE_KSP, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_CLIP_STATE_KSP, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_SF_STATE_KSP, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_WM_STATE_KSP0, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_VS_STATE_SCRATCH_BASE, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_WM_STATE_SCRATCH_BASE, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_VS_STATE_SAMPLER_POINTER, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_WM_STATE_SAMPLER_POINTER, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_CLIP_STATE_VIEWPORT_POINTER, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_SF_STATE_VIEWPORT_POINTER, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_COLOR_CALC_STATE_CC_VIEWPORT_POINTER, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_SAMPLER_STATE_BORDER_COLOR_POINTER, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_RENDER_SURFACE_STATE_BASE, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_3DSTATE_DEPTH_BUFFER_BASE, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_CONSTANT_BUFFER_ADDRESS, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_3DSTATE_PIPELINED_POINTERS_VS, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_3DSTATE_PIPELINED_POINTERS_CC, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_VERTEX_BUFFER_STATE_START, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_3DSTATE_INDEX_BUFFER_START, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_3DSTATE_INDEX_BUFFER_END, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_XY_SRC_COPY_BLT_DST_BASE, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_XY_SRC_COPY_BLT_SRC_BASE, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_XY_COLOR_BLT_DST_BASE, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_PIPE_CONTROL_ADDRESS, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_STATE_BASE_ADDRESS_SURFACE_BASE, G4VAL_TYPE_ADDRESS },
   { G4VAL_F_3DSTATE_BINDING_TABLE_POINTERS_VS, G4VAL_TYPE_OFFSET },
   { G4VAL_F_3DSTATE_BINDING_TABLE_POINTERS_PS, G4VAL_TYPE_OFFSET },
   { G4VAL_F_STATE_SIP_SIP, G4VAL_TYPE_OFFSET },
   { G4VAL_F_SF_VIEWPORT_SCISSOR, G4VAL_TYPE_STRUCT },
};

/* The command header genxml describes for @g: every dword-0 default (the
 * opcode bits) plus a DWord Length for @dwords.
 */
static uint32_t
default_header(const struct intel_group *g, uint32_t dwords)
{
   uint32_t h = g->opcode;
   if (g->dword_length_field != NULL) {
      const struct intel_field *f = g->dword_length_field;
      const uint32_t len = dwords - g->bias;
      h |= (len << f->start) & bit_mask(f->start, f->end);
   }
   return h;
}

int
g4val_spec_selftest(const struct g4val_spec *spec, FILE *log)
{
   int failures = 0;

   for (unsigned i = 0; i < G4VAL_FIELD_COUNT; i++) {
      const struct g4val_field *f = &spec->field[i];
      const struct intel_group *g = group_of(spec, f->group);
      const uint32_t len = g->dw_length;
      if (f->name == NULL || strcmp(f->name, field_defs[i].name) != 0)
         FAIL("%s: handle not resolved", field_defs[i].ident);
      if (f->hi < f->lo || f->hi - f->lo + 1 > 64)
         FAIL("%s: bits %u..%u", field_defs[i].ident, f->lo, f->hi);
      if (len != 0 && f->dword * 32u + f->hi >= len * 32u)
         FAIL("%s: dword %u bits %u..%u beyond the %u-dword %s",
              field_defs[i].ident, f->dword, f->lo, f->hi, len, g->name);
      if (f->type == G4VAL_TYPE_UNKNOWN)
         FAIL("%s: unknown type", field_defs[i].ident);
      /* Round trip through the accessors on a pattern. */
      uint32_t dw[64] = { 0 };
      const uint32_t width = (uint32_t)f->hi - f->lo + 1;
      const uint64_t v = 0x5a5a5a5a5a5a5a5aull &
                         (width >= 64 ? ~0ull : (1ull << width) - 1);
      if (f->dword + 2u <= ARRAY_SIZE(dw)) {
         g4val_set(dw, f, v);
         if (g4val_get(dw, f) != v)
            FAIL("%s: set/get mismatch", field_defs[i].ident);
      }
   }

   for (unsigned i = 0; i < ARRAY_SIZE(expected_types); i++) {
      const struct g4val_field *f = &spec->field[expected_types[i].field];
      if (f->type != expected_types[i].type)
         FAIL("%s: type %u, expected %u", field_defs[expected_types[i].field].ident,
              f->type, expected_types[i].type);
   }

   for (unsigned i = 0; i < ARRAY_SIZE(expected_lengths); i++) {
      const struct intel_group *g = group_of(spec, expected_lengths[i].group);
      if (g->dw_length != expected_lengths[i].dwords)
         FAIL("%s: %u dwords, expected %u", g->name, g->dw_length,
              expected_lengths[i].dwords);
   }

   /* Every whitelisted command decodes back from its own header. */
   for (unsigned c = G4VAL_CMD_FIRST_GENXML; c < G4VAL_CMD_COUNT; c++) {
      const struct intel_group *g = spec->cmd_group[c];
      uint32_t dwords = g->dw_length;
      if (dwords == 0) {
         /* Variable length: one entry. */
         dwords = c == G4VAL_CMD_3DSTATE_VERTEX_BUFFERS ? 5 : 3;
      }
      uint32_t p[64] = { 0 };
      p[0] = default_header(g, dwords);
      struct g4val_decoded d;
      g4val_spec_decode(spec, p, dwords, &d);
      if (d.cmd != (enum g4val_cmd)c)
         FAIL("%s: header 0x%08x decodes as %s", cmd_names[c], p[0],
              d.name ? d.name : "nothing");
      else if (d.length != dwords)
         FAIL("%s: length %u, expected %u", cmd_names[c], d.length, dwords);
   }

   /* The hand-coded MI commands. */
   static const struct {
      uint32_t header;
      enum g4val_cmd cmd;
      uint32_t length;
   } mi[] = {
      { 0, G4VAL_CMD_MI_NOOP, 1 },
      { G4VAL_MI_BBE, G4VAL_CMD_MI_BATCH_BUFFER_END, 1 },
      { G4VAL_MI_BBS, G4VAL_CMD_MI_BATCH_BUFFER_START, 2 },
   };
   for (unsigned i = 0; i < ARRAY_SIZE(mi); i++) {
      const uint32_t p[2] = { mi[i].header, 0 };
      struct g4val_decoded d;
      g4val_spec_decode(spec, p, 2, &d);
      if (d.cmd != mi[i].cmd || d.length != mi[i].length)
         FAIL("header 0x%08x: %s/%u, expected %s/%u", mi[i].header,
              cmd_names[d.cmd], d.length, cmd_names[mi[i].cmd], mi[i].length);
   }

   /* Pointer lists the resolver and canonicaliser use. */
   if (spec->cmd_ptrs[G4VAL_CMD_3DSTATE_PIPELINED_POINTERS].count != 6)
      FAIL("PIPELINED_POINTERS: %u pointer fields, expected 6",
           spec->cmd_ptrs[G4VAL_CMD_3DSTATE_PIPELINED_POINTERS].count);
   if (spec->struct_ptrs[G4VAL_STRUCT_RENDER_SURFACE_STATE].count != 1)
      FAIL("RENDER_SURFACE_STATE: %u pointer fields, expected 1",
           spec->struct_ptrs[G4VAL_STRUCT_RENDER_SURFACE_STATE].count);

   return failures;
}

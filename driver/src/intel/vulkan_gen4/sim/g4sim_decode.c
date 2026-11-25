/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (decode + interpreter).  Pre-decode of a program buffer
 * through the elk_inst_* accessors, uncompaction, the IP table
 * (g4sim.h, g4_kernel_decode).
 *
 * Every field comes from an elk accessor with the g4x devinfo (design
 * 3.2); this file only converts encodings into the units of struct
 * g4_operand (strides in elements, align16 subregister in bytes, address
 * immediate sign-extended).
 */

#include <stdlib.h>
#include <string.h>

#include "compiler/elk/elk_eu.h"
#include "g4sim_private.h"

/* Encoded stride (ELK_HORIZONTAL_STRIDE_*, ELK_VERTICAL_STRIDE_*) to
 * elements: 0 -> 0, n -> 2^(n-1).
 */
static uint8_t
stride_elems(unsigned enc)
{
   return enc == 0 ? 0 : (uint8_t)(1u << (enc - 1));
}

/* 10-bit two's complement AddrImm (elk_inst_*_ia1_addr_imm) to bytes. */
static int16_t
sext10(unsigned v)
{
   v &= 0x3ff;
   return (int16_t)((v & 0x200) ? (int)v - 0x400 : (int)v);
}

static void
decode_dst(const struct intel_device_info *devinfo, const elk_inst *raw,
           unsigned access_mode, struct g4_operand *op)
{
   memset(op, 0, sizeof(*op));
   op->file = (enum elk_reg_file)elk_inst_dst_reg_file(devinfo, raw);
   op->type = elk_inst_dst_type(devinfo, raw);
   op->hstride = stride_elems(elk_inst_dst_hstride(devinfo, raw));
   op->writemask = 0xf;
   op->swizzle[0] = 0;
   op->swizzle[1] = 1;
   op->swizzle[2] = 2;
   op->swizzle[3] = 3;
   if (elk_inst_dst_address_mode(devinfo, raw) == ELK_ADDRESS_DIRECT) {
      unsigned nr = elk_inst_dst_da_reg_nr(devinfo, raw);
      if (op->file == ELK_MESSAGE_REGISTER_FILE) {
         op->compr4 = (nr & ELK_MRF_COMPR4) != 0;
         nr &= ~ELK_MRF_COMPR4;
      }
      op->nr = (uint8_t)nr;
      if (access_mode == ELK_ALIGN_1) {
         op->subnr = (uint8_t)elk_inst_dst_da1_subreg_nr(devinfo, raw);
      } else {
         op->subnr = (uint8_t)(elk_inst_dst_da16_subreg_nr(devinfo, raw) * 16);
         op->writemask = (uint8_t)elk_inst_da16_writemask(devinfo, raw);
      }
   } else {
      op->indirect = true;
      op->ia_subnr = (uint8_t)elk_inst_dst_ia_subreg_nr(devinfo, raw);
      if (access_mode == ELK_ALIGN_1)
         op->ia_imm = sext10(elk_inst_dst_ia1_addr_imm(devinfo, raw));
      else
         op->ia_imm = (int16_t)elk_inst_dst_ia16_addr_imm(devinfo, raw);
   }
}

/* Source operands: the region fields are decoded whatever the file, so
 * that an encoder can rebuild the instruction word (decode cross-check of
 * "g4sim eu --decode").  For an immediate (always in DW3) the region
 * fields of a register operand do not exist.
 */
#define DECODE_SRC(n)                                                        \
static void                                                                  \
decode_src##n(const struct intel_device_info *devinfo, const elk_inst *raw,  \
              unsigned access_mode, struct g4_operand *op)                   \
{                                                                            \
   memset(op, 0, sizeof(*op));                                               \
   op->file = (enum elk_reg_file)elk_inst_src##n##_reg_file(devinfo, raw);   \
   op->type = elk_inst_src##n##_type(devinfo, raw);                          \
   op->writemask = 0xf;                                                      \
   if (op->file == ELK_IMMEDIATE_VALUE) {                                    \
      op->imm = elk_inst_imm_ud(devinfo, raw);                               \
      return;                                                                \
   }                                                                         \
   op->negate = elk_inst_src##n##_negate(devinfo, raw);                      \
   op->abs = elk_inst_src##n##_abs(devinfo, raw);                            \
   const unsigned vs = elk_inst_src##n##_vstride(devinfo, raw);              \
   op->vstride_1d = vs == ELK_VERTICAL_STRIDE_ONE_DIMENSIONAL;               \
   op->vstride = op->vstride_1d ? 0 : stride_elems(vs);                      \
   if (access_mode == ELK_ALIGN_1) {                                         \
      op->width = (uint8_t)(1u << elk_inst_src##n##_width(devinfo, raw));    \
      op->hstride = stride_elems(elk_inst_src##n##_hstride(devinfo, raw));   \
      op->swizzle[0] = 0;                                                    \
      op->swizzle[1] = 1;                                                    \
      op->swizzle[2] = 2;                                                    \
      op->swizzle[3] = 3;                                                    \
   } else {                                                                  \
      op->width = 4;                                                         \
      op->hstride = 1;                                                       \
      op->swizzle[0] = (uint8_t)elk_inst_src##n##_da16_swiz_x(devinfo, raw); \
      op->swizzle[1] = (uint8_t)elk_inst_src##n##_da16_swiz_y(devinfo, raw); \
      op->swizzle[2] = (uint8_t)elk_inst_src##n##_da16_swiz_z(devinfo, raw); \
      op->swizzle[3] = (uint8_t)elk_inst_src##n##_da16_swiz_w(devinfo, raw); \
   }                                                                         \
   if (elk_inst_src##n##_address_mode(devinfo, raw) == ELK_ADDRESS_DIRECT) { \
      op->nr = (uint8_t)elk_inst_src##n##_da_reg_nr(devinfo, raw);           \
      if (access_mode == ELK_ALIGN_1)                                        \
         op->subnr = (uint8_t)elk_inst_src##n##_da1_subreg_nr(devinfo, raw); \
      else                                                                   \
         op->subnr =                                                         \
            (uint8_t)(elk_inst_src##n##_da16_subreg_nr(devinfo, raw) * 16);  \
   } else {                                                                  \
      op->indirect = true;                                                   \
      op->ia_subnr = (uint8_t)elk_inst_src##n##_ia_subreg_nr(devinfo, raw);  \
      if (access_mode == ELK_ALIGN_1)                                        \
         op->ia_imm = sext10(elk_inst_src##n##_ia1_addr_imm(devinfo, raw));  \
      else                                                                   \
         op->ia_imm = (int16_t)elk_inst_src##n##_ia16_addr_imm(devinfo, raw);\
   }                                                                         \
}

DECODE_SRC(0)
DECODE_SRC(1)

static bool
has_jump_fields(enum elk_opcode op)
{
   switch (op) {
   case ELK_OPCODE_IF:
   case ELK_OPCODE_IFF:
   case ELK_OPCODE_ELSE:
   case ELK_OPCODE_ENDIF:
   case ELK_OPCODE_DO:
   case ELK_OPCODE_WHILE:
   case ELK_OPCODE_BREAK:
   case ELK_OPCODE_CONTINUE:
   case ELK_OPCODE_HALT:
      return true;
   default:
      return false;
   }
}

static void
decode_insn(const struct g4_kernel *k, const elk_inst *raw, uint32_t ip,
            uint8_t length, struct g4_insn *in)
{
   const struct intel_device_info *devinfo = k->devinfo;

   memset(in, 0, sizeof(*in));
   in->raw = *raw;
   in->ip = ip;
   in->length = length;
   in->hw_opcode = (uint8_t)elk_inst_hw_opcode(devinfo, raw);
   in->opcode = elk_inst_opcode(k->isa, raw);
   in->exec_size = (uint8_t)(1u << elk_inst_exec_size(devinfo, raw));
   in->access_mode = (uint8_t)elk_inst_access_mode(devinfo, raw);
   in->compression = (uint8_t)elk_inst_qtr_control(devinfo, raw);
   in->pred_ctrl = (uint8_t)elk_inst_pred_control(devinfo, raw);
   in->pred_inv = elk_inst_pred_inv(devinfo, raw);
   in->cmod = (uint8_t)elk_inst_cond_modifier(devinfo, raw);
   in->flag_subreg = (uint8_t)elk_inst_flag_subreg_nr(devinfo, raw);
   in->thread_ctrl = (uint8_t)elk_inst_thread_control(devinfo, raw);
   in->dep_ctrl = (uint8_t)((elk_inst_no_dd_check(devinfo, raw) << 1) |
                            elk_inst_no_dd_clear(devinfo, raw));
   in->saturate = elk_inst_saturate(devinfo, raw);
   in->nomask = elk_inst_mask_control(devinfo, raw) == ELK_MASK_DISABLE;
   in->mask_ctrl_ex = elk_inst_mask_control_ex(devinfo, raw);
   in->debug_ctrl = elk_inst_debug_control(devinfo, raw);

   const struct elk_opcode_desc *desc =
      elk_opcode_desc_from_hw(k->isa, in->hw_opcode);
   in->num_srcs = desc && desc->nsrc > 0 ? (uint8_t)desc->nsrc : 0;

   decode_dst(devinfo, raw, in->access_mode, &in->dst);
   decode_src0(devinfo, raw, in->access_mode, &in->src[0]);
   decode_src1(devinfo, raw, in->access_mode, &in->src[1]);

   if (has_jump_fields(in->opcode)) {
      in->jump_count = elk_inst_gfx4_jump_count(devinfo, raw);
      in->pop_count = (uint8_t)elk_inst_gfx4_pop_count(devinfo, raw);
   }

   if (in->opcode == ELK_OPCODE_SEND || in->opcode == ELK_OPCODE_SENDC) {
      in->send_desc = elk_inst_send_desc(devinfo, raw);
      in->sfid = (uint8_t)elk_inst_sfid(devinfo, raw);
      in->mlen = (uint8_t)elk_inst_mlen(devinfo, raw);
      in->rlen = (uint8_t)elk_inst_rlen(devinfo, raw);
      in->send_mrf = (uint8_t)elk_inst_base_mrf(devinfo, raw);
      in->eot = elk_inst_eot(devinfo, raw);
   }
}

enum g4_status
g4_kernel_decode(struct g4_kernel *k, const struct intel_device_info *devinfo,
                 const struct elk_isa_info *isa, enum g4_stage stage,
                 const void *code, uint32_t size)
{
   memset(k, 0, sizeof(*k));
   const uint8_t *bytes = code;
   const unsigned slots = size / 8;

   int32_t *ip_to_index = malloc((slots ? slots : 1) * sizeof(int32_t));
   struct g4_insn *insns = malloc((slots ? slots : 1) * sizeof(struct g4_insn));
   if (ip_to_index == NULL || insns == NULL) {
      free(ip_to_index);
      free(insns);
      return G4_ERR_NOMEM;
   }
   for (unsigned i = 0; i < slots; i++)
      ip_to_index[i] = -1;

   k->devinfo = devinfo;
   k->isa = isa;
   k->stage = stage;
   k->code = bytes;
   k->size = size;
   k->ip_to_index = ip_to_index;
   k->insns = insns;
   k->grf_count = 0;

   uint32_t off = 0;
   unsigned n = 0;
   while (off + 8 <= size) {
      /* CmptCtrl lies in the first dword, which both forms share. */
      elk_inst probe;
      memset(&probe, 0, sizeof(probe));
      memcpy(&probe, bytes + off, 8);

      elk_inst raw;
      uint8_t length;
      if (elk_inst_cmpt_control(devinfo, &probe)) {
         elk_compact_inst c;
         memcpy(&c, bytes + off, sizeof(c));
         elk_uncompact_instruction(isa, &raw, &c);
         length = 8;
      } else {
         if (off + 16 > size)
            break;          /* trailing bytes smaller than one instruction */
         if (off % 16 != 0) {
            g4_kernel_finish(k);
            return G4_ERR_INVALID;
         }
         memcpy(&raw, bytes + off, sizeof(raw));
         length = 16;
      }
      decode_insn(k, &raw, off, length, &insns[n]);
      ip_to_index[off / 8] = (int32_t)n;
      n++;
      off += length;
   }
   k->num_insns = n;
   return G4_OK;
}

void
g4_kernel_finish(struct g4_kernel *k)
{
   free(k->ip_to_index);
   free(k->insns);
   memset(k, 0, sizeof(*k));
}

const struct g4_insn *
g4_kernel_insn_at(const struct g4_kernel *k, uint32_t ip)
{
   if (k == NULL || k->ip_to_index == NULL || ip % 8 != 0 || ip >= k->size)
      return NULL;
   const int32_t idx = k->ip_to_index[ip / 8];
   return idx < 0 ? NULL : &k->insns[idx];
}

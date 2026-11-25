/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P2 (checkers, quirks, math, lint).  Helpers shared by the P2
 * files g4sim_check.c, g4sim_sf_math.c and g4sim_lint.c.  Not part of the
 * contract between packages: other packages use g4sim.h and
 * g4sim_private.h only.
 */

#ifndef G4SIM_P2_H
#define G4SIM_P2_H

#include "g4sim_private.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Extended math descriptor (PRM V4 6.1.1.1; elk_inst.h math_msg_*):
 * function 3:0, signed 4, precision 5, saturate 6, data type 7 (1 =
 * scalar), snapshot 8 (debug), 15:9 reserved MBZ.
 */
#define G4_MATH_FN(desc)        ((desc) & 0xfu)
#define G4_MATH_SIGNED(desc)    (((desc) >> 4) & 1u)
#define G4_MATH_PARTIAL(desc)   (((desc) >> 5) & 1u)
#define G4_MATH_SATURATE(desc)  (((desc) >> 6) & 1u)
#define G4_MATH_SCALAR(desc)    (((desc) >> 7) & 1u)
#define G4_MATH_RESERVED(desc)  ((desc) & 0xfe00u)

/* Operand registers of a math function in an 8-channel message: 1, 2 (POW,
 * INT DIV), or 0 for a reserved function code (0, 9, 0xe, 0xf).
 */
static inline unsigned
g4_math_num_operands(unsigned fn)
{
   switch (fn) {
   case ELK_MATH_FUNCTION_INV:
   case ELK_MATH_FUNCTION_LOG:
   case ELK_MATH_FUNCTION_EXP:
   case ELK_MATH_FUNCTION_SQRT:
   case ELK_MATH_FUNCTION_RSQ:
   case ELK_MATH_FUNCTION_SIN:
   case ELK_MATH_FUNCTION_COS:
   case ELK_MATH_FUNCTION_SINCOS:
      return 1;
   case ELK_MATH_FUNCTION_POW:
   case ELK_MATH_FUNCTION_INT_DIV_QUOTIENT_AND_REMAINDER:
   case ELK_MATH_FUNCTION_INT_DIV_QUOTIENT:
   case ELK_MATH_FUNCTION_INT_DIV_REMAINDER:
      return 2;
   default:
      return 0;
   }
}

/* Result registers of an 8-channel message (PRM V4 6.1.2). */
static inline unsigned
g4_math_num_results(unsigned fn)
{
   return fn == ELK_MATH_FUNCTION_SINCOS ||
          fn == ELK_MATH_FUNCTION_INT_DIV_QUOTIENT_AND_REMAINDER ? 2 : 1;
}

static inline bool
g4_math_is_int(unsigned fn)
{
   return fn >= ELK_MATH_FUNCTION_INT_DIV_QUOTIENT_AND_REMAINDER &&
          fn <= ELK_MATH_FUNCTION_INT_DIV_REMAINDER;
}

/* [DevCTG+] 16-channel message (PRM V4 6.1.1.3): a SIMD16 SEND of a
 * one-operand function.  Operand channels 0-7 are in m(n), 8-15 in
 * m(n+1); the result is two registers.  elk emits it on G4X with the
 * 8-channel descriptor lengths (mlen 1, rlen 1, elk_set_math_message), so
 * the message is recognised by the execution size, not by mlen.
 */
static inline bool
g4_math_is_16ch(unsigned fn, unsigned exec_size)
{
   return exec_size == 16 && g4_math_num_operands(fn) == 1;
}

/* Byte mask of the dwords of the channels in the 8-bit lane mask. */
static inline uint32_t
g4_lanes_to_bytes(unsigned lanes)
{
   uint32_t bytes = 0;
   for (unsigned c = 0; c < 8; c++) {
      if (lanes & (1u << c))
         bytes |= 0xfu << (4 * c);
   }
   return bytes;
}

/* Lanes (dwords) of operand register reg (0-based in the payload, 16-channel
 * messages: 0 = channels 0-7, 1 = channels 8-15) that the extended math
 * function reads for the channel enables emask (16 bits as in g4_msg) and
 * descriptor desc, per the source structure and the quirks in q.
 */
unsigned g4_math_needed_lanes(const struct g4_quirks *q, uint32_t desc,
                              unsigned exec_size, uint16_t emask,
                              unsigned reg);

/* SEND_DESC: checks a message descriptor for an SFID against the rules the
 * simulator knows (design 5.2).  Returns true and a description in buf if
 * something is inconsistent.  Shared by g4_chk_send() and the lint.
 */
bool g4_send_desc_problem(unsigned sfid, uint32_t desc, unsigned mlen,
                          unsigned rlen, unsigned exec_size, char *buf,
                          size_t buf_size);

/* SEND_EOT_DST: an EOT SEND with a destination or a response, or to the
 * math function or the sampler.  dst_null: the destination is the null
 * register.
 */
bool g4_send_eot_problem(unsigned sfid, bool eot, bool dst_null,
                         unsigned rlen, char *buf, size_t buf_size);

/* True if operand o is the null register (ARF, number ELK_ARF_NULL). */
static inline bool
g4_operand_is_null(const struct g4_operand *o)
{
   return o->file == ELK_ARCHITECTURE_REGISTER_FILE &&
          (o->nr & 0xf0) == ELK_ARF_NULL;
}

#ifdef __cplusplus
}
#endif

#endif /* G4SIM_P2_H */

/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P3.  Valid variants of the golden execbuf built by rules_p3.c,
 * used by the mutations there and by rules_p3_clean.c, which requires
 * every variant to give no finding at all (WARN included).
 */

#ifndef RULES_P3_H
#define RULES_P3_H

#include "g4t_rules.h"

/* Every annotated allocation carries its record-time XXH64 (K-07). */
void g4t_p3_hash_allocs(struct g4t_mutation *m);

/* The MI_BATCH_BUFFER_END becomes an MI_BATCH_BUFFER_START (GTT,
 * relocated) into a second batch object that holds the
 * MI_BATCH_BUFFER_END.  Returns the dwords of the MI_BATCH_BUFFER_START.
 */
uint32_t *g4t_p3_chain(struct g4t_mutation *m);

/* The golden execbuf laid out again with the URB_FENCE placed across a
 * 64-byte line when @cross, else padded as the driver does.
 */
void g4t_p3_relayout_golden(struct g4t_mutation *m, bool cross);

#endif /* RULES_P3_H */

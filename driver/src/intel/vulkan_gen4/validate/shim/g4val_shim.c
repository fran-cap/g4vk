/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P1 (validating drm-shim).  Stub from P0: compiled into a static
 * library so that the tree builds; no shared object is produced and
 * nothing is installed until P1 turns shim/meson.build into the
 * shared_library (dep_drm_shim, idep_parson, intel_dev_serialize_src, as
 * src/intel/tools/meson.build builds libintel_noop_drm_shim.so).
 *
 * To implement (design section 1.3): drm_shim_driver_init() over the
 * included intel_noop_drm_shim.c, the GTT and EXECBUFFER2 model, movement
 * and busy modes, tiling checks, zero-fill, g4val_annotate(), capture
 * construction (g4val_capture_add_bo / set_contents / set_relocs /
 * set_annotation) and g4val_check_execbuf().
 */

#include "g4val_shim.h"

#include "../g4val_capture.h"

int
g4val_shim_config_from_env(struct g4val_shim_config *cfg)
{
   (void)cfg;
   return G4VAL_ERR_NOT_IMPLEMENTED;
}

void
g4val_annotate(const struct g4val_annotation *a)
{
   (void)a;
}

/*
 * Copyright © 2026 Yes_We_Vul-can_x200 contributors
 * SPDX-License-Identifier: MIT
 *
 * Owner: P0 (interfaces).  Small helpers every package uses: status and
 * stage names, the g4x devinfo.
 */

#include "g4sim.h"

const char *
g4_status_name(enum g4_status s)
{
   static const char *const names[G4_STATUS_COUNT] = {
      [G4_OK] = "OK",
      [G4_ERR_STUB] = "STUB",
      [G4_ERR_UNIMPLEMENTED] = "UNIMPLEMENTED",
      [G4_ERR_HANG] = "HANG",
      [G4_ERR_NO_EOT] = "NO_EOT",
      [G4_ERR_CHECK] = "CHECK",
      [G4_ERR_INVALID] = "INVALID",
      [G4_ERR_IO] = "IO",
      [G4_ERR_NOMEM] = "NOMEM",
      [G4_ERR_VERSION] = "VERSION",
   };
   return (unsigned)s < G4_STATUS_COUNT ? names[s] : "?";
}

const char *
g4_stage_name(enum g4_stage s)
{
   static const char *const names[G4_STAGE_COUNT] = {
      [G4_STAGE_VS] = "vs",
      [G4_STAGE_FS] = "fs",
      [G4_STAGE_CLIP] = "clip",
      [G4_STAGE_SF] = "sf",
   };
   return (unsigned)s < G4_STAGE_COUNT ? names[s] : "?";
}

enum g4_status
g4_devinfo_init_g4x(struct intel_device_info *devinfo,
                    struct elk_isa_info *isa)
{
   if (!intel_get_device_info_from_pci_id(G4SIM_PCI_ID, devinfo))
      return G4_ERR_INVALID;
   if (devinfo->verx10 != 45)
      return G4_ERR_INVALID;
   elk_init_isa_info(isa, devinfo);
   return G4_OK;
}

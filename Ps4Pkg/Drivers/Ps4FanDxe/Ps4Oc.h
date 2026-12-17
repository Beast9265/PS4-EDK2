/** @file
  Ps4FanDxe: forced overclock (docs/overclock-research.md).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_OC_H_
#define PS4_OC_H_

#include <Library/Ps4ConfigLib.h>

/** Apply oc.cpu / oc.gpu (and their extra voltage); nothing when both are off. **/
VOID
Ps4OcApply (
  IN CONST PS4_CONFIG  *Cfg
  );

#endif

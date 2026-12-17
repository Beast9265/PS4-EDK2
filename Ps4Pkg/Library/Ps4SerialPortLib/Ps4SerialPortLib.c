/** @file
  SerialPortLib for the PS4: the 16550 UART of MdeModulePkg's
  BaseSerialPortLib16550 (built from its source, unchanged), and everything
  written to it also drawn on phase4's early display console while that is
  running (Include/Ps4EarlyCon.h).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#define SerialPortWrite  Ps4Uart16550Write
#include <Library/BaseSerialPortLib16550/BaseSerialPortLib16550.c>
#undef SerialPortWrite

#include <Ps4EarlyCon.h>

/** TRUE once this module may no longer touch the console page (runtime variant: after ExitBootServices). **/
BOOLEAN  mPs4EarlyConOff;

UINTN
EFIAPI
SerialPortWrite (
  IN UINT8  *Buffer,
  IN UINTN  NumberOfBytes
  )
{
  UINTN          Written;
  PS4_EARLY_CON  *Con;

  Written = Ps4Uart16550Write (Buffer, NumberOfBytes);
  if (!mPs4EarlyConOff && (Buffer != NULL) && (NumberOfBytes != 0)) {
    Con = Ps4EconActive ();
    if (Con != NULL) {
      Ps4EconWrite (Con, (CONST CHAR8 *)Buffer, NumberOfBytes);
    }
  }

  return Written;
}

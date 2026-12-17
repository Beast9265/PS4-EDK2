/** @file
  The firmware TPM 2.0 as the OS sees it: a CRB TPM (MSFT0101), its control
  registers at 0xFED40000 (emulated by the hypervisor) and its command /
  response buffer in a reserved page.  Ps4HvDxe patches the buffer address
  (0xDEADB000 below) and installs this table only when the TPM runs.
  Build: iasl -tc Tpm.asl  (-> Tpm.hex, copied into HvTpmAml.h)

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
DefinitionBlock ("Tpm.aml", "SSDT", 2, "PS4   ", "PS4TPM  ", 1)
{
  Scope (\_SB)
  {
    Device (TPM)
    {
      Name (_HID, "MSFT0101")
      Name (_CID, "MSFT0101")
      Name (_UID, 0)
      Name (_CRS, ResourceTemplate () {
        Memory32Fixed (ReadWrite, 0xFED40000, 0x5000)
        Memory32Fixed (ReadWrite, 0xDEADB000, 0x1000)
      })
      Method (_STA, 0, NotSerialized)
      {
        Return (0x0F)
      }
    }
  }
}

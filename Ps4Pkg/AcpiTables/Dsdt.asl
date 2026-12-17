/** @file
  DSDT for the PS4 Slim (CUH-2xxx), hardware-reduced ACPI.

  * CPUs stay as \_PR.C00x Processor objects so the AMD PowerNow SSDT
    from Orbis (_PCT/_PSS/_PSD per core) keeps resolving.
  * PCI0 decodes what Linux found on bus 0: GPU at 0xE0000000, Belize
    at 0x80000000-0xDFFFFFFF and 0xFDF8000000, ECAM 0xF8000000 (64 MiB,
    claimed by the motherboard device, not by PCI0).
  * No _PRT: every PS4 device interrupt is an MSI.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
DefinitionBlock ("Dsdt.aml", "DSDT", 2, "PS4EDK", "PS4DSDT ", 0x00000001)
{
  Scope (\_PR)
  {
    Processor (C000, 0x00, 0x00000000, 0x00) {}
    Processor (C001, 0x01, 0x00000000, 0x00) {}
    Processor (C002, 0x02, 0x00000000, 0x00) {}
    Processor (C003, 0x03, 0x00000000, 0x00) {}
    Processor (C004, 0x04, 0x00000000, 0x00) {}
    Processor (C005, 0x05, 0x00000000, 0x00) {}
    Processor (C006, 0x06, 0x00000000, 0x00) {}
    Processor (C007, 0x07, 0x00000000, 0x00) {}
  }

  // shutdown/reboot are done by the OS through UEFI ResetSystem()
  Name (_S0, Package (4) { 0, 0, 0, 0 })
  Name (_S5, Package (4) { 5, 5, 0, 0 })

  Scope (\_SB)
  {
    Device (PCI0)
    {
      Name (_HID, EisaId ("PNP0A08"))     // PCI Express root
      Name (_CID, EisaId ("PNP0A03"))
      Name (_UID, 0)
      Name (_SEG, 0)
      Name (_BBN, 0)
      Name (_ADR, 0)

      // PCI Firmware Spec 3.x _DSM function 5 = 0: the OS must keep the
      // firmware's BAR assignments.  The Sony southbridge decodes its
      // functions' BARs through fixed glue windows, so a relocated BAR
      // (Windows moved 00:14.7 to 0xFD_FFE0_0000) stops reaching the device
      // and its DMA scribbles over memory (issues #14, #16).
      Method (_DSM, 4, Serialized)
      {
        If (LEqual (Arg0, ToUUID ("E5C937D0-3553-4D7A-9117-EA4D19C3434D")))
        {
          If (LEqual (Arg2, 0))
          {
            Return (Buffer (One) { 0x21 })   // functions 0 and 5
          }

          If (LEqual (Arg2, 5))
          {
            Return (0)                        // preserve boot configuration
          }
        }

        Return (Buffer (One) { 0x00 })
      }

      Name (_CRS, ResourceTemplate ()
      {
        WordBusNumber (ResourceProducer, MinFixed, MaxFixed, PosDecode,
          0x0000, 0x0000, 0x003F, 0x0000, 0x0040)
        IO (Decode16, 0x0CF8, 0x0CF8, 0x01, 0x08)
        WordIO (ResourceProducer, MinFixed, MaxFixed, PosDecode, EntireRange,
          0x0000, 0x0000, 0x0CF7, 0x0000, 0x0CF8)
        WordIO (ResourceProducer, MinFixed, MaxFixed, PosDecode, EntireRange,
          0x0000, 0x0D00, 0xFFFF, 0x0000, 0xF300)
        // legacy VGA window + VBIOS shadow
        DWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, Cacheable, ReadWrite,
          0x00000000, 0x000A0000, 0x000BFFFF, 0x00000000, 0x00020000)
        // Belize (0x80000000-0xDFFFFFFF) and GPU (0xE0000000-0xE7FFFFFF)
        DWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
          0x00000000, 0x80000000, 0xF7FFFFFF, 0x00000000, 0x78000000)
        DWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
          0x00000000, 0xFC000000, 0xFEBFFFFF, 0x00000000, 0x02C00000)
        // Belize 00:14.0 64-bit BAR
        QWordMemory (ResourceProducer, PosDecode, MinFixed, MaxFixed, NonCacheable, ReadWrite,
          0x0000000000000000, 0x000000FDF8000000, 0x000000FDF9FFFFFF, 0x0000000000000000,
          0x0000000002000000)   // exactly 14.0's BAR: no room for Windows to move 14.7 up here
      })
    }

    // ECAM and other fixed resources
    Device (MBRD)
    {
      Name (_HID, EisaId ("PNP0C02"))
      Name (_UID, 1)
      Name (_CRS, ResourceTemplate ()
      {
        Memory32Fixed (ReadWrite, 0xF8000000, 0x04000000)   // PCIe ECAM (MCFG)
        Memory32Fixed (ReadWrite, 0xFEC00000, 0x00001000)   // GNB IOAPIC
        Memory32Fixed (ReadWrite, 0xFEE00000, 0x00001000)   // local APIC
      })
    }

    // No PNP0103 device for the HPET: its registers sit inside Belize
    // 00:14.4 BAR4, and a separate claim makes Linux relocate that BAR
    // (ICC, UART, RTC...) out from under the running hardware.
  }
}

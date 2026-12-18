/** @file
  Runtime PS4 Southbridge helpers (Aeolia / Belize / Baikal).
  Uses direct PCI CF8/CFC via IoLib so any DXE driver or library can resolve
  UART, HPET, and ICC MMIO bases without extra INF library dependencies.

  Register offsets verified against rmuxnet/linux ps4-southbridge-baikal.c
  and ps4-southbridge.h.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#ifndef PS4_SB_LIB_H_
#define PS4_SB_LIB_H_

#include <Base.h>
#include <Library/IoLib.h>

#define PS4_PCI_VID_SONY           0x104DU
#define PS4_PCI_DID_AEOLIA_PCIE    0x90A1U
#define PS4_PCI_DID_AEOLIA_MEM     0x90A3U
#define PS4_PCI_DID_BELIZE_PCIE    0x90CCU
#define PS4_PCI_DID_BELIZE_MEM     0x90CEU
#define PS4_PCI_DID_BAIKAL_PCIE    0x90DBU
#define PS4_PCI_DID_BAIKAL_MEM     0x90DDU

#define PS4_BELIZE_UART_OFFSET     0x140000ULL
#define PS4_BELIZE_HPET_OFFSET     0x182000ULL
#define PS4_BELIZE_ICC_OFFSET      0x184000ULL

#define PS4_BAIKAL_UART_OFFSET     0x10E000ULL
#define PS4_BAIKAL_HPET_OFFSET     0x109000ULL
#define PS4_BAIKAL_ICC_OFFSET      0x107800ULL
#define PS4_ICC_SPM_OFFSET         0x02C000ULL

static inline
UINT32
Ps4SbCf8Read32 (
  IN UINT32  Dev,
  IN UINT32  Fn,
  IN UINT32  Off
  )
{
  UINT32  Addr;
  UINT32  Val;

  Addr = 0x80000000U | (Dev << 11) | (Fn << 8) | (Off & 0xFCU);
  __asm__ __volatile__ ("outl %0, %1" : : "a" (Addr), "Nd" ((UINT16)0xCF8));
  __asm__ __volatile__ ("inl %1, %0" : "=a" (Val) : "Nd" ((UINT16)0xCFC));
  return Val;
}

static inline
BOOLEAN
Ps4SbIsBaikal (
  VOID
  )
{
  UINT32  Id;

  Id = Ps4SbCf8Read32 (0x14, 4, 0x00);
  return ((Id & 0xFFFFU) == PS4_PCI_VID_SONY) && (((Id >> 16) & 0xFFFFU) == PS4_PCI_DID_BAIKAL_PCIE);
}

static inline
UINT64
Ps4SbMmioBase (
  VOID
  )
{
  UINT32  Bar;

  if (Ps4SbIsBaikal ()) {
    Bar = Ps4SbCf8Read32 (0x14, 4, 0x18) & ~0xFU;   // Baikal 00:14.4 BAR2
    return (Bar != 0) ? (UINT64)Bar : 0xC8800000ULL;
  }

  Bar = Ps4SbCf8Read32 (0x14, 4, 0x20) & ~0xFU;     // Aeolia/Belize 00:14.4 BAR4
  return (Bar != 0) ? (UINT64)Bar : 0xD0200000ULL;
}

static inline
UINT64
Ps4SbGetUartBase (
  VOID
  )
{
  return Ps4SbMmioBase () + (Ps4SbIsBaikal () ? PS4_BAIKAL_UART_OFFSET : PS4_BELIZE_UART_OFFSET);
}

static inline
UINT64
Ps4SbGetHpetBase (
  VOID
  )
{
  return Ps4SbMmioBase () + (Ps4SbIsBaikal () ? PS4_BAIKAL_HPET_OFFSET : PS4_BELIZE_HPET_OFFSET);
}

static inline
BOOLEAN
Ps4SbGetIccBases (
  OUT UINTN  *Regs,
  OUT UINTN  *Spm
  )
{
  UINT32  GlueId;
  UINT32  MemId;
  UINT32  GlueBar;
  UINT32  MemBar;
  UINT64  IccOff;

  GlueId = Ps4SbCf8Read32 (0x14, 4, 0x00);
  MemId  = Ps4SbCf8Read32 (0x14, 6, 0x00);
  if (GlueId == ((PS4_PCI_DID_BAIKAL_PCIE << 16) | PS4_PCI_VID_SONY) &&
      MemId  == ((PS4_PCI_DID_BAIKAL_MEM  << 16) | PS4_PCI_VID_SONY))
  {
    GlueBar = Ps4SbCf8Read32 (0x14, 4, 0x18) & ~0xFU;   // Baikal BAR2
    IccOff  = PS4_BAIKAL_ICC_OFFSET;
  } else if ((GlueId == ((PS4_PCI_DID_BELIZE_PCIE << 16) | PS4_PCI_VID_SONY) &&
              MemId  == ((PS4_PCI_DID_BELIZE_MEM  << 16) | PS4_PCI_VID_SONY)) ||
             (GlueId == ((PS4_PCI_DID_AEOLIA_PCIE << 16) | PS4_PCI_VID_SONY) &&
              MemId  == ((PS4_PCI_DID_AEOLIA_MEM  << 16) | PS4_PCI_VID_SONY)))
  {
    GlueBar = Ps4SbCf8Read32 (0x14, 4, 0x20) & ~0xFU;   // Aeolia/Belize BAR4
    IccOff  = PS4_BELIZE_ICC_OFFSET;
  } else {
    return FALSE;
  }

  MemBar = Ps4SbCf8Read32 (0x14, 6, 0x24) & ~0xFU;      // 00:14.6 BAR5
  if ((GlueBar == 0) || (MemBar == 0)) {
    return FALSE;
  }

  *Regs = (UINTN)((UINT64)GlueBar + IccOff);
  *Spm  = (UINTN)((UINT64)MemBar + PS4_ICC_SPM_OFFSET);
  return TRUE;
}

#endif

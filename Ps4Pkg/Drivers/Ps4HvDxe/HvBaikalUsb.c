/** @file
  Experimental Baikal USB MSI fallback.
  The Baikal controller does not use the Aeolia/Belize MSI glue.
  Present a single MSI to Windows, shadow the message and translate xHCI
  interrupt-pending into a local APIC interrupt. No legacy glue writes.
  Intended for hardware bring-up, not a complete Baikal interrupt controller.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <Base.h>
#include <Library/BaseLib.h>
#include <Library/IoLib.h>
#include "HvDisk.h"
#include "HvBaikalUsb.h"

UINT32 gHvBaikalCap, gHvBaikalCapSize;
UINT64 gHvBaikalBspVmcb;
volatile UINT32 gHvBaikalUsbActive;
extern UINT64 mHvXhcPage;

STATIC volatile UINT32 mMsi[6];
STATIC UINT32 mDataIndex, mMaskIndex;
STATIC volatile UINT32 mBusy;
STATIC UINT64 mLastPoll, mPendingSince;

STATIC UINT32
CfgRead (UINT32 Offset)
{
  IoWrite32 (0xCF8, 0x8000A700U | (Offset & 0xFC));
  return IoRead32 (0xCFC);
}

BOOLEAN
HvBaikalUsbInit (VOID)
{
  UINT32 Save = IoRead32 (0xCF8);
  UINT32 Cap, Head, Control, I;
  BOOLEAN Ok = FALSE;

  if (CfgRead (0) != 0x90DE104D || (CfgRead (4) & BIT20) == 0) {
    goto Out;
  }
  Cap = CfgRead (0x34) & 0xFC;
  for (I = 0; I < 48 && Cap >= 0x40 && Cap <= 0xFC; I++) {
    Head = CfgRead (Cap);
    if ((Head & 0xFF) == 5) {
      Control = Head >> 16;
      mDataIndex = (Control & BIT7) ? 3 : 2;
      mMaskIndex = (Control & BIT8) ? mDataIndex + 1 : 0;
      gHvBaikalCapSize = (mDataIndex + 1 + (mMaskIndex ? 2 : 0)) * 4;
      if (Cap + gHvBaikalCapSize > 0x100 ||
          (((Head >> 8) & 0xFC) > Cap && ((Head >> 8) & 0xFC) < Cap + gHvBaikalCapSize)) {
        gHvBaikalCapSize = 0;
        goto Out;
      }
      for (I = 0; I < gHvBaikalCapSize / 4; I++) {
        mMsi[I] = CfgRead (Cap + I * 4);
      }
      // Single message, initially disabled. Do not enable real MSI: Baikal
      // needs its own interrupt acknowledgement and remapping support.
      mMsi[0] = Head & ~0x007F0000U;
      IoWrite32 (0xCF8, 0x8000A700U | Cap);
      IoWrite32 (0xCFC, Head & ~BIT16);
      gHvBaikalCap = Cap;
      Ok = TRUE;
      break;
    }
    Cap = (Head >> 8) & 0xFC;
  }
Out:
  IoWrite32 (0xCF8, Save);
  return Ok;
}

VOID EFIAPI
HvBaikalUsbCfg (UINT8 *Vmcb, UINT32 Offset)
{
  UINT64 Info = *(UINT64 *)(Vmcb + 0x78);
  UINT64 *Rax = (UINT64 *)(Vmcb + 0x5F8);
  UINT32 Size = (UINT32)(Info >> 4) & 7;
  UINT32 Rel = Offset - gHvBaikalCap;
  UINT32 Index = Rel / 4, Shift = (Rel & 3) * 8;
  UINT32 Mask, Value, Writable;
  if ((Size != 1 && Size != 2 && Size != 4) || Rel + Size > gHvBaikalCapSize || (Rel & 3) + Size > 4) {
    return;
  }
  Mask = Size == 4 ? 0xFFFFFFFFU : (1U << (Size * 8)) - 1;
  if ((Info & 1) != 0) {
    Value = (mMsi[Index] >> Shift) & Mask;
    *Rax = Size == 4 ? Value : (*Rax & ~(UINT64)Mask) | Value;
    return;
  }
  // Only the enable bit, message address/data and mask are writable.
  Writable = Index == 0 ? BIT16 :
             (Index == mDataIndex ? 0xFFFFU :
             (Index < mDataIndex ? 0xFFFFFFFFU :
             (Index == mMaskIndex ? 1U : 0)));
  Mask = (Mask << Shift) & Writable;
  mMsi[Index] = (mMsi[Index] & ~Mask) | (((UINT32)*Rax << Shift) & Mask);
}

VOID
HvBaikalUsbHandoff (VOID)
{
  if (gHvBaikalCap == 0 || mHvXhcPage == 0 || gHvBaikalBspVmcb == 0) {
    return;
  }
  gHvBaikalUsbActive = 1;
  // HLT intercept on BSP only. VMCB intercept clean group must be dirty.
  *(volatile UINT32 *)(UINTN)(gHvBaikalBspVmcb + 0x0C) |= BIT24;
  *(volatile UINT32 *)(UINTN)(gHvBaikalBspVmcb + 0xC0) = 0;
  HvPuts ("PS4HV Baikal USB polling active\n");
}

VOID
HvBaikalUsbPoll (VOID)
{
  UINT64 Now, Base;
  UINT32 Address, Data, Rts, CapLen, Cmd, Iman, Vector, Mode, OldHigh, Spin;
  volatile UINT32 *Op, *Ir, *Apic;

  if (gHvBaikalUsbActive == 0 || (mMsi[0] & BIT16) == 0 ||
      (mMaskIndex && (mMsi[mMaskIndex] & 1) != 0)) {
    return;
  }
  if (__sync_val_compare_and_swap (&mBusy, 0, 1) != 0) {
    return;
  }
  Now = AsmReadTsc ();
  if (Now - mLastPoll < gHvTscPerSec / 5000) {
    goto Done;
  }
  mLastPoll = Now;
  Base = mHvXhcPage;
  Address = mMsi[1];
  Data = mMsi[mDataIndex];
  Vector = Data & 0xFF;
  Mode = (Data >> 8) & 7;
  if ((Address & 0xFFF00000U) != 0xFEE00000U ||
      (mDataIndex == 3 && mMsi[2] != 0) || Vector < 0x20 || Vector == 0xFF ||
      Mode > 1) {
    mPendingSince = 0;
    goto Done;
  }
  CapLen = *(volatile UINT8 *)(UINTN)Base;
  Rts = *(volatile UINT32 *)(UINTN)(Base + 0x18) & ~0x1FU;
  if (CapLen < 0x20 || CapLen > 0xF0 || Rts < 0x20 || Rts > 0x3FFFC0) {
    mPendingSince = 0;
    goto Done;
  }
  Op = (volatile UINT32 *)(UINTN)(Base + CapLen);
  Ir = (volatile UINT32 *)(UINTN)(Base + Rts + 0x20);
  Cmd = Op[0];
  Iman = Ir[0];
  if (Cmd == 0xFFFFFFFFU || Iman == 0xFFFFFFFFU ||
      (Cmd & 5) != 5 || (Op[1] & 1) != 0 || (Iman & 3) != 3) {
    mPendingSince = 0;
    goto Done;
  }
  if (mPendingSince == 0) {
    mPendingSince = Now;
    goto Done;
  }
  if (Now - mPendingSince < gHvTscPerSec / 2000) {
    goto Done;
  }
  Apic = (volatile UINT32 *)(UINTN)0xFEE00000;
  if ((Apic[0x300 / 4] & BIT12) != 0) {
    goto Done;
  }
  // Clear IP as the controller would on a successful MSI; preserve IE.
  // Deliver the pending event through xAPIC, retaining the message's
  // physical/logical destination and fixed/lowest-priority delivery.
  OldHigh = Apic[0x310 / 4];
  Ir[0] = (Iman & 2) | 1;
  Apic[0x310 / 4] = ((Address >> 12) & 0xFF) << 24;
  Apic[0x300 / 4] = Vector | (Mode << 8) |
                    ((Address & BIT2) ? BIT11 : 0) | BIT14;
  for (Spin = 0; Spin < 1000 && (Apic[0x300 / 4] & BIT12); Spin++) {
    CpuPause ();
  }
  Apic[0x310 / 4] = OldHigh;
  mPendingSince = 0;
Done:
  __sync_lock_release (&mBusy);
}

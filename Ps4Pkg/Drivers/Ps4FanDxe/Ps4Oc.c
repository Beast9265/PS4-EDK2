/** @file
  Ps4FanDxe: forced overclock of the Liverpool APU (docs/overclock-research.md).

  The clocks themselves are set; the P-state table (MSR C001_0064..006B) is
  not touched, so the fused P0 stays what it is.

  CPU: COFVID Control (MSR C001_0070) takes a core frequency ID, divisor ID
  and VID directly and moves the core there without a P-state change; COFVID
  Status (C001_0071) shows where the core is.  Whether the Family 16h core
  of Liverpool still implements C001_0070 is not documented, so it is probed
  on the BSP under a temporary #GP handler first, and the write is only done
  when its fid/did/vid bits read back the same as COFVID Status (same field
  layout as the P-state MSRs: fid [5:0], did [8:6], vid [16:9]).  The voltage
  goes up before the clock.

  GPU: SCLK = 12800 MHz / divider (CG_SCLK_CNTL [6:0]).  The divider is
  written through the SAMU proxy (the way the system software writes the
  clock registers), read through SMC_IND; VDDNB is raised first through
  VDDNB_REQUEST (sequence of ps4-linux liverpool_clk.c, which only ever goes
  to the fused top - here the divider goes below it).

  Every step and every register value goes to the serial log.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PciLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/Cpu.h>
#include <Protocol/MpService.h>
#include "Ps4Oc.h"

#define MSR_COFVID_CTL     0xC0010070
#define MSR_COFVID_STS     0xC0010071
#define COFVID_FID_MASK    0x3FULL
#define COFVID_DID_SHIFT   6
#define COFVID_VID_SHIFT   9
#define COFVID_VID_MASK    (0xFFULL << COFVID_VID_SHIFT)
#define COFVID_LOW_MASK    0x1FFFFULL        // fid, did, vid
#define CPU_POLL           1000000

#define VID_PER_STEP       2                 // SVI2: 6.25 mV per VID code, 12.5 mV per step

// GPU (Liverpool, PCI 0:1.0); register BAR at config 0x24
#define GPU_PCI            PCI_LIB_ADDRESS (0, 1, 0, 0)
#define MM_SMC_IND_INDEX   0x200
#define MM_SMC_IND_DATA    0x204
#define SAMU_IDX           0x22000
#define SAMU_DAT           0x22004
#define SAMU_CMD           0x22070
#define SAMU_ADDR          0x22074
#define SAMU_DATA          0x22078
#define SAMU_STAT          0x2207C
#define SAMU_DOOR_IDX      0x32
#define SAMU_POLL_IDX      0x4A
#define SAMU_OP_WRITE      0xA505
#define SAMU_OP_READ       0xA404
#define SAMU_POLL          1000000

#define CG_SCLK_CNTL       0xC050008C
#define   SCLK_DIV_MASK    0x7F
#define   SCLK_DIRCNTL_EN  BIT8
#define CG_SCLK_STATUS     0xC0500090
#define VDDNB_REQUEST      0xC0200090
#define VDDNB_STATUS       0xC0200094
#define GPU_VID_MIN        0x58              // highest voltage ps4-linux ever asks for
#define GPU_POLL           100001

// ---------------------------------------------------------------- CPU

STATIC volatile BOOLEAN  mGp;
STATIC UINT64            mCpuTarget;         // COFVID Control value for every core
STATIC UINT64            mCpuStep;           // first step: new VID, old fid

STATIC
VOID
EFIAPI
GpHandler (
  IN EFI_EXCEPTION_TYPE  Type,
  IN EFI_SYSTEM_CONTEXT  Ctx
  )
{
  mGp = TRUE;
  Ctx.SystemContextX64->Rip += 2;            // rdmsr / wrmsr: 0F 32 / 0F 30
}

/** Read an MSR that may not exist. **/
STATIC
BOOLEAN
SafeReadMsr (
  IN  EFI_CPU_ARCH_PROTOCOL  *Cpu,
  IN  UINT32                 Msr,
  OUT UINT64                 *Value
  )
{
  if ((Cpu == NULL) || EFI_ERROR (Cpu->RegisterInterruptHandler (Cpu, EXCEPT_X64_GP_FAULT, GpHandler))) {
    return FALSE;
  }

  mGp    = FALSE;
  *Value = AsmReadMsr64 (Msr);
  Cpu->RegisterInterruptHandler (Cpu, EXCEPT_X64_GP_FAULT, NULL);
  return !mGp;
}

STATIC
VOID
CofvidGo (
  IN UINT64  Value
  )
{
  UINTN  T;

  AsmWriteMsr64 (MSR_COFVID_CTL, Value);
  for (T = 0; (T < CPU_POLL) && ((AsmReadMsr64 (MSR_COFVID_STS) & COFVID_LOW_MASK) != (Value & COFVID_LOW_MASK)); T++) {
    CpuPause ();
  }
}

STATIC
VOID
EFIAPI
CpuApplyOne (
  IN OUT VOID  *Buffer
  )
{
  if (mCpuStep != mCpuTarget) {
    CofvidGo (mCpuStep);                     // voltage first
  }

  CofvidGo (mCpuTarget);
}

STATIC
VOID
CpuApply (
  IN CONST PS4_CONFIG  *Cfg
  )
{
  EFI_CPU_ARCH_PROTOCOL     *Cpu = NULL;
  EFI_MP_SERVICES_PROTOCOL  *Mp  = NULL;
  UINT64                    Sts, Ctl;
  UINTN                     Did, Fid, Vid, NewVid;

  gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu);
  if (!SafeReadMsr (Cpu, MSR_COFVID_STS, &Sts)) {
    DEBUG ((DEBUG_WARN, "PS4 OC: CPU: no COFVID Status MSR, CPU clock left alone\n"));
    return;
  }

  if (!SafeReadMsr (Cpu, MSR_COFVID_CTL, &Ctl)) {
    DEBUG ((DEBUG_WARN, "PS4 OC: CPU: COFVID Control MSR not implemented (sts %lx), CPU clock left alone\n", Sts));
    return;
  }

  DEBUG ((DEBUG_INFO, "PS4 OC: CPU: COFVID ctl %lx sts %lx (max COF %d MHz)\n", Ctl, Sts,
    (UINTN)(RShiftU64 (Sts, 49) & 0x3F) * 100));
  if ((Ctl & COFVID_LOW_MASK) != (Sts & COFVID_LOW_MASK)) {
    DEBUG ((DEBUG_WARN, "PS4 OC: CPU: COFVID control does not mirror the status, layout unknown - not written\n"));
    return;
  }

  Did = (UINTN)(Sts >> COFVID_DID_SHIFT) & 7;
  Fid = ((UINTN)Cfg->OcCpuMhz << Did) / 100;
  if ((Fid < 0x10) || (Fid - 0x10 > 0x3F)) {
    DEBUG ((DEBUG_WARN, "PS4 OC: CPU: %d MHz not reachable with did %d\n", Cfg->OcCpuMhz, Did));
    return;
  }

  Vid    = (UINTN)((Sts & COFVID_VID_MASK) >> COFVID_VID_SHIFT);
  NewVid = Vid - MIN (Vid, (UINTN)MIN (Cfg->OcCpuVid, PS4_OC_VID_STEPS_MAX) * VID_PER_STEP);   // lower VID = higher voltage

  mCpuStep   = (Ctl & ~COFVID_VID_MASK) | LShiftU64 (NewVid, COFVID_VID_SHIFT);
  mCpuTarget = (mCpuStep & ~COFVID_FID_MASK) | (Fid - 0x10);
  DEBUG ((DEBUG_INFO, "PS4 OC: CPU: %d MHz (fid %02x did %d) VID %02x -> %02x, every core\n",
    Cfg->OcCpuMhz, Fid - 0x10, Did, Vid, NewVid));

  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiMpServiceProtocolGuid, NULL, (VOID **)&Mp))) {
    Mp->StartupAllAPs (Mp, CpuApplyOne, FALSE, NULL, 2000000, NULL, NULL);
  }

  CpuApplyOne (NULL);
  DEBUG ((DEBUG_INFO, "PS4 OC: CPU: BSP COFVID sts now %lx (%a)\n", AsmReadMsr64 (MSR_COFVID_STS),
    ((AsmReadMsr64 (MSR_COFVID_STS) & COFVID_LOW_MASK) == (mCpuTarget & COFVID_LOW_MASK)) ? "taken" : "NOT taken"));
}

// ---------------------------------------------------------------- GPU

STATIC UINTN   mMmio;
STATIC UINT32  mSamuStat;           // last SAMU STAT (0 = ok)
STATIC UINTN   mSamuPolls;          // doorbell polls of the last SAMU access

STATIC
UINT32
SmcRead (
  UINT32  Reg
  )
{
  MmioWrite32 (mMmio + MM_SMC_IND_INDEX, Reg);
  return MmioRead32 (mMmio + MM_SMC_IND_DATA);
}

/** One SMC register access through the SAMU proxy (liverpool_smu.c). **/
STATIC
EFI_STATUS
SamuAccess (
  UINT32  Op,
  UINT32  Reg,
  UINT32  *Val
  )
{
  UINTN  T;

  MmioWrite32 (mMmio + SAMU_CMD, Op);
  MmioWrite32 (mMmio + SAMU_ADDR, Reg);
  if (Op == SAMU_OP_WRITE) {
    MmioWrite32 (mMmio + SAMU_DATA, *Val);
  }

  MmioWrite32 (mMmio + SAMU_IDX, SAMU_DOOR_IDX);
  MmioWrite32 (mMmio + SAMU_DAT, 1);
  mSamuStat = MAX_UINT32;
  for (T = 0; T < SAMU_POLL; T++) {
    MmioWrite32 (mMmio + SAMU_IDX, SAMU_POLL_IDX);
    if ((MmioRead32 (mMmio + SAMU_DAT) & 1) == 0) {
      mSamuPolls = T;
      mSamuStat  = MmioRead32 (mMmio + SAMU_STAT);
      if (mSamuStat != 0) {
        DEBUG ((DEBUG_WARN, "PS4 OC: SAMU %a %08x: STAT %08x after %d polls (cmd %08x addr %08x data %08x)\n",
          (Op == SAMU_OP_WRITE) ? "write" : "read", Reg, mSamuStat, T, MmioRead32 (mMmio + SAMU_CMD),
          MmioRead32 (mMmio + SAMU_ADDR), MmioRead32 (mMmio + SAMU_DATA)));
        return EFI_DEVICE_ERROR;
      }

      if (Op == SAMU_OP_READ) {
        *Val = MmioRead32 (mMmio + SAMU_DATA);
      }

      return EFI_SUCCESS;
    }

    CpuPause ();
  }

  mSamuPolls = T;
  DEBUG ((DEBUG_WARN, "PS4 OC: SAMU %a %08x: doorbell never cleared\n", (Op == SAMU_OP_WRITE) ? "write" : "read", Reg));
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
SamuWrite (
  UINT32  Reg,
  UINT32  Val
  )
{
  return SamuAccess (SAMU_OP_WRITE, Reg, &Val);
}

//
// Read-only SPLL picture (first step towards an SPLL overclock; nothing is
// written here).  Registers as named in ps4-linux liverpool_clk.c: the
// Liverpool CG_SPLL_* block at 0xC0500100.., the fuses, and the 0xC05002A0..
// 0xC05002E4 block that gladius_spll_911 programs on the Pro.  Each one is
// read both through SMC_IND and through the SAMU proxy.
//
STATIC CONST struct {
  UINT32         Reg;
  CONST CHAR8    *Name;
} mSpllRegs[] = {
  { 0xC0500004, "GCK_SCLK_FUSES"      },
  { 0xC050002C, "GCK_SPLL_FUSES"      },
  { 0xC0500080, "CG_SCLK_CNTL_80"     },
  { 0xC0500084, "CG_SCLK_STATUS_84"   },
  { 0xC050008C, "CG_SCLK_CNTL"        },
  { 0xC0500090, "CG_SCLK_STATUS"      },
  { 0xC0500100, "CG_SPLL_FUNC_CNTL"   },
  { 0xC0500104, "CG_SPLL_FUNC_CNTL_2" },
  { 0xC0500108, "CG_SPLL_FUNC_CNTL_3" },
  { 0xC050010C, "CG_SPLL_FUNC_CNTL_4" },
  { 0xC0500110, "CG_SPLL_FUNC_CNTL_5" },
  { 0xC0500114, "CG_SPLL_STATUS"      },
  { 0xC05002AC, "SPLL_2AC"            },
  { 0xC05002B0, "SPLL_2B0"            },
  { 0xC05002B4, "SPLL_2B4"            },
  { 0xC05002C0, "SPLL_2C0"            },
  { 0xC05002C4, "SPLL_2C4"            },
  { 0xC05002DC, "SPLL_2DC"            },
  { 0xC05002E0, "SPLL_2E0"            },
  { 0xC05002E4, "SPLL_2E4 (FB)"       },
  { 0xE000304C, "SCLK_STARTUP_DID"    },
  { 0xC0200094, "VDDNB_STATUS"        },
};

STATIC
VOID
SpllDump (
  VOID
  )
{
  UINTN       I;
  UINT32      Ind, Sam, Cntl, Fb;
  EFI_STATUS  Status;

  for (I = 0; I < ARRAY_SIZE (mSpllRegs); I++) {
    Ind    = SmcRead (mSpllRegs[I].Reg);
    Sam    = 0;
    Status = SamuAccess (SAMU_OP_READ, mSpllRegs[I].Reg, &Sam);
    DEBUG ((DEBUG_INFO, "PS4 OC: SPLL %08x %-20a ind %08x samu %08x (%r, stat %x)\n",
      mSpllRegs[I].Reg, mSpllRegs[I].Name, Ind, Sam, Status, mSamuStat));
  }

  // decoded as liverpool_clk_force_max does
  Cntl = SmcRead (0xC0500100);
  Fb   = SmcRead (0xC0500108);
  DEBUG ((DEBUG_INFO, "PS4 OC: SPLL fuses: startup freq id %d, max freq id %d, startup SCLK DID %02x; PDIVA %d FBDIV %x\n",
    (SmcRead (0xC050002C) >> 1) & 0x3F, (SmcRead (0xC050002C) >> 7) & 0x3F, SmcRead (0xC0500004) & 0x7F,
    (Cntl >> 20) & 0x7F, Fb & 0x3FFFFFF));
  Fb = 0;
  SamuAccess (SAMU_OP_READ, 0xC05002E4, &Fb);
  DEBUG ((DEBUG_INFO, "PS4 OC: SPLL 2E4 %x = %d MHz by the Gladius formula ((MHz * 0x28f5c3) >> 10)\n",
    Fb, (UINTN)DivU64x32 (LShiftU64 (Fb, 10), 0x28F5C3)));
}

STATIC
EFI_STATUS
PollBit0 (
  UINT32  Reg
  )
{
  UINTN  T;

  for (T = 0; T < GPU_POLL; T++) {
    if ((SmcRead (Reg) & 1) != 0) {
      return EFI_SUCCESS;
    }
  }

  return EFI_TIMEOUT;
}

STATIC
VOID
GpuApply (
  IN CONST PS4_CONFIG  *Cfg
  )
{
  UINT32      Id, Cntl, Did, Target, Vid, NewVid;
  EFI_STATUS  Status;

  Id = PciRead32 (GPU_PCI);
  if ((Id & 0xFFFF) != 0x1002) {
    DEBUG ((DEBUG_WARN, "PS4 OC: GPU: no AMD GPU at 0:1.0 (%08x)\n", Id));
    return;
  }

  mMmio = PciRead32 (GPU_PCI + 0x24) & ~0xFu;
  if ((mMmio == 0) || ((PciRead16 (GPU_PCI + 4) & BIT1) == 0)) {
    DEBUG ((DEBUG_WARN, "PS4 OC: GPU: register BAR not enabled\n"));
    return;
  }

  SpllDump ();

  Target = (12800 + Cfg->OcGpuMhz / 2) / Cfg->OcGpuMhz;
  Cntl   = SmcRead (CG_SCLK_CNTL);
  Did    = Cntl & SCLK_DIV_MASK;
  Vid    = (SmcRead (VDDNB_STATUS) >> 1) & 0xFF;
  NewVid = MAX (GPU_VID_MIN, Vid - MIN (Vid, (UINT32)MIN (Cfg->OcGpuVid, PS4_OC_VID_STEPS_MAX) * VID_PER_STEP));
  DEBUG ((DEBUG_INFO, "PS4 OC: GPU %04x: SCLK divider %02x (%d MHz) -> %02x (%d MHz), VDDNB VID %02x -> %02x\n",
    Id >> 16, Did, (Did != 0) ? 12800 / Did : 0, Target, 12800 / Target, Vid, NewVid));

  //
  // Experiments (2026-12-04): the SAMU proxy answered STAT FFFFFFF3 (-13,
  // EACCES) for divider 0x0F.  1) the same register with its current value
  // through SAMU: refused per register or per value?  2) SMC_IND directly:
  // current value first, the target only when that went through; the old
  // value back on any failure.  The SAMU clock path below is not run.
  //
  {
    UINT32      Orig, Back;
    EFI_STATUS  S1, S2;
    BOOLEAN     Ok;

    Orig = SmcRead (CG_SCLK_CNTL);
    S1   = SamuWrite (CG_SCLK_CNTL, Orig);
    DEBUG ((DEBUG_INFO, "PS4 OC: EXP1 SAMU write CG_SCLK_CNTL=%08x (unchanged): %r, STAT %08x, polls %d, now %08x\n",
      Orig, S1, mSamuStat, mSamuPolls, SmcRead (CG_SCLK_CNTL)));

    MmioWrite32 (mMmio + MM_SMC_IND_INDEX, CG_SCLK_CNTL);
    MmioWrite32 (mMmio + MM_SMC_IND_DATA, Orig);
    Back = SmcRead (CG_SCLK_CNTL);
    S2   = PollBit0 (CG_SCLK_STATUS);
    Ok   = (Back == Orig) && !EFI_ERROR (S2);
    DEBUG ((DEBUG_INFO, "PS4 OC: EXP2a SMC_IND write CG_SCLK_CNTL=%08x (unchanged): read back %08x, status %08x (%r)\n",
      Orig, Back, SmcRead (CG_SCLK_STATUS), S2));

    if (Ok && (Target >= 8) && (Target < (Orig & SCLK_DIV_MASK))) {
      UINT32  New = (Orig & ~SCLK_DIV_MASK) | Target;

      MmioWrite32 (mMmio + MM_SMC_IND_INDEX, CG_SCLK_CNTL);
      MmioWrite32 (mMmio + MM_SMC_IND_DATA, New);
      Back = SmcRead (CG_SCLK_CNTL);
      S2   = PollBit0 (CG_SCLK_STATUS);
      DEBUG ((DEBUG_INFO, "PS4 OC: EXP2b SMC_IND write CG_SCLK_CNTL=%08x (%d MHz): read back %08x, status %08x (%r)\n",
        New, 12800 / Target, Back, SmcRead (CG_SCLK_STATUS), S2));
      if ((Back != New) || EFI_ERROR (S2)) {
        MmioWrite32 (mMmio + MM_SMC_IND_INDEX, CG_SCLK_CNTL);
        MmioWrite32 (mMmio + MM_SMC_IND_DATA, Orig);
        S2 = PollBit0 (CG_SCLK_STATUS);
        DEBUG ((DEBUG_INFO, "PS4 OC: EXP2b restored %08x: read back %08x (%r)\n", Orig, SmcRead (CG_SCLK_CNTL), S2));
      }
    } else if (!Ok) {
      MmioWrite32 (mMmio + MM_SMC_IND_INDEX, CG_SCLK_CNTL);
      MmioWrite32 (mMmio + MM_SMC_IND_DATA, Orig);
      DEBUG ((DEBUG_INFO, "PS4 OC: EXP2a failed, %08x written back, target not tried\n", Orig));
    }

    return;
  }

  if ((Did < 8) || (Did > 0x3F) || (Target < 8) || (Target >= Did)) {
    DEBUG ((DEBUG_WARN, "PS4 OC: GPU: divider not in the expected range or no raise, left alone\n"));
    return;
  }

  if (NewVid < Vid) {
    Status = SamuWrite (VDDNB_REQUEST, NewVid * 2 + 1);
    if (!EFI_ERROR (Status)) {
      Status = PollBit0 (VDDNB_STATUS);
    }

    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "PS4 OC: GPU: VID %02x failed (%r), clock left alone\n", NewVid, Status));
      return;
    }
  }

  Status = SamuWrite (CG_SCLK_CNTL, Cntl & ~SCLK_DIRCNTL_EN);
  if (!EFI_ERROR (Status)) {
    Status = PollBit0 (CG_SCLK_STATUS);
  }

  if (!EFI_ERROR (Status)) {
    Status = SamuWrite (CG_SCLK_CNTL, (SmcRead (CG_SCLK_CNTL) & ~SCLK_DIV_MASK) | Target);
  }

  if (!EFI_ERROR (Status)) {
    Status = PollBit0 (CG_SCLK_STATUS);
  }

  Cntl = SmcRead (CG_SCLK_CNTL);
  DEBUG ((DEBUG_INFO, "PS4 OC: GPU: %r, divider now %02x (%d MHz), VDDNB VID %02x\n", Status,
    Cntl & SCLK_DIV_MASK, ((Cntl & SCLK_DIV_MASK) != 0) ? 12800 / (Cntl & SCLK_DIV_MASK) : 0,
    (SmcRead (VDDNB_STATUS) >> 1) & 0xFF));
}

VOID
Ps4OcApply (
  IN CONST PS4_CONFIG  *Cfg
  )
{
  if ((Cfg->OcCpuMhz == 0) && (Cfg->OcGpuMhz == 0)) {
    return;
  }

  if (Cfg->OcCpuMhz != 0) {
    CpuApply (Cfg);
  }

  if (Cfg->OcGpuMhz != 0) {
    GpuApply (Cfg);
  }
}

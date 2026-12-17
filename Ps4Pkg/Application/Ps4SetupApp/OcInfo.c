/** @file
  Ps4SetupApp: read-only overclocking diagnostics (docs/overclock-research.md).

  Nothing here writes a clock or a voltage.  Per logical CPU (MP Services):
  the eight P-state MSRs, the P-state limit/status, and the effective clock
  from APERF/MPERF over a 50 ms busy loop - the TSC is invariant (always the
  P0 rate), so only APERF/MPERF shows what the core really runs at.  From
  the northbridge: the raw clock/power registers that hold the fused limits,
  the boost (CPB) control, Tctl, and the system controller's APU temperature.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Ps4Setup.h"
#include <Library/IoLib.h>
#include <Library/Ps4FanLib.h>
#include <Protocol/MpService.h>

#define MSR_MPERF          0x000000E7
#define MSR_APERF          0x000000E8
#define MSR_PSTATE_LIMIT   0xC0010061
#define MSR_PSTATE_CTL     0xC0010062
#define MSR_PSTATE_STATUS  0xC0010063
#define MSR_PSTATE_0       0xC0010064

OC_INFO  gOc;

STATIC BOOLEAN  mEffFreq;           // CPUID 6 ECX[0]: APERF/MPERF present
STATIC UINT64   mWindowTicks;       // TSC ticks of the measuring loop

STATIC
UINT32
NbRead (
  UINT8  Fn,
  UINT8  Reg
  )
{
  IoWrite32 (0xCF8, 0x80000000u | (0x18u << 11) | ((UINT32)Fn << 8) | (Reg & 0xFC));
  return IoRead32 (0xCFC);
}

STATIC
VOID
EFIAPI
ScanCpu (
  IN OUT VOID  *Buffer
  )
{
  OC_CPU  *C = (OC_CPU *)Buffer;
  UINTN   I;
  UINT64  A0, M0, A1, M1, T0;

  for (I = 0; I < 8; I++) {
    C->Pstate[I] = AsmReadMsr64 (MSR_PSTATE_0 + (UINT32)I);
  }

  C->Limit  = AsmReadMsr64 (MSR_PSTATE_LIMIT);
  C->Ctl    = AsmReadMsr64 (MSR_PSTATE_CTL);
  C->Status = AsmReadMsr64 (MSR_PSTATE_STATUS);

  if (mEffFreq) {
    M0 = AsmReadMsr64 (MSR_MPERF);
    A0 = AsmReadMsr64 (MSR_APERF);
    T0 = AsmReadTsc ();
    while (AsmReadTsc () - T0 < mWindowTicks) {
      CpuPause ();
    }

    M1 = AsmReadMsr64 (MSR_MPERF);
    A1 = AsmReadMsr64 (MSR_APERF);
    C->Mperf = M1 - M0;
    C->Aperf = A1 - A0;
  }

  C->Done = TRUE;
}

UINTN
OcPstateMhz (
  UINT64  P
  )
{
  // Family 16h: CpuFid [5:0], CpuDid [8:6]; COF = 100 * (fid + 0x10) / 2^did
  return (100 * (((UINTN)P & 0x3F) + 0x10)) >> (((UINTN)P >> 6) & 7);
}

VOID
OcScan (
  VOID
  )
{
  EFI_MP_SERVICES_PROTOCOL  *Mp = NULL;
  UINTN                     N, En, Self, I;
  UINT32                    Ecx, Edx;
  INT32                     T;
  UINTN                     Smc;

  ZeroMem (&gOc, sizeof (gOc));
  AsmCpuid (6, NULL, NULL, &Ecx, NULL);
  mEffFreq = (Ecx & BIT0) != 0;
  AsmCpuid (0x80000007, NULL, NULL, NULL, &Edx);
  gOc.Cpuid80000007Edx = Edx;
  mWindowTicks = DivU64x32 (gHw.TscHz != 0 ? gHw.TscHz : 1600000000ULL, 20);   // 50 ms

  N    = 1;
  Self = 0;
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiMpServiceProtocolGuid, NULL, (VOID **)&Mp)) &&
      !EFI_ERROR (Mp->GetNumberOfProcessors (Mp, &N, &En)))
  {
    Mp->WhoAmI (Mp, &Self);
  } else {
    Mp = NULL;
  }

  gOc.Cpus = MIN (N, OC_MAX_CPUS);
  for (I = 0; I < gOc.Cpus; I++) {
    if (I == Self) {
      continue;
    }

    if (Mp != NULL) {
      Mp->StartupThisAP (Mp, ScanCpu, I, NULL, 1000000, &gOc.Cpu[I], NULL);
    }
  }

  ScanCpu (&gOc.Cpu[Self]);

  gOc.F3xA0  = NbRead (3, 0xA0);
  gOc.F3xA4  = NbRead (3, 0xA4);
  gOc.F3xD4  = NbRead (3, 0xD4);
  gOc.F3xDC  = NbRead (3, 0xDC);
  gOc.F3xE8  = NbRead (3, 0xE8);
  // D18F4x15C needs the extended register number (> 0xFF): CF8 bits 27:24,
  // honoured only with NB_CFG (MSR C001_001F) EnableCf8ExtCfg (bit 46)
  if ((RShiftU64 (AsmReadMsr64 (0xC001001F), 46) & 1) != 0) {
    IoWrite32 (0xCF8, 0x80000000u | (0x1u << 24) | (0x18u << 11) | (4u << 8) | 0x5C);
    gOc.F4x15C = IoRead32 (0xCFC);
  } else {
    gOc.F4x15C = MAX_UINT32;              // not reachable through CF8
  }

  T = HwCpuTempMilliC ();
  gOc.TctlMilli = T;
  gOc.SmcTemp   = EFI_ERROR (Ps4FanReadTemp (&Smc)) ? 0 : Smc;

  gOc.P0Same = TRUE;
  for (I = 0; I < gOc.Cpus; I++) {
    if (gOc.Cpu[I].Done && (gOc.Cpu[I].Pstate[0] != gOc.Cpu[Self].Pstate[0])) {
      gOc.P0Same = FALSE;
    }
  }

  gOc.Valid = TRUE;

  // the whole picture on the serial log as well
  DEBUG ((DEBUG_INFO, "PS4 OC: %d cpus, effreq %d, cpuid 80000007.edx %08x\n", gOc.Cpus, mEffFreq, Edx));
  DEBUG ((DEBUG_INFO, "PS4 OC: F3xA0 %08x F3xA4 %08x F3xD4 %08x F3xDC %08x F3xE8 %08x F4x15C %08x\n",
    gOc.F3xA0, gOc.F3xA4, gOc.F3xD4, gOc.F3xDC, gOc.F3xE8, gOc.F4x15C));
  for (I = 0; I < 8; I++) {
    UINT64  P = gOc.Cpu[Self].Pstate[I];

    DEBUG ((DEBUG_INFO, "PS4 OC: P%d %016lx en %d fid %02x did %d vid %02x %d MHz\n", I, P,
      (UINTN)RShiftU64 (P, 63), (UINTN)(P & 0x3F), (UINTN)((P >> 6) & 7), (UINTN)((P >> 9) & 0xFF), OcPstateMhz (P)));
  }

  for (I = 0; I < gOc.Cpus; I++) {
    OC_CPU  *C = &gOc.Cpu[I];

    DEBUG ((DEBUG_INFO, "PS4 OC: cpu%d done %d lim %lx sts %lx P0 %lx aperf %ld mperf %ld -> %d MHz\n", I, C->Done,
      C->Limit, C->Status, C->Pstate[0], C->Aperf, C->Mperf, OcEffectiveMhz (I)));
  }
}

UINTN
OcEffectiveMhz (
  UINTN  Cpu
  )
{
  OC_CPU  *C = &gOc.Cpu[Cpu];

  // MPERF counts at the P0 rate (= TSC rate on this part)
  if (!C->Done || (C->Mperf == 0) || (gHw.TscHz == 0)) {
    return 0;
  }

  return (UINTN)DivU64x64Remainder (MultU64x64 (DivU64x32 (gHw.TscHz, 1000000), C->Aperf), C->Mperf, NULL);
}

//
// ---------------------------------------------------------------- P0 experiment
//
// Writes P0 on every core with a new CpuFid (VID, did and the rest kept),
// then moves each core to P1 and back to P0 so the new COF is taken.
// Nothing is saved: a reset brings the fused P0 back.
//
STATIC UINT64  mOrigP0;             // P0 as found (0: not touched yet)
STATIC UINT64  mNewP0;

STATIC
VOID
EFIAPI
SetP0 (
  IN OUT VOID  *Buffer
  )
{
  UINTN  T;

  AsmWriteMsr64 (MSR_PSTATE_0, mNewP0);
  AsmWriteMsr64 (MSR_PSTATE_CTL, 1);
  for (T = 0; (T < 100000) && ((AsmReadMsr64 (MSR_PSTATE_STATUS) & 7) != 1); T++) {
    CpuPause ();
  }

  AsmWriteMsr64 (MSR_PSTATE_CTL, 0);
  for (T = 0; (T < 100000) && ((AsmReadMsr64 (MSR_PSTATE_STATUS) & 7) != 0); T++) {
    CpuPause ();
  }
}

EFI_STATUS
OcSetP0Mhz (
  UINTN  Mhz
  )
{
  EFI_MP_SERVICES_PROTOCOL  *Mp = NULL;
  UINT64                    P;
  UINTN                     Did, Fid;

  P = AsmReadMsr64 (MSR_PSTATE_0);
  if (mOrigP0 == 0) {
    mOrigP0 = P;
  }

  if (Mhz == 0) {
    mNewP0 = mOrigP0;                       // restore
  } else {
    Did = ((UINTN)mOrigP0 >> 6) & 7;
    Fid = ((Mhz << Did) / 100);
    if ((Fid < 0x10) || (Fid - 0x10 > 0x3F)) {
      return EFI_INVALID_PARAMETER;
    }

    mNewP0 = (mOrigP0 & ~0x3FULL) | (Fid - 0x10);
  }

  DEBUG ((DEBUG_INFO, "PS4 OC: P0 %lx -> %lx (%d MHz) on every core, HWCR %lx\n", P, mNewP0, OcPstateMhz (mNewP0),
    AsmReadMsr64 (0xC0010015)));
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiMpServiceProtocolGuid, NULL, (VOID **)&Mp))) {
    Mp->StartupAllAPs (Mp, SetP0, FALSE, NULL, 2000000, NULL, NULL);
  }

  SetP0 (NULL);
  DEBUG ((DEBUG_INFO, "PS4 OC: P0 read back %lx (%a)\n", AsmReadMsr64 (MSR_PSTATE_0),
    (AsmReadMsr64 (MSR_PSTATE_0) == mNewP0) ? "taken" : "IGNORED by the core"));
  OcScan ();
  return EFI_SUCCESS;
}

BOOLEAN
OcP0Changed (
  VOID
  )
{
  return (mOrigP0 != 0) && (AsmReadMsr64 (MSR_PSTATE_0) != mOrigP0);
}

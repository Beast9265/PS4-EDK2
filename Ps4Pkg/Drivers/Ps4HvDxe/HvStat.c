/** @file
  Ps4HvDxe: host-side console output and exit statistics (issue #29).

  UART: HvPutc used to wait for the transmitter before every character
  (115200 baud: ~87 us each) inside a #VMEXIT, with interrupts held.  Now
  the text goes into a ring buffer and is pushed into the UART only as far
  as the transmitter takes it without waiting - from the end of every exit
  and from the I/O core's loop.  A full ring drops characters (counted).
  hv.uartasync=off (or HvUartFlush, used before a halt or a reset) brings
  back the old synchronous output.

  Statistics (hv.stats): per CPU and exit kind, count / total / max TSC time
  of the exit, plus what HvNvme.c reports (command latency, lock waits).  A
  compact summary goes to the ring once a minute.

  Host-side code: HvExit.c rules (no services, no pointer-valued globals that
  SetVirtualAddressMap would relocate).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "HvDisk.h"
#include "HvBaikalUsb.h"

#define V_EXITCODE   0x070
#define V_EXITINFO2  0x080

#define RING_SIZE    16384                       // power of two
#define HV_CPUS      8

// what the driver sets before launch (Ps4HvDxe.c)
UINT32  gHvStatOn   = 1;
UINT32  gHvUartAsync = 1;
UINT64  gHvTscPerSec = 1600000000ULL;
UINT64  gHvUartMmio = 0xD0340000ULL;             // PS4: Belize UART, 32-bit register stride
UINT32  gHvUartPort = 0;                         // QEMU test bed: 16550 at this I/O port instead
extern UINT64  mHvXhcPage;

STATIC CHAR8            mRing[RING_SIZE];
STATIC volatile UINT32  mRingLock;
STATIC volatile UINT32  mRingHead;               // next write
STATIC volatile UINT32  mRingTail;               // next read
STATIC UINT32           mFifo;                   // bytes the transmitter takes once THRE is set
STATIC volatile UINT32  mSync;
STATIC volatile UINT64  mDropped;

enum { K_CPUID, K_MSR, K_IO, K_NVME, K_XHC, K_APIC, K_VMMCALL, K_CR8, K_OTHER, K_COUNT };
// names back to back: no pointer table (SetVirtualAddressMap would relocate it)
STATIC CONST CHAR8  mKindNames[] = "cpuid\0msr\0io\0nvme\0xhc\0apic\0vmmcall\0cr8\0other\0";

typedef struct {
  UINT64    Count[K_COUNT];
  UINT64    Ticks[K_COUNT];
  UINT64    Max[K_COUNT];
  UINT64    LastCount[K_COUNT];
  UINT64    LastTicks[K_COUNT];
} HV_CPU_STAT;

STATIC HV_CPU_STAT      mCpu[HV_CPUS];
STATIC volatile UINT64  mNextReport;
STATIC UINT64           mStart;

// NVMe (updated under the NVMe lock, HvNvme.c)
#define LAT_BUCKETS  8                           // < 1, 2, 5, 10, 20, 50, 100 ms, more
STATIC CONST UINT32  mLatMs[LAT_BUCKETS - 1] = { 1, 2, 5, 10, 20, 50, 100 };
STATIC UINT64        mLat[LAT_BUCKETS];
STATIC UINT64        mLatMax;
STATIC UINT64        mLatTicks;
STATIC UINT64        mLatCount;
STATIC volatile UINT64  mLockWaits;
STATIC volatile UINT64  mLockTicks;
STATIC volatile UINT64  mLockMax;

STATIC
VOID
Cp (
  OUT CHAR8        *D,
  IN  CONST CHAR8  *S,
  IN  UINTN        N
  )
{
  while (N-- > 0) {
    *D++ = *S++;
  }
}

UINT64
HvTsc (
  VOID
  )
{
  UINT32  Lo, Hi;

  __asm__ __volatile__ ("rdtsc" : "=a" (Lo), "=d" (Hi));
  return ((UINT64)Hi << 32) | Lo;
}

//
// UART
//

STATIC
UINT32
UartRd (
  IN UINTN  Reg
  )
{
  if (gHvUartPort != 0) {
    UINT8  V;

    __asm__ __volatile__ ("inb %w1, %0" : "=a" (V) : "Nd" ((UINT16)(gHvUartPort + Reg)));
    return V;
  }

  return ((volatile UINT32 *)(UINTN)gHvUartMmio)[Reg];
}

STATIC
VOID
UartWr (
  IN UINTN  Reg,
  IN UINT8  V
  )
{
  if (gHvUartPort != 0) {
    __asm__ __volatile__ ("outb %0, %w1" : : "a" (V), "Nd" ((UINT16)(gHvUartPort + Reg)));
    return;
  }

  ((volatile UINT32 *)(UINTN)gHvUartMmio)[Reg] = V;
}

STATIC
VOID
UartPutSync (
  IN CHAR8  C
  )
{
  while ((UartRd (5) & 0x20) == 0) {
  }

  UartWr (0, (UINT8)C);
}

STATIC
BOOLEAN
TryLock (
  IN volatile UINT32  *L
  )
{
  return __sync_lock_test_and_set (L, 1) == 0;
}

STATIC volatile UINT32  mHvLeaving;
STATIC volatile UINT32  mHvHalted;        // bit per APIC ID: that CPU reached the halt below
volatile UINT32         gHvLastExit[8];   // per APIC ID: 0x80000000 | exit code while in the host, 0 in its guest

/**
  The CPU that leaves for a warm reset gets every other CPU out of its guest
  and into a halt first, while the host's memory is still the host's.

  A CPU left running its guest (Windows stops the others where they are at a
  bugcheck) stays under this host after the loader and the next firmware
  have reused the host's code, VMCBs and nested page tables.  Seen four
  times on 2026-12-05, after bugchecks on CPUs 5, 6 and 7: APIC 0 never
  arrived in the next firmware ("Find 7 processors"), Windows then started
  no AP at all and ran on one CPU with the Ethernet and GPU interrupts lost.
  An INIT sent from here did not help, and neither did APIC_BASE.BSP.

  Every VMCB intercepts NMI (Ps4HvDxe.c), so an NMI IPI is a way into each
  CPU's host whatever its guest is doing: the NMI exit calls HvSpinCheck,
  which sees mHvLeaving and halts with GIF set, where the firmware's INIT
  takes the CPU at once.  The halt is acknowledged; a CPU that does not
  acknowledge within 200 ms is named on the UART with the last exit it
  took, which is where to look next.
**/
VOID
EFIAPI
HvLeave (
  VOID
  )
{
  UINT32  Self = (*(volatile UINT32 *)(UINTN)0xFEE00020 >> 24) & 7;
  UINT64  T0;
  UINTN   Id;

  mHvHalted  = 0;
  mHvLeaving = 0x100 | Self;                                            // the leaving CPU itself goes on
  *(volatile UINT32 *)(UINTN)0xFEE00300 = 0x000C4400;                   // NMI, all excluding self
  T0 = HvTsc ();
  while (((mHvHalted | (1U << Self)) != 0xFF) && (HvTsc () - T0 < gHvTscPerSec / 5)) {
    __asm__ __volatile__ ("pause");
  }

  if ((mHvHalted | (1U << Self)) != 0xFF) {
    // A CPU that Windows froze in its bugcheck NMI handler never IRETs, so the NMI above stays blocked.
    // An INIT is not blocked by that and exits (INIT intercept, HvExit.c), the CPU halts with GIF set.
    *(volatile UINT32 *)(UINTN)0xFEE00300 = 0x000C4500;                 // INIT, all excluding self
    T0 = HvTsc ();
    while (((mHvHalted | (1U << Self)) != 0xFF) && (HvTsc () - T0 < gHvTscPerSec / 5)) {
      __asm__ __volatile__ ("pause");
    }
  }

  for (Id = 0; Id < 8; Id++) {
    if ((Id != Self) && ((mHvHalted & (1U << Id)) == 0)) {
      HvPuts ("PS4HV leave: CPU ");
      HvPutHex (Id, 2);
      HvPuts (" did not halt, last exit ");
      HvPutHex (gHvLastExit[Id], 8);
      HvPutc ('\n');
    }
  }
}

VOID
HvSpinCheck (
  VOID
  )
{
  UINT32  Self = (*(volatile UINT32 *)(UINTN)0xFEE00020 >> 24) & 7;

  if ((mHvLeaving != 0) && (mHvLeaving != (0x100 | Self))) {
    // Not the boot processor of what comes next (the leaving CPU takes that
    // bit, Hv.nasm .leave): with APIC_BASE.BSP set an INIT runs the reset
    // vector instead of waiting for a start-up IPI.
    UINT32  Lo, Hi;

    __asm__ __volatile__ ("rdmsr" : "=a" (Lo), "=d" (Hi) : "c" (0x1B));
    Lo &= ~(UINT32)BIT8;
    __asm__ __volatile__ ("wrmsr" : : "a" (Lo), "d" (Hi), "c" (0x1B));
    __sync_fetch_and_or (&mHvHalted, 1U << Self);
    __asm__ __volatile__ ("cli\n\tstgi\n1:\n\thlt\n\tjmp 1b" ::: "memory");
  }
}

STATIC
VOID
SpinLock (
  IN volatile UINT32  *L
  )
{
  while (!TryLock (L)) {
    __asm__ __volatile__ ("pause");
    HvSpinCheck ();
  }
}

STATIC
VOID
SpinUnlock (
  IN volatile UINT32  *L
  )
{
  __sync_lock_release (L);
}

/**
  Push what the transmitter takes right now, without waiting.  Any CPU may
  call it; whoever does not get the lock just leaves it to the next one.
**/
VOID
HvUartPump (
  VOID
  )
{
  UINT32  N;

  if ((mRingHead == mRingTail) || !TryLock (&mRingLock)) {
    return;
  }

  if (mFifo == 0) {
    // 16550: IIR bits 7:6 = 11 when the FIFOs are enabled (16 bytes)
    mFifo = ((UartRd (2) & 0xC0) == 0xC0) ? 16 : 1;
  }

  if ((UartRd (5) & 0x20) != 0) {
    for (N = 0; (N < mFifo) && (mRingTail != mRingHead); N++) {
      UartWr (0, (UINT8)mRing[mRingTail & (RING_SIZE - 1)]);
      mRingTail++;
    }
  }

  SpinUnlock (&mRingLock);
}

/** Everything still in the ring out now, and synchronous output from here on. **/
VOID
EFIAPI
HvUartFlush (
  VOID
  )
{
  mSync = 1;
  SpinLock (&mRingLock);
  while (mRingTail != mRingHead) {
    UartPutSync (mRing[mRingTail & (RING_SIZE - 1)]);
    mRingTail++;
  }

  SpinUnlock (&mRingLock);
}

STATIC
VOID
PutLocked (
  IN CHAR8  C
  )
{
  if ((mSync != 0) || (gHvUartAsync == 0)) {
    UartPutSync (C);
    return;
  }

  if (mRingHead - mRingTail >= RING_SIZE) {
    mDropped++;
    return;
  }

  mRing[mRingHead & (RING_SIZE - 1)] = C;
  mRingHead++;
}

VOID
HvPuts (
  CONST CHAR8  *S
  )
{
  SpinLock (&mRingLock);                         // one string stays in one piece
  while (*S != 0) {
    PutLocked (*S++);
  }

  SpinUnlock (&mRingLock);
}

VOID
HvPutc (
  CHAR8  C
  )
{
  CHAR8  S[2];

  S[0] = C;
  S[1] = 0;
  HvPuts (S);
}

/** Hv.nasm's Putc (AL) lands here (MS ABI). **/
VOID
EFIAPI
HvPutcAsm (
  IN UINT64  C
  )
{
  HvPutc ((CHAR8)C);
}

VOID
HvPutHex (
  UINT64  V,
  UINTN   Digits
  )
{
  CHAR8  S[17];
  UINTN  I;

  if (Digits > 16) {
    Digits = 16;
  }

  for (I = 0; I < Digits; I++) {
    UINT8  N = (UINT8)((V >> ((Digits - 1 - I) * 4)) & 0xF);

    S[I] = (CHAR8)(N < 10 ? '0' + N : 'a' + N - 10);
  }

  S[Digits] = 0;
  HvPuts (S);
}

STATIC
UINTN
Dec (
  OUT CHAR8   *S,
  IN  UINT64  V
  )
{
  CHAR8  T[24];
  UINTN  N = 0, L = 0;

  do {
    T[N++] = (CHAR8)('0' + V % 10);
    V     /= 10;
  } while (V != 0);

  while (N > 0) {
    S[L++] = T[--N];
  }

  return L;
}

//
// Statistics
//

STATIC
UINT64
Us (
  IN UINT64  Ticks
  )
{
  UINT64  PerUs = gHvTscPerSec / 1000000;

  return (PerUs != 0) ? Ticks / PerUs : Ticks;
}

VOID
HvStatNvmeCmd (
  IN UINT64  Ticks
  )
{
  UINT64  Ms = Us (Ticks) / 1000;
  UINTN   B;

  if (gHvStatOn == 0) {
    return;
  }

  for (B = 0; (B < LAT_BUCKETS - 1) && (Ms >= mLatMs[B]); B++) {
  }

  mLat[B]++;
  mLatTicks += Ticks;
  mLatCount++;
  if (Ticks > mLatMax) {
    mLatMax = Ticks;
  }
}

VOID
HvStatLockWait (
  IN UINT64  Ticks
  )
{
  if (gHvStatOn == 0) {
    return;
  }

  mLockWaits++;                                  // called with the lock held
  mLockTicks += Ticks;
  if (Ticks > mLockMax) {
    mLockMax = Ticks;
  }
}

STATIC
UINTN
Kind (
  IN UINT8  *Vmcb
  )
{
  UINT64  Code = *(UINT64 *)(Vmcb + V_EXITCODE);
  UINT64  Gpa;

  switch (Code) {
    case 0x72: return K_CPUID;
    case 0x7C: return K_MSR;
    case 0x7B: return K_IO;
    case 0x81: return K_VMMCALL;
    case 0x18: return K_CR8;
    case 0x400:
      Gpa = *(UINT64 *)(Vmcb + V_EXITINFO2);
      if ((Gpa >= HV_NVME_GPA) && (Gpa < HV_NVME_GPA + HV_NVME_SIZE)) {
        return K_NVME;
      }

      if ((mHvXhcPage != 0) && ((Gpa & ~0xFFFULL) == mHvXhcPage)) {
        return K_XHC;
      }

      return K_APIC;
    default:
      return K_OTHER;
  }
}

STATIC
VOID
Report (
  VOID
  )
{
  CHAR8   L[320];
  UINTN   P, K, C;
  UINT64  Now = HvTsc ();

  P = 0;
  Cp (L, "PS4HV stat t=", 13);
  P += 13;
  P += Dec (L + P, (Now - mStart) / gHvTscPerSec);
  L[P++] = 's';
  Cp (L + P, " drop=", 6);
  P += 6;
  P += Dec (L + P, mDropped);
  L[P++] = '\n';
  L[P]   = 0;
  HvPuts (L);

  // per kind over all CPUs: count in the interval, average and max us; max per CPU
  for (K = 0; K < K_COUNT; K++) {
    UINT64  N = 0, T = 0, M = 0;

    for (C = 0; C < HV_CPUS; C++) {
      N += mCpu[C].Count[K] - mCpu[C].LastCount[K];
      T += mCpu[C].Ticks[K] - mCpu[C].LastTicks[K];
      mCpu[C].LastCount[K] = mCpu[C].Count[K];
      mCpu[C].LastTicks[K] = mCpu[C].Ticks[K];
      if (mCpu[C].Max[K] > M) {
        M = mCpu[C].Max[K];
      }

      mCpu[C].Max[K] = 0;                        // racy with the owner: only the max of an interval
    }

    if (N == 0) {
      continue;
    }

    P = 0;
    Cp (L, "PS4HV stat ", 11);
    P = 11;
    {
      CONST CHAR8  *Nm = mKindNames;
      UINTN        J;

      for (J = 0; J < K; J++) {
        while (*Nm++ != 0) {
        }
      }

      while (*Nm != 0) {
        L[P++] = *Nm++;
      }
    }

    Cp (L + P, " n=", 3);   P += 3;  P += Dec (L + P, N);
    Cp (L + P, " avg=", 5); P += 5;  P += Dec (L + P, Us (T / N));
    Cp (L + P, "us max=", 7); P += 7; P += Dec (L + P, Us (M));
    Cp (L + P, "us\n", 3);  P += 3;
    L[P] = 0;
    HvPuts (L);
  }

  if (mLatCount != 0) {
    P = 0;
    Cp (L, "PS4HV stat nvme cmds=", 21); P = 21;
    P += Dec (L + P, mLatCount);
    Cp (L + P, " avg=", 5); P += 5; P += Dec (L + P, Us (mLatTicks / mLatCount));
    Cp (L + P, "us max=", 7); P += 7; P += Dec (L + P, Us (mLatMax));
    Cp (L + P, "us ms<1,2,5,10,20,50,100,+:", 27); P += 27;
    for (K = 0; K < LAT_BUCKETS; K++) {
      L[P++] = (K == 0) ? ' ' : ',';
      P += Dec (L + P, mLat[K]);
      mLat[K] = 0;
    }

    L[P++] = '\n';
    L[P]   = 0;
    HvPuts (L);
    mLatCount = mLatTicks = mLatMax = 0;
  }

  if (mLockWaits != 0) {
    P = 0;
    Cp (L, "PS4HV stat nvmelock waits=", 26); P = 26;
    P += Dec (L + P, mLockWaits);
    Cp (L + P, " total=", 7); P += 7; P += Dec (L + P, Us (mLockTicks));
    Cp (L + P, "us max=", 7); P += 7; P += Dec (L + P, Us (mLockMax));
    Cp (L + P, "us\n", 3); P += 3;
    L[P] = 0;
    HvPuts (L);
    mLockWaits = mLockTicks = mLockMax = 0;
  }
}

/** Once a minute, from whichever CPU gets there first. **/
VOID
HvStatPoll (
  VOID
  )
{
  UINT64  Now, Next;

  if (gHvStatOn == 0) {
    return;
  }

  Now  = HvTsc ();
  Next = mNextReport;
  if (Next == 0) {
    if (__sync_bool_compare_and_swap (&mNextReport, 0, Now + 60 * gHvTscPerSec)) {
      mStart = Now;
    }

    return;
  }

  if ((Now >= Next) && __sync_bool_compare_and_swap (&mNextReport, Next, Now + 60 * gHvTscPerSec)) {
    Report ();
  }
}

/**
  End of every exit (Hv.nasm .resume_guest): account the exit that began at
  T0 on CPU Cpu (its local APIC ID), then move console output along.
**/
VOID
EFIAPI
HvExitTail (
  IN UINT8   *Vmcb,
  IN UINT64  T0,
  IN UINT64  Cpu
  )
{
  if (gHvStatOn != 0) {
    UINT64       D = HvTsc () - T0;
    UINTN        K = Kind (Vmcb);
    HV_CPU_STAT  *S = &mCpu[Cpu & (HV_CPUS - 1)];

    S->Count[K]++;
    S->Ticks[K] += D;
    if (D > S->Max[K]) {
      S->Max[K] = D;
    }

    HvStatPoll ();
  }

  HvBaikalUsbPoll ();
  HvNvmeWatch ();
  HvUartPump ();
}

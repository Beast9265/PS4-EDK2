/*
 * The handful of EDK2 library functions that the display sources phase4
 * builds unchanged need (Ps4DisplayDxe's AtomDisplay.c / Dce8.c / Bridge.c /
 * Mn864729.c, AtomBiosLib, Mn864729Lib, Ps4IccLib): debug output (UART +
 * early console), MMIO, the TSC time base, a bump allocator, memory/string
 * helpers and a small PrintLib.  Built with MdePkg's headers, so the types
 * and prototypes are EDK2's own.
 */
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PciCf8Lib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>

#pragma GCC visibility push(hidden)

void puts_(const char *s);   /* main.c: UART + early console */

/* ---------------------------------------------------------------- time (TSC, as UefiPayloadPkg's Ps4TscTimerLib) */
#define PS4_TSC_HZ  1593948000ULL

UINT64 EFIAPI GetPerformanceCounter (VOID)
{
  UINT32 Lo, Hi;
  __asm__ volatile ("rdtsc" : "=a" (Lo), "=d" (Hi));
  return ((UINT64)Hi << 32) | Lo;
}

UINT64 EFIAPI GetTimeInNanoSecond (IN UINT64 Ticks)
{
  return (Ticks / PS4_TSC_HZ) * 1000000000ULL + (Ticks % PS4_TSC_HZ) * 1000000000ULL / PS4_TSC_HZ;
}

UINTN EFIAPI MicroSecondDelay (IN UINTN MicroSeconds)
{
  UINT64 End = GetPerformanceCounter () + (UINT64)MicroSeconds * (PS4_TSC_HZ / 1000000ULL);
  while (GetPerformanceCounter () < End)
    __asm__ volatile ("pause");
  return MicroSeconds;
}

/* ---------------------------------------------------------------- MMIO / PCI */
UINT8  EFIAPI MmioRead8 (IN UINTN A)                 { return *(volatile UINT8 *)A; }
UINT8  EFIAPI MmioWrite8 (IN UINTN A, IN UINT8 V)    { *(volatile UINT8 *)A = V; return V; }
UINT32 EFIAPI MmioRead32 (IN UINTN A)                { return *(volatile UINT32 *)A; }
UINT32 EFIAPI MmioWrite32 (IN UINTN A, IN UINT32 V)  { *(volatile UINT32 *)A = V; return V; }

UINT32 EFIAPI PciCf8Read32 (IN UINTN Address)
{
  UINT32 V;
  UINT32 Cf8 = 0x80000000u | (UINT32)(Address & 0x0FFFFFFC);   /* PCI_CF8_LIB_ADDRESS: bus<<20|dev<<15|fn<<12|reg */
  Cf8 = 0x80000000u | (((Address >> 20) & 0xFF) << 16) | (((Address >> 15) & 0x1F) << 11) |
        (((Address >> 12) & 0x7) << 8) | (Address & 0xFC);
  __asm__ volatile ("outl %0, %1" : : "a" (Cf8), "Nd" ((UINT16)0xCF8));
  __asm__ volatile ("inl %1, %0" : "=a" (V) : "Nd" ((UINT16)0xCFC));
  return V;
}

/* ---------------------------------------------------------------- memory */
VOID *EFIAPI CopyMem (OUT VOID *D, IN CONST VOID *S, IN UINTN N)
{
  UINT8 *d = D; CONST UINT8 *s = S;
  if (d > s && d < s + N) { while (N--) d[N] = s[N]; }
  else { for (UINTN i = 0; i < N; i++) d[i] = s[i]; }
  return D;
}

VOID *EFIAPI SetMem (OUT VOID *B, IN UINTN N, IN UINT8 V)
{
  for (UINTN i = 0; i < N; i++) ((volatile UINT8 *)B)[i] = V;
  return B;
}

VOID *EFIAPI ZeroMem (OUT VOID *B, IN UINTN N) { return SetMem (B, N, 0); }

INTN EFIAPI CompareMem (IN CONST VOID *A, IN CONST VOID *B, IN UINTN N)
{
  CONST UINT8 *a = A, *b = B;
  for (UINTN i = 0; i < N; i++) if (a[i] != b[i]) return (INTN)a[i] - (INTN)b[i];
  return 0;
}

/* clang may emit calls to these for struct copies / zeroing */
void *memcpy (void *d, const void *s, unsigned long n) { return CopyMem (d, s, n); }
void *memset (void *d, int v, unsigned long n) { return SetMem (d, n, (UINT8)v); }

/* Bump allocator: the VBIOS copy, the ATOM context and its scratch area. Never freed (phase4 runs once). */
static UINT8  mHeap[512 * 1024] __attribute__ ((aligned (16)));
static UINTN  mHeapUsed;

VOID *EFIAPI AllocatePool (IN UINTN Size)
{
  Size = (Size + 15) & ~(UINTN)15;
  if (mHeapUsed + Size > sizeof (mHeap)) {
    puts_ ("phase4 heap exhausted\n");
    return NULL;
  }
  VOID *P = mHeap + mHeapUsed;
  mHeapUsed += Size;
  return P;
}

VOID *EFIAPI AllocateZeroPool (IN UINTN Size)
{
  VOID *P = AllocatePool (Size);
  return P ? ZeroMem (P, Size) : NULL;
}

VOID *EFIAPI AllocateCopyPool (IN UINTN Size, IN CONST VOID *Src)
{
  VOID *P = AllocatePool (Size);
  return P ? CopyMem (P, Src, Size) : NULL;
}

VOID EFIAPI FreePool (IN VOID *Buffer) { (void)Buffer; }

/* ---------------------------------------------------------------- BaseLib bits */
UINT16 EFIAPI ReadUnaligned16 (IN CONST VOID *B) { CONST UINT8 *p = (CONST UINT8 *)B; return (UINT16)(p[0] | (p[1] << 8)); }
UINT32 EFIAPI ReadUnaligned32 (IN CONST VOID *B) { CONST UINT8 *p = (CONST UINT8 *)B; return p[0] | (p[1] << 8) | (p[2] << 16) | ((UINT32)p[3] << 24); }
UINT64 EFIAPI DivU64x32 (IN UINT64 D, IN UINT32 V) { return D / V; }
UINT64 EFIAPI DivU64x32Remainder (IN UINT64 D, IN UINT32 V, OUT UINT32 *R) { if (R) *R = (UINT32)(D % V); return D / V; }
UINT64 EFIAPI DivU64x64Remainder (IN UINT64 D, IN UINT64 V, OUT UINT64 *R) { if (R) *R = D % V; return D / V; }

UINTN EFIAPI AsciiStrLen (IN CONST CHAR8 *S) { UINTN n = 0; while (S[n]) n++; return n; }
UINTN EFIAPI AsciiStrnLenS (IN CONST CHAR8 *S, IN UINTN Max) { UINTN n = 0; if (!S) return 0; while (n < Max && S[n]) n++; return n; }
INTN  EFIAPI AsciiStrnCmp (IN CONST CHAR8 *A, IN CONST CHAR8 *B, IN UINTN N)
{
  for (UINTN i = 0; i < N; i++) {
    if (A[i] != B[i] || !A[i]) return (INTN)(UINT8)A[i] - (INTN)(UINT8)B[i];
  }
  return 0;
}

/* ---------------------------------------------------------------- PrintLib (the formats these sources use) */
static CONST CHAR8 *StatusText (UINT64 S)
{
  switch (S) {
  case 0: return "Success";
  case EFI_LOAD_ERROR: return "Load Error";
  case EFI_INVALID_PARAMETER: return "Invalid Parameter";
  case EFI_UNSUPPORTED: return "Unsupported";
  case EFI_BUFFER_TOO_SMALL: return "Buffer Too Small";
  case EFI_NOT_READY: return "Not Ready";
  case EFI_DEVICE_ERROR: return "Device Error";
  case EFI_OUT_OF_RESOURCES: return "Out of Resources";
  case EFI_NOT_FOUND: return "Not Found";
  case EFI_TIMEOUT: return "Time out";
  case EFI_NOT_STARTED: return "Not started";
  default: return NULL;
  }
}

UINTN EFIAPI AsciiVSPrint (OUT CHAR8 *Buf, IN UINTN Size, IN CONST CHAR8 *F, IN VA_LIST Va)
{
  UINTN o = 0;
  if (!Size) return 0;
#define PUT(c) do { if (o + 1 < Size) Buf[o++] = (c); } while (0)
  for (; *F; F++) {
    if (*F != '%') { PUT (*F); continue; }
    F++;
    BOOLEAN left = FALSE, zero = FALSE, lng = FALSE;
    UINTN width = 0;
    for (;; F++) {
      if (*F == '-') left = TRUE;
      else if (*F == '0') zero = TRUE;
      else if (*F == ',' || *F == ' ' || *F == '+' || *F == '#') ;
      else break;
    }
    if (*F == '*') { width = VA_ARG (Va, UINTN); F++; }
    while (*F >= '0' && *F <= '9') width = width * 10 + (*F++ - '0');
    if (*F == '.') { F++; while ((*F >= '0' && *F <= '9') || *F == '*') F++; }
    while (*F == 'l' || *F == 'L') { lng = TRUE; F++; }
    CHAR8 tmp[24]; CONST CHAR8 *s = tmp; UINTN n = 0; BOOLEAN neg = FALSE;
    switch (*F) {
    case 'a': s = VA_ARG (Va, CONST CHAR8 *); if (!s) s = "(null)"; n = AsciiStrLen (s); zero = FALSE; break;
    case 's': {   /* CHAR16 */
      CONST CHAR16 *w = VA_ARG (Va, CONST CHAR16 *);
      for (; w && *w && n < sizeof (tmp); w++) tmp[n++] = (CHAR8)*w;
      zero = FALSE; break;
    }
    case 'c': tmp[0] = (CHAR8)VA_ARG (Va, UINTN); n = 1; break;
    case 'r': {
      UINT64 st = VA_ARG (Va, UINT64);
      s = StatusText (st);
      if (s) { n = AsciiStrLen (s); zero = FALSE; break; }
      s = tmp; lng = TRUE;
      UINT64 v = st;
      do { tmp[sizeof (tmp) - 1 - n] = "0123456789abcdef"[v & 15]; v >>= 4; n++; } while (v);
      s = tmp + sizeof (tmp) - n;
      break;
    }
    case 'd': case 'i': case 'u': case 'x': case 'X': case 'p': {
      UINT64 v;
      int base = (*F == 'x' || *F == 'X' || *F == 'p') ? 16 : 10;
      if (*F == 'p') { v = (UINTN)VA_ARG (Va, VOID *); }
      else if (lng) v = VA_ARG (Va, UINT64);
      else v = (*F == 'd' || *F == 'i') ? (UINT64)(INT64)VA_ARG (Va, INT32) : VA_ARG (Va, UINT32);
      if ((*F == 'd' || *F == 'i') && (INT64)v < 0) { neg = TRUE; v = (UINT64)(-(INT64)v); }
      CONST CHAR8 *dig = (*F == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";
      do { tmp[sizeof (tmp) - 1 - n] = dig[v % base]; v /= base; n++; } while (v);
      if (neg) tmp[sizeof (tmp) - 1 - n++] = '-';
      s = tmp + sizeof (tmp) - n;
      break;
    }
    case '%': tmp[0] = '%'; n = 1; break;
    case 0: F--; continue;
    default: tmp[0] = '%'; tmp[1] = *F; n = 2; break;
    }
    if (!left) for (UINTN k = n; k < width; k++) PUT (zero ? '0' : ' ');
    for (UINTN k = 0; k < n; k++) PUT (s[k]);
    if (left) for (UINTN k = n; k < width; k++) PUT (' ');
  }
#undef PUT
  Buf[o] = 0;
  return o;
}

UINTN EFIAPI AsciiSPrint (OUT CHAR8 *Buf, IN UINTN Size, IN CONST CHAR8 *F, ...)
{
  VA_LIST Va;
  VA_START (Va, F);
  UINTN n = AsciiVSPrint (Buf, Size, F, Va);
  VA_END (Va);
  return n;
}

/* ---------------------------------------------------------------- DebugLib */
BOOLEAN EFIAPI DebugPrintEnabled (VOID)                  { return TRUE; }
BOOLEAN EFIAPI DebugPrintLevelEnabled (IN CONST UINTN L) { return (L & (DEBUG_ERROR | DEBUG_WARN | DEBUG_INFO)) != 0; }
BOOLEAN EFIAPI DebugAssertEnabled (VOID)                 { return TRUE; }
BOOLEAN EFIAPI DebugCodeEnabled (VOID)                   { return FALSE; }
BOOLEAN EFIAPI DebugClearMemoryEnabled (VOID)            { return FALSE; }

VOID EFIAPI DebugVPrint (IN UINTN L, IN CONST CHAR8 *F, IN VA_LIST Va)
{
  CHAR8 Line[320];
  if (!DebugPrintLevelEnabled (L)) return;
  AsciiVSPrint (Line, sizeof (Line), F, Va);
  puts_ (Line);
}

VOID EFIAPI DebugPrint (IN UINTN L, IN CONST CHAR8 *F, ...)
{
  VA_LIST Va;
  VA_START (Va, F);
  DebugVPrint (L, F, Va);
  VA_END (Va);
}

VOID EFIAPI DebugAssert (IN CONST CHAR8 *File, IN UINTN Line, IN CONST CHAR8 *Desc)
{
  DebugPrint (DEBUG_ERROR, "phase4 ASSERT %a(%d): %a\n", File, Line, Desc);
}

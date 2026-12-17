/** @file
  EDK2 glue for the amdgpu ATOM interpreter (atom.c): logging, time base,
  strscpy.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>

unsigned long
AtomJiffies (
  VOID
  )
{
  return (unsigned long)DivU64x32 (GetTimeInNanoSecond (GetPerformanceCounter ()), 1000000);
}

INTN
AtomStrscpy (
  OUT CHAR8        *Dst,
  IN  CONST CHAR8  *Src,
  IN  UINTN        Size
  )
{
  UINTN  Index;

  if (Size == 0) {
    return -1;
  }

  for (Index = 0; Index + 1 < Size && Src[Index] != '\0'; Index++) {
    Dst[Index] = Src[Index];
  }

  Dst[Index] = '\0';
  return (Src[Index] == '\0') ? (INTN)Index : -1;
}

STATIC
BOOLEAN
IsFlag (
  IN CHAR8  C
  )
{
  return (BOOLEAN)((C == '-') || (C == '+') || (C == ' ') || (C == '#') || (C == '.') || ((C >= '0') && (C <= '9')));
}

/**
  Linux printk-style formats: translate "%s" (char *) to EDK2's "%a" and
  drop the "%z"/"%h" size prefixes PrintLib doesn't know.
**/
STATIC
VOID
TranslateFormat (
  IN  CONST CHAR8  *Format,
  OUT CHAR8        *Fmt,
  IN  UINTN        FmtSize
  )
{
  UINTN  In;
  UINTN  Out;

  for (In = 0, Out = 0; Format[In] != '\0' && Out + 2 < FmtSize; In++) {
    Fmt[Out++] = Format[In];
    if (Format[In] != '%') {
      continue;
    }

    while (Format[In + 1] != '\0' && IsFlag (Format[In + 1]) && Out + 2 < FmtSize) {
      Fmt[Out++] = Format[++In];
    }

    while (Format[In + 1] == 'z' || Format[In + 1] == 'h') {
      In++;
    }

    if (Format[In + 1] == 's') {
      Fmt[Out++] = 'a';
      In++;
    }
  }

  Fmt[Out] = '\0';
}

VOID
EFIAPI
AtomLog (
  IN CONST CHAR8  *Format,
  ...
  )
{
  CHAR8    Fmt[256];
  CHAR8    Line[256];
  VA_LIST  Args;

  TranslateFormat (Format, Fmt, sizeof (Fmt));
  VA_START (Args, Format);
  AsciiVSPrint (Line, sizeof (Line), Fmt, Args);
  VA_END (Args);
  DEBUG ((DEBUG_INFO, "ATOM: %a", Line));
}

int
EFIAPI
AtomSnprintf (
  OUT CHAR8        *Buffer,
  IN  UINTN        Size,
  IN  CONST CHAR8  *Format,
  ...
  )
{
  CHAR8    Fmt[256];
  VA_LIST  Args;
  UINTN    Len;

  if (Size == 0) {
    return 0;
  }

  TranslateFormat (Format, Fmt, sizeof (Fmt));
  VA_START (Args, Format);
  Len = AsciiVSPrint (Buffer, Size, Fmt, Args);
  VA_END (Args);
  return (int)Len;
}

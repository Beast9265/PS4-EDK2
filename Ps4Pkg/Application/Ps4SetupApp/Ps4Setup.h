/** @file
  Ps4SetupApp - graphical UEFI Setup for the PS4 firmware.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_SETUP_H_
#define PS4_SETUP_H_

#include <PiDxe.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/Ps4ConfigLib.h>
#include <Protocol/GraphicsOutput.h>

//
// ---------------------------------------------------------------- graphics
//
typedef UINT32 RGB;           // 0xRRGGBB

extern UINT32  gW, gH;        // screen size
extern UINT32  gS;            // UI scale (1 at 960 px wide, 2 at 1920)

EFI_STATUS
GfxInit (
  VOID
  );

VOID
GfxFini (
  VOID
  );

VOID
GfxFlush (
  VOID
  );

VOID
GfxFill (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  RGB    C
  );

VOID
GfxBlend (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  RGB    C,
  UINT8  A
  );

VOID
GfxGradientV (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  RGB    Top,
  RGB    Bottom
  );

VOID
GfxGradientH (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  RGB    Left,
  RGB    Right,
  UINT8  A0,
  UINT8  A1
  );

VOID
GfxFrame (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  RGB    C,
  INT32  T
  );

/** Panel with the top-left and bottom-right corners cut off. **/
VOID
GfxPanel (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  INT32  Cut,
  RGB    Fill,
  UINT8  A,
  RGB    Border
  );

/** Parallelogram leaning right by Slant over its height. **/
VOID
GfxSlant (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  INT32  Slant,
  RGB    C,
  UINT8  A
  );

/** Anti-aliased rounded rectangle: fill (FillA, 0 = none) and stroke (T px, 0 = none). **/
VOID
GfxRound (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  INT32  R,
  RGB    Fill,
  UINT8  FillA,
  RGB    Stroke,
  INT32  T
  );

/** Alpha-blend an ARGB picture. **/
VOID
GfxBlitArgb (
  INT32         X,
  INT32         Y,
  INT32         W,
  INT32         H,
  CONST UINT32  *Px
  );

VOID
GfxScanlines (
  VOID
  );

typedef enum {
  FontCaption = 0,      // 12 px at 100 %
  FontBody,             // 14 px
  FontBodyStrong,       // 14 px Medium
  FontSubtitle,         // 20 px Medium
  FontTitle             // 28 px Medium
} FONT_ID;

typedef struct {
  UINT32    Cp;
  INT16     Adv;
  INT16     Ox, Oy;         // from the pen position at the top of the line box
  UINT16    W, H;
  UINT32    Off;            // into the face's coverage bytes
} FONT_GLYPH;

typedef struct {
  UINT32    Pair;           // first << 16 | second
  INT8      K;
} FONT_KERN;

typedef struct {
  UINT16              Px;
  INT16               Ascent;
  INT16               Line;
  UINT32              Count;
  CONST FONT_GLYPH    *Glyphs;
  CONST UINT8         *Bits;
  UINT32              KernCount;
  CONST FONT_KERN     *Kern;
} FONT_FACE;

/** Height of the font's line box. **/
UINT32
GfxCharH (
  UINT32  Font
  );

/** Line-box top that centres the text optically on CenterY. **/
INT32
GfxTextTop (
  UINT32  Font,
  INT32   CenterY
  );

/** Average character width (for rough column estimates). **/
UINT32
GfxCharW (
  UINT32  Font
  );

INT32
GfxCharWidth (
  UINT32  Font,
  CHAR16  C,
  CHAR16  Next
  );

INT32
GfxTextWidth (
  UINT32        Font,
  CONST CHAR16  *S
  );

INT32
GfxText (
  INT32         X,
  INT32         Y,
  UINT32        Font,
  RGB           C,
  CONST CHAR16  *S
  );

INT32
GfxTextA (
  INT32         X,
  INT32         Y,
  UINT32        Font,
  RGB           C,
  UINT8         A,
  CONST CHAR16  *S
  );

/** Strong weight of the font (body / caption -> BodyStrong). **/
INT32
GfxTextBold (
  INT32         X,
  INT32         Y,
  UINT32        Font,
  RGB           C,
  CONST CHAR16  *S
  );

//
// ---------------------------------------------------------------- strings
//
extern BOOLEAN  gJapanese;

/** Japanese for an English UI string while the language is Japanese. **/
CONST CHAR16 *
Tr (
  CONST CHAR16  *En
  );

RGB
GfxMix (
  RGB    A,
  RGB    B,
  UINT8  T
  );

//
// ---------------------------------------------------------------- hardware
//
#define MAX_PCI      96
#define MAX_DISKS    24
#define MAX_BOOT     24

typedef struct {
  UINT8     Bus, Dev, Fn;
  UINT16    Vid, Did;
  UINT32    Class;          // base<<16 | sub<<8 | prog-if
} PCI_ENTRY;

typedef struct {
  CHAR16      Name[72];
  CHAR16      Path[120];
  UINT64      Bytes;
  UINT32      BlockSize;
  BOOLEAN     Removable;
  BOOLEAN     ReadOnly;
  BOOLEAN     Ps4Image;
  BOOLEAN     Writable;     // PS4 image: write path checked
  UINTN       Extents;      // PS4 image: runs on the partition
  EFI_HANDLE  Handle;
} DISK_ENTRY;

typedef struct {
  // console
  CHAR16       Model[48];       // "PlayStation 4 Slim"
  CHAR16       ModelNo[32];     // "CUH-2xxx"
  CHAR16       Generation[48];
  CHAR16       Apu[48];
  CHAR16       Southbridge[48];
  UINT16       GpuDid;
  UINT16       SbDid;
  // cpu
  CHAR16       CpuBrand[64];
  CHAR16       CpuCore[32];     // "Jaguar"
  UINT32       CpuFamily, CpuModel, CpuStepping;
  UINTN        Cores, CoresEnabled;
  BOOLEAN      Svm, AesNi, Avx, Sse42, Bmi1, F16c, Nx;
  UINT64       TscHz;
  // memory
  UINT64       MemTotal;        // usable by UEFI / the OS
  UINT64       MemFree;
  UINT64       MemReserved;
  // firmware / display
  CHAR16       FwVendor[48];
  UINT32       FwRevision;
  UINT32       UefiRevision;
  UINT32       GopW, GopH, GopModes;
  // lists
  PCI_ENTRY    Pci[MAX_PCI];
  UINTN        PciCount;
  DISK_ENTRY   Disks[MAX_DISKS];
  UINTN        DiskCount;
  UINTN        ImageCount;
} HW_INFO;

extern HW_INFO  gHw;

VOID
HwCollect (
  VOID
  );

VOID
HwScanDisks (
  VOID
  );

/** CPU temperature in milli-degrees C, MAX_INT32 if not readable. **/
INT32
HwCpuTempMilliC (
  VOID
  );

CONST CHAR16 *
HwPciClassName (
  UINT32  Class
  );

CONST CHAR16 *
HwPciDeviceName (
  UINT16  Vid,
  UINT16  Did
  );

/** "1.82 TB" style size into Buf (at least 16 chars). **/
CHAR16 *
HwSize (
  UINT64  Bytes,
  CHAR16  *Buf
  );

//
// ---------------------------------------------------------------- overclocking diagnostics (OcInfo.c)
//
#define OC_MAX_CPUS  8

typedef struct {
  BOOLEAN    Done;
  UINT64     Pstate[8];       ///< MSR C001_0064..006B
  UINT64     Limit;           ///< C001_0061
  UINT64     Ctl;             ///< C001_0062
  UINT64     Status;          ///< C001_0063
  UINT64     Aperf, Mperf;    ///< deltas over the 50 ms window
} OC_CPU;

typedef struct {
  BOOLEAN    Valid;
  UINTN      Cpus;
  OC_CPU     Cpu[OC_MAX_CPUS];
  UINT32     Cpuid80000007Edx;
  UINT32     F3xA0, F3xA4, F3xD4, F3xDC, F3xE8, F4x15C;
  INT32      TctlMilli;
  UINTN      SmcTemp;
  BOOLEAN    P0Same;          ///< every core has the same P0 MSR
} OC_INFO;

extern OC_INFO  gOc;

VOID
OcScan (
  VOID
  );

UINTN
OcPstateMhz (
  UINT64  P
  );

/** Effective clock of a CPU from APERF/MPERF, MHz (0: not measured). **/
UINTN
OcEffectiveMhz (
  UINTN  Cpu
  );

/** Experiment: P0 on every core at Mhz (0: back to the fused value). Not saved. **/
EFI_STATUS
OcSetP0Mhz (
  UINTN  Mhz
  );

BOOLEAN
OcP0Changed (
  VOID
  );

#endif

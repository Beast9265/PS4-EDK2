/** @file
  Ps4SetupApp - graphical UEFI Setup for the PS4 firmware.

  Drawn straight on the GOP frame buffer (no HII forms browser): dark theme
  with a selectable accent colour, tabs, animated selection, keyboard and
  mouse.  Pages:

    MAIN      console model / generation, APU, southbridge, CPU, memory
    HARDWARE  CPU details and features, memory map totals, PCI devices
    SETTINGS  Ps4ConfigLib settings (hypervisor, UI), stored in ps4setup.nv
    BOOT      boot options, UEFI Shell, the classic EDK2 setup (UiApp)
    STORAGE   disks and the PS4 .img disks (Ps4ImgDiskDxe), read-only view
    EXIT      save / discard, reset, power off

  It replaces UiApp as the platform's boot manager menu (F2 / Esc / Down
  at the logo); UiApp stays in the firmware volume and is one entry away.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Ps4Setup.h"
#include <Library/PcdLib.h>
#include <Library/DevicePathLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Pi/PiFirmwareVolume.h>
#include <Pi/PiFirmwareFile.h>
#include <Protocol/FirmwareVolume2.h>
#include <Protocol/SimplePointer.h>
#include <Protocol/SimpleTextInEx.h>
#include <Library/Ps4FanLib.h>

#define FW_VERSION  ((CONST CHAR16 *)FixedPcdGetPtr (PcdFirmwareVersionString))

STATIC EFI_GUID  mUiAppGuid = { 0x462CAA21, 0x7614, 0x4503, { 0x83, 0x6E, 0x8A, 0xB6, 0xF4, 0x66, 0x23, 0x31 } };
STATIC EFI_GUID  mShellGuid = { 0x7C04A583, 0x9E3E, 0x4F1C, { 0xAD, 0x65, 0xE0, 0x52, 0x68, 0xD0, 0xB4, 0xD1 } };

STATIC EFI_HANDLE  mImage;

//
// ---------------------------------------------------------------- state
//
typedef enum { PageMain, PageHardware, PageFan, PageSettings, PageBoot, PageStorage, PageExit, PageCount } PAGE;

STATIC CONST CHAR16  *mTabNames[PageCount] = { L"System", L"Hardware", L"Fan", L"Settings", L"Boot", L"Storage", L"Exit" };

typedef enum { RowHeader, RowInfo, RowChoice, RowToggle, RowAction } ROW_KIND;

typedef enum {
  IdNone = 0,
  // settings
  IdHvMode, IdLang, IdHvNoClass, IdHvNoGhost, IdHvMcfg, IdHvOneCpu, IdHvStats, IdHvCfgLog, IdAccent, IdAnim, IdHex, IdDefaults, IdGpuMem, IdSecureBoot, IdTpm,
  // fan
  IdFanMode, IdFanThresh, IdFanTest, IdFanPt0, IdFanPtLast = IdFanPt0 + PS4_FAN_CURVE_POINTS - 1,
  // boot
  IdBootOption,       // + index
  IdBootPrio = 150,   // + position in the priority list
  IdShell = 200, IdUiApp, IdRescan, IdAdvanced, IdPci,
  // storage
  IdDisk = 300,       // + index
  // exit
  IdSaveExit = 400, IdDiscardExit, IdSaveReset, IdReset, IdPowerOff, IdBootNow
} ROW_ID;

typedef struct {
  UINT8           Kind;
  UINTN           Id;
  CHAR16          Label[64];
  CHAR16          Value[96];
  CHAR16          Help[160];
  BOOLEAN         On;           // RowToggle
} ROW;

#define MAX_ROWS  200

STATIC ROW    mRows[MAX_ROWS];
STATIC UINTN  mRowCount;

STATIC PAGE   mPage;
STATIC UINTN  mSel[PageCount];
STATIC UINTN  mTop[PageCount];

STATIC PS4_CONFIG  mCfg, mSaved;

STATIC EFI_BOOT_MANAGER_LOAD_OPTION  *mBoot;
STATIC UINTN                         mBootCount;

// animation: positions in pixels, eased toward the target every frame
STATIC INT32   mSelY = -1, mTabX = -1;
STATIC UINT32  mTick;

// mouse
STATIC EFI_SIMPLE_POINTER_PROTOCOL  *mPtr[4];
STATIC UINTN                        mPtrCount;
STATIC INT32                        mMx, mMy;
STATIC BOOLEAN                      mMouseSeen;
STATIC INT64                        mSubX, mSubY;

// hit boxes from the last frame
STATIC INT32  mRowHitY[MAX_ROWS];           // -1: not on screen
STATIC INT32  mRowsX0, mRowsX1;

// dialog / toast
typedef struct {
  BOOLEAN         Active;
  CONST CHAR16    *Title;
  CHAR16          Text[160];
  UINTN           Action;
  UINTN           Sel;          // 0 yes, 1 no
  UINTN           NoAction;     // run on "No" (IdNone: just close)
} DIALOG;

STATIC DIALOG  mDlg;
STATIC CHAR16  mToast[96];
STATIC UINT32  mToastUntil;

STATIC BOOLEAN  mQuit;

//
// ---------------------------------------------------------------- theme
//
// WinUI 3 / Fluent dark: Mica base, layer cards, 1 px strokes, accent used
// only for state (selection indicator, toggles, primary button).
//
#define C_BASE      0x202020      // Mica (dark), solid fallback
#define C_BASE2     0x1C1C1C
#define C_CARD      0x2B2B2B
#define C_CARD_HI   0x323232
#define C_STROKE    0x1D1D1D
#define C_STROKE2   0x3A3A3A
#define C_NAV_SEL   0x2D2D2D
#define C_TEXT      0xFFFFFF
#define C_TEXT2     0xC5C5C5
#define C_TEXT3     0x9D9D9D
#define C_CTRL      0x2D2D2D
#define C_CTRL_STR  0x404040
#define C_WARN_BG   0x433519
#define C_WARN      0xFCE100
#define C_OK        0x6CCB5F

STATIC CONST RGB     mAccents[Ps4AccentCount]     = { 0x4CC2FF, 0x48D1CC, 0xB4A0FF, 0x6CCB5F, 0xFFB86C };
STATIC CONST CHAR16  *mAccentNames[Ps4AccentCount] = { L"Blue", L"Teal", L"Purple", L"Green", L"Orange" };
STATIC CONST CHAR16  *mHvNames[]                   = { L"Off", L"Windows only", L"Every OS loader" };
STATIC CONST CHAR16  *mGpuMemNames[]               = { L"Auto", L"256 MB", L"512 MB", L"1 GB", L"2 GB" };
STATIC CONST UINT16  mGpuMemMb[]                   = { 0, 256, 512, 1024, 2048 };

STATIC
UINTN
GpuMemIndex (
  VOID
  )
{
  UINTN  I;

  for (I = 0; I < ARRAY_SIZE (mGpuMemMb); I++) {
    if (mGpuMemMb[I] == mCfg.GpuMemMb) {
      return I;
    }
  }

  return 0;
}

STATIC
RGB
Accent (
  VOID
  )
{
  return mAccents[mCfg.Accent < Ps4AccentCount ? mCfg.Accent : 0];
}

#define U  ((INT32)(8 * gS))      // layout unit: 16 px at 1080p

//
// ---------------------------------------------------------------- rows
//
STATIC
ROW *
AddRow (
  UINT8         Kind,
  UINTN         Id,
  CONST CHAR16  *Label,
  CONST CHAR16  *Help
  )
{
  ROW  *R;

  if (mRowCount >= MAX_ROWS) {
    return &mRows[MAX_ROWS - 1];
  }

  R       = &mRows[mRowCount++];
  R->Kind = Kind;
  R->Id   = Id;
  R->Help[0] = 0;
  R->On      = FALSE;
  if (Help != NULL) {
    StrnCpyS (R->Help, ARRAY_SIZE (R->Help), Tr (Help), ARRAY_SIZE (R->Help) - 1);
  }

  R->Value[0] = 0;
  StrnCpyS (R->Label, ARRAY_SIZE (R->Label), Tr (Label), ARRAY_SIZE (R->Label) - 1);
  return R;
}

STATIC
VOID
Header (
  CONST CHAR16  *Label
  )
{
  AddRow (RowHeader, IdNone, Label, NULL);
}

STATIC
VOID
EFIAPI
Info (
  CONST CHAR16  *Label,
  CONST CHAR16  *Help,
  CONST CHAR16  *Fmt,
  ...
  )
{
  ROW      *R;
  VA_LIST  Va;

  R = AddRow (RowInfo, IdNone, Label, Help);
  VA_START (Va, Fmt);
  UnicodeVSPrint (R->Value, sizeof (R->Value), Fmt, Va);
  VA_END (Va);
}

STATIC
VOID
Choice (
  UINTN         Id,
  CONST CHAR16  *Label,
  CONST CHAR16  *Value,
  CONST CHAR16  *Help
  )
{
  ROW  *R;

  R = AddRow (RowChoice, Id, Label, Help);
  StrnCpyS (R->Value, ARRAY_SIZE (R->Value), Tr (Value), ARRAY_SIZE (R->Value) - 1);
}

STATIC
VOID
Toggle (
  UINTN         Id,
  CONST CHAR16  *Label,
  BOOLEAN       On,
  CONST CHAR16  *Help
  )
{
  ROW  *R;

  R     = AddRow (RowToggle, Id, Label, Help);
  R->On = On;
  StrCpyS (R->Value, ARRAY_SIZE (R->Value), Tr (On ? L"On" : L"Off"));
}

STATIC
VOID
Action (
  UINTN         Id,
  CONST CHAR16  *Label,
  CONST CHAR16  *Value,
  CONST CHAR16  *Help
  )
{
  ROW  *R;

  R = AddRow (RowAction, Id, Label, Help);
  if (Value != NULL) {
    StrnCpyS (R->Value, ARRAY_SIZE (R->Value), Tr (Value), ARRAY_SIZE (R->Value) - 1);
  }
}

//
// fan: live values from the system controller, refreshed every 2 s; while
// this setup runs it also drives the curve (Ps4FanLib.h)
//
STATIC CONST CHAR16  *mFanModeNames[Ps4FanModeCount] = { L"Automatic", L"Fixed threshold", L"Custom curve" };
STATIC CONST CHAR16  *mFanThreshNames[] = { L"45 °C", L"50 °C", L"55 °C", L"60 °C", L"65 °C", L"70 °C", L"75 °C", L"80 °C", L"85 °C" };
STATIC CONST CHAR16  *mFanLevelNames[]  = { L"0 %", L"10 %", L"20 %", L"30 %", L"40 %", L"50 %", L"60 %", L"70 %", L"80 %", L"90 %", L"100 %" };
STATIC UINTN         mFanTemp;          // C, 0: unknown
STATIC UINTN         mFanThresh;        // C, the controller's current threshold
STATIC UINTN         mFanThreshBoot;    // threshold found when setup started ("Automatic" restores it)
STATIC UINT32        mFanLastSec = MAX_UINT32;
STATIC UINTN         mFanTestLeft;      // fan test: polls (2 s each) still to run at full fan

STATIC VOID EFIAPI Toast (IN CONST CHAR16 *Fmt, ...);

STATIC
VOID
FanPoll (
  VOID
  )
{
  UINTN  T, Want;

  if (mFanTestLeft != 0) {
    // fan test running: keep the minimum threshold, then hand back
    if (!EFI_ERROR (Ps4FanReadTemp (&T))) {
      mFanTemp = T;
    }

    if (--mFanTestLeft != 0) {
      return;
    }

    Toast (L"Fan test finished");
  }

  if (!EFI_ERROR (Ps4FanReadTemp (&T))) {
    mFanTemp = T;
  }

  if (!EFI_ERROR (Ps4FanGetThreshold (&T))) {
    mFanThresh = T;
    if (mFanThreshBoot == 0) {
      mFanThreshBoot = T;
    }
  }

  if (mFanTemp == 0) {
    return;
  }

  Want = Ps4FanThresholdFor (&mCfg, mFanTemp);
  if (Want == 0) {
    Want = mFanThreshBoot;
  }

  if ((Want != 0) && (Want != mFanThresh) && !EFI_ERROR (Ps4FanSetThreshold (Want))) {
    mFanThresh = Want;
  }
}

STATIC BOOLEAN  mShowAdvanced;     // Settings: hypervisor debug switches
STATIC BOOLEAN  mShowPci;          // Hardware: the PCI list

STATIC
VOID
BuildMain (
  VOID
  )
{
  CHAR16    A[16];
  EFI_TIME  T;

  // model, generation and memory are in the hero card above
  Header (L"Specifications");
  Info (L"Model number", NULL, L"%s", gHw.ModelNo);
  Info (L"Southbridge", NULL, L"%s", gHw.Southbridge);
  Info (L"CPU", NULL, L"%d x %s  %ld MHz", gHw.Cores, gHw.CpuCore, DivU64x32 (gHw.TscHz, 1000000));
  Info (L"Memory", NULL, L"%s", HwSize (gHw.MemTotal, A));
  Info (L"Display", NULL, L"%d x %d", gHw.GopW, gHw.GopH);
  Header (L"Firmware");
  Info (L"Firmware", NULL, L"%s", gHw.FwVendor);
  Info (L"UEFI", NULL, L"%d.%d", gHw.UefiRevision >> 16, (gHw.UefiRevision & 0xFFFF) / 10);
  Info (L"Setup", NULL, L"%s  (%a)", FW_VERSION, __DATE__);
  if (!EFI_ERROR (gRT->GetTime (&T, NULL))) {
    Info (L"Date / time", NULL, L"%04d-%02d-%02d  %02d:%02d", T.Year, T.Month, T.Day, T.Hour, T.Minute);
  }
}

STATIC
VOID
BuildHardware (
  VOID
  )
{
  CHAR16  A[16];
  CHAR16  Buf[24];
  UINTN   Index;

  Header (L"Processor");
  Info (L"CPU", NULL, L"%s", gHw.CpuBrand);
  Info (L"Core", NULL, L"%s  (%xh / %xh / %x)", gHw.CpuCore, gHw.CpuFamily, gHw.CpuModel, gHw.CpuStepping);
  Info (L"Logical processors", NULL, L"%d", gHw.Cores);
  Info (L"TSC", NULL, L"%ld.%03ld MHz", DivU64x32 (gHw.TscHz, 1000000), DivU64x32 (gHw.TscHz, 1000) % 1000);
  Info (L"AMD-V (SVM)", NULL, L"%s", Tr (gHw.Svm ? L"Supported" : L"Not available"));
  Info (L"AES-NI", NULL, L"%s", Tr (gHw.AesNi ? L"Supported" : L"Not available"));
  Header (L"Memory");
  Info (L"Usable", NULL, L"%s", HwSize (gHw.MemTotal, A));
  Info (L"Free now", NULL, L"%s", HwSize (gHw.MemFree, A));
  Info (L"Reserved", NULL, L"%s", HwSize (gHw.MemReserved, A));
  Header (L"Graphics");
  Info (L"GPU", NULL, L"%s", HwPciDeviceName (0x1002, gHw.GpuDid));
  Info (L"Output", NULL, L"%d x %d", gHw.GopW, gHw.GopH);
  Header (L"PCI devices");
  UnicodeSPrint (Buf, sizeof (Buf), L"%d", gHw.PciCount);
  Action (IdPci, mShowPci ? L"Hide device list" : L"Show device list", Buf, NULL);
  if (mShowPci) {
    for (Index = 0; Index < gHw.PciCount; Index++) {
      PCI_ENTRY  *E = &gHw.Pci[Index];
      ROW        *R;

      R = AddRow (RowInfo, IdNone, L"", NULL);
      UnicodeSPrint (R->Label, sizeof (R->Label), L"%02x:%02x.%x   %04X:%04X", E->Bus, E->Dev, E->Fn, E->Vid, E->Did);
      UnicodeSPrint (R->Value, sizeof (R->Value), L"%s", (*HwPciDeviceName (E->Vid, E->Did) != 0) ? HwPciDeviceName (E->Vid, E->Did) : HwPciClassName (E->Class));
    }
  }
}

STATIC
VOID
BuildFan (
  VOID
  )
{
  UINTN  I, Th;

  Header (L"Status");
  if (mFanTemp != 0) {
    Info (L"APU temperature", L"As the system controller reports it (ICC).", L"%d °C", mFanTemp);
  } else {
    Info (L"APU temperature", NULL, L"-");
  }

  if (mFanThresh != 0) {
    Info (L"Fan threshold now", L"The fan speeds up above this temperature.", L"%d °C", mFanThresh);
  }

  if ((mCfg.FanMode == Ps4FanCurve) && (mFanTemp != 0)) {
    Info (L"Curve level now", NULL, L"%d %%", Ps4FanCurveLevel (mCfg.FanCurve, mFanTemp));
  }

  Header (L"Fan control");
  Choice (IdFanMode, L"Mode", mFanModeNames[mCfg.FanMode < Ps4FanModeCount ? mCfg.FanMode : 0],
    L"Automatic: the system controller's own setting. Fixed: one threshold. Curve: fan level per temperature.");
  if (mCfg.FanMode == Ps4FanFixed) {
    Th = (MAX (45, MIN (85, mCfg.FanThreshold)) - 45) / 5;
    Choice (IdFanThresh, L"Threshold", mFanThreshNames[Th], L"Lower is cooler and louder. The console's default is 75 °C.");
  }

  Action (IdFanTest, L"Test fan control", (mFanTestLeft != 0) ? L"Running" : NULL,
    L"Sets the lowest threshold for 10 seconds: the fan must get clearly louder. Then the setting returns.");

  if (mCfg.FanMode == Ps4FanCurve) {
    Header (L"Curve");
    for (I = 0; I < PS4_FAN_CURVE_POINTS; I++) {
      ROW  *R = AddRow (RowChoice, IdFanPt0 + I, L"", L"Drag the points on the graph with the mouse, or + / - here (5 % steps). Between the points the level is interpolated.");
      UnicodeSPrint (R->Label, sizeof (R->Label), L"%d °C", gPs4FanCurveTemps[I]);
      StrCpyS (R->Value, ARRAY_SIZE (R->Value), mFanLevelNames[MIN (mCfg.FanCurve[I], 100) / 10]);
    }
  }
}

STATIC
VOID
BuildSettings (
  VOID
  )
{
  Header (L"Hypervisor");
  Choice (IdHvMode, L"Hypervisor", mHvNames[mCfg.HvMode < 3 ? mCfg.HvMode : 1], L"Needed to run Windows.");
  Action (IdAdvanced, mShowAdvanced ? L"Hide advanced options" : L"Advanced options", NULL, NULL);
  if (mShowAdvanced) {
    Toggle (IdHvNoClass, L"Hide 00:14.7 class (noclass)", mCfg.HvNoClass, L"Advanced: hide the class code of 00:14.7.");
    Toggle (IdHvNoGhost, L"Keep alias devices (noghost)", mCfg.HvNoGhost, L"Advanced: do not hide the bus-0 alias functions (\"noghost\").");
    Toggle (IdHvMcfg, L"Keep MCFG table (mcfg)", mCfg.HvKeepMcfg, L"Advanced: leave the MCFG ACPI table in place (\"mcfg\").");
    Toggle (IdHvOneCpu, L"Single CPU (onecpu)", mCfg.HvOneCpu, L"Advanced: report only the boot CPU in the MADT (\"onecpu\").");
    Toggle (IdHvStats, L"Hypervisor statistics (hv.stats)", mCfg.HvStats, L"Advanced: once a minute, write exit and disk timings to the UART. Costs a little time on every exit: leave it off unless you are measuring.");
    Toggle (IdHvCfgLog, L"Log Aeolia config writes (hv.cfglog)", mCfg.HvCfgLog, L"Advanced: write every config space write of the OS to 00:14.x to the UART. For debugging the southbridge devices; leave it off otherwise.");
  }

  Header (L"Graphics");
  Choice (IdGpuMem, L"GPU memory", mGpuMemNames[GpuMemIndex ()], L"Memory reserved for the GPU (minimum). The GPU driver takes more from system memory when it needs it, like a laptop's shared graphics memory. A change restarts the firmware once.");

  Header (L"Security");
  Toggle (IdSecureBoot, L"Secure Boot", mCfg.SecureBoot, L"UEFI Secure Boot with the keys built into the firmware (Microsoft KEK/db, dbx). The keys are enrolled again at every boot, so an OS cannot change them for good. Only signed boot loaders start.");
  Toggle (IdTpm, L"Firmware TPM 2.0", mCfg.Tpm, L"A TPM 2.0 run by the hypervisor, out of the OS's reach. Its EK certificate is from this firmware's own CA, not a TPM maker's.");

  Header (L"Appearance");
  Choice (IdLang, L"Language", (mCfg.Language == 1) ? L"English" : L"日本語", L"Language of this setup.");
  Choice (IdAccent, L"Accent colour", mAccentNames[mCfg.Accent < Ps4AccentCount ? mCfg.Accent : 0], L"Accent colour of this setup. Applied at once.");
  Header (L"");
  Action (IdDefaults, L"Load defaults", NULL, L"Reset every setting to its default (F9). Nothing is written until you save.");
}

//
// boot options as shown (not hidden), in BootOrder order
//
STATIC UINTN         mVis[MAX_BOOT];
STATIC CONST CHAR16  *mVisNames[MAX_BOOT];
STATIC UINTN         mVisCount;
STATIC UINTN         mPendingBoot;

STATIC
VOID
BootVisible (
  VOID
  )
{
  UINTN  I;

  mVisCount = 0;
  for (I = 0; (I < mBootCount) && (mVisCount < MAX_BOOT); I++) {
    if ((mBoot[I].Attributes & LOAD_OPTION_HIDDEN) == 0) {
      mVis[mVisCount]      = I;
      mVisNames[mVisCount] = (mBoot[I].Description != NULL) ? mBoot[I].Description : L"?";
      mVisCount++;
    }
  }
}

STATIC VOID SwapBoot (UINTN A, UINTN B);

STATIC
VOID
BuildBoot (
  VOID
  )
{
  UINTN  Index;
  ROW    *R;

  BootVisible ();
  Header (L"Boot priority");
  for (Index = 0; Index < mVisCount; Index++) {
    R = AddRow (RowChoice, IdBootPrio + Index, L"", L"+ / - or F5 / F6 moves this option up / down. Enter or a click picks the option for this place. Saved with F10.");
    UnicodeSPrint (R->Label, sizeof (R->Label), L"%s #%d", Tr (L"Boot Option"), Index + 1);
    StrnCpyS (R->Value, ARRAY_SIZE (R->Value), mVisNames[Index], ARRAY_SIZE (R->Value) - 1);
  }

  Header (L"Boot override");
  for (Index = 0; Index < mVisCount; Index++) {
    R = AddRow (RowAction, IdBootOption + mVis[Index], L"", L"Starts this boot option right now (asks first).");
    UnicodeSPrint (R->Label, sizeof (R->Label), L"%s", mBoot[mVis[Index]].Description);
    if ((mBoot[mVis[Index]].Attributes & LOAD_OPTION_ACTIVE) == 0) {
      StrCpyS (R->Value, ARRAY_SIZE (R->Value), Tr (L"inactive"));
    }
  }

  if (mBootCount == 0) {
    Info (L"No boot options", NULL, L"");
  }

  Header (L"Tools");
  Action (IdShell, L"UEFI Shell", NULL, L"Start the UEFI Shell from the firmware volume.");
  Action (IdUiApp, L"Classic EDK2 setup", NULL, L"The stock EDK2 front page: device manager, boot maintenance.");
  Action (IdRescan, L"Rescan devices", NULL, L"Connect every controller again and refresh the boot and storage lists (new USB sticks).");
}

STATIC
VOID
BuildStorage (
  VOID
  )
{
  UINTN   Index;
  ROW     *R;
  CHAR16  A[16];
  BOOLEAN Any;

  Header (L"Disks");
  Any = FALSE;
  for (Index = 0; Index < gHw.DiskCount; Index++) {
    if (gHw.Disks[Index].Ps4Image) {
      continue;
    }

    R = AddRow (RowInfo, IdDisk + Index, gHw.Disks[Index].Name, NULL);
    UnicodeSPrint (R->Value, sizeof (R->Value), L"%s", HwSize (gHw.Disks[Index].Bytes, A));
    Any = TRUE;
  }

  if (!Any) {
    Info (L"No disks", NULL, L"");
  }

  Header (L"PS4 disk images");
  Any = FALSE;
  for (Index = 0; Index < gHw.DiskCount; Index++) {
    if (!gHw.Disks[Index].Ps4Image) {
      continue;
    }

    R = AddRow (RowInfo, IdDisk + Index, gHw.Disks[Index].Name, NULL);
    UnicodeSPrint (R->Value, sizeof (R->Value), L"%s  \x00B7  %s", HwSize (gHw.Disks[Index].Bytes, A),
      Tr (gHw.Disks[Index].Writable ? L"Read/write" : L"Read-only"));
    Any = TRUE;
  }

  if (!Any) {
    Info (L"No images found", L"Create them with 42EDK II on the PS4.", L"");
  }
}

STATIC
VOID
BuildExit (
  VOID
  )
{
  Header (L"Leave setup");
  Action (IdSaveExit, L"Save changes and exit", NULL, NULL);
  Action (IdDiscardExit, L"Discard changes and exit", NULL, NULL);
  Action (IdSaveReset, L"Save changes and reset", NULL, NULL);
  Header (L"Power");
  Action (IdReset, L"Reset", NULL, NULL);
  Action (IdPowerOff, L"Power off", NULL, L"Switch the console off through the system controller (ICC).");
}

STATIC
VOID
BuildRows (
  VOID
  )
{
  mRowCount = 0;
  switch (mPage) {
    case PageMain:     BuildMain ();
      break;
    case PageHardware: BuildHardware ();
      break;
    case PageFan:      BuildFan ();
      break;
    case PageSettings: BuildSettings ();
      break;
    case PageBoot:     BuildBoot ();
      break;
    case PageStorage:  BuildStorage ();
      break;
    default:           BuildExit ();
      break;
  }

  if (mSel[mPage] >= mRowCount) {
    mSel[mPage] = 0;
  }

  // never rest on a header
  while ((mSel[mPage] < mRowCount) && (mRows[mSel[mPage]].Kind == RowHeader)) {
    mSel[mPage]++;
  }
}

//
// ---------------------------------------------------------------- drawing
//
// Layout (1920x1080, U = 16 px):
//   title bar 3U | navigation pane 20U wide | content: page title, InfoBar,
//   one settings card per row, grouped under section titles
//
#define RADIUS    (U / 2)

STATIC INT32  mDlgBtnY, mDlgBtnX, mDlgBtnW;

STATIC
INT32
Ease (
  INT32  Cur,
  INT32  Target
  )
{
  INT32  D;

  if ((Cur < 0) || !mCfg.Animations) {
    return Target;
  }

  D = (Target - Cur) / 3;
  return (D == 0) ? Target : Cur + D;
}

STATIC
VOID
TextClip (
  INT32         X,
  INT32         Y,
  UINT32        Font,
  RGB           C,
  CONST CHAR16  *S,
  INT32         MaxW
  )
{
  CHAR16  Buf[160];
  UINTN   N;
  INT32   W, Dots;

  if (GfxTextWidth (Font, S) <= MaxW) {
    GfxText (X, Y, Font, C, S);
    return;
  }

  // as many characters as fit in front of an ellipsis
  Dots = GfxTextWidth (Font, L"\x2026");
  if (MaxW < Dots) {
    return;
  }

  W    = 0;
  for (N = 0; (S[N] != 0) && (N + 2 < ARRAY_SIZE (Buf)); N++) {
    W += GfxCharWidth (Font, S[N], 0);
    if (W + Dots > MaxW) {
      break;
    }

    Buf[N] = S[N];
  }

  Buf[N]     = L'\x2026';
  Buf[N + 1] = 0;
  GfxText (X, Y, Font, C, Buf);
}

STATIC
BOOLEAN
NoLineStart (
  CHAR16  C
  )
{
  // kinsoku: never start a line with closing punctuation
  return (C == 0x3001) || (C == 0x3002) || (C == L')') || (C == L'.') || (C == L',') ||
         (C == 0x30FC) || (C == L'?') || (C == L'!') || (C == 0x30FB);
}

STATIC
VOID
DrawWrapped (
  INT32         X,
  INT32         Y,
  INT32         W,
  UINT32        Font,
  RGB           C,
  CONST CHAR16  *S
  )
{
  CHAR16  Line[160];
  UINTN   N, Break;
  INT32   Lw;

  while (*S != 0) {
    // longest prefix that fits; prefer the last space, else any CJK boundary
    Lw    = 0;
    Break = 0;
    for (N = 0; (S[N] != 0) && (N + 1 < ARRAY_SIZE (Line)); N++) {
      Lw += GfxCharWidth (Font, S[N], S[N + 1]);
      if ((Lw > W) && (N > 0)) {
        break;
      }

      if ((S[N] == L' ') || ((S[N] > 0x2E80) && !NoLineStart (S[N + 1]))) {
        Break = N + 1;
      }
    }

    if ((S[N] != 0) && (Break > 0)) {
      N = Break;
    }

    CopyMem (Line, S, N * sizeof (CHAR16));
    Line[N] = 0;
    GfxText (X, Y, Font, C, Line);
    Y += (INT32)GfxCharH (Font);
    S += N;
    while (*S == L' ') {
      S++;
    }
  }
}

//
// ---------------------------------------------------------------- modes
//
// EZ mode: one dashboard (console picture + information, CPU temperature,
// storage, hypervisor selector, boot priority).  Advanced mode: tabs, the
// row list, a hardware column on the right and a help line for the
// selected row.  F7 switches.  Both share the header (clock, language) and
// the bottom bar (F5 / F10 / F7).
//
STATIC BOOLEAN  mEz = TRUE;
STATIC UINTN    mEzSel;                 // 0: hypervisor, 1..: boot options
STATIC INT32    mEzHvX0, mEzHvX1, mEzHvY0, mEzHvY1;
STATIC INT32    mEzBootY[MAX_BOOT], mEzBootX0, mEzBootX1, mEzBootH;
STATIC UINTN    mEzBootIdx[MAX_BOOT], mEzBootCount;

STATIC INT32    mTabHitX[PageCount][2], mTabY0, mTabY1;
STATIC INT32    mBarHitX[3][2], mBarY0;
STATIC INT32    mLangX0, mLangX1;

#define TEMP_HIST  60
STATIC INT32    mTemp[TEMP_HIST];       // milli-degrees, one sample per second
STATIC UINTN    mTempCount;

// dropdown popup of a choice row (advanced mode)
typedef struct {
  BOOLEAN    Active;
  UINTN      Id;
  UINTN      Sel, Count;
  INT32      X, Y, W, Ih;
} POPUP;

STATIC POPUP  mPopup;

//
// Layout: everything sits on an 8 px grid (at 1080p; G scales with gS).
//
#define G         (4 * (INT32)gS)       // 8 px
#define MARGIN    (6 * G)               // screen edge to content      48
#define PAD       (4 * G)               // inside a card                32
#define GAP       (3 * G)               // between cards                24
#define ROW_H     (7 * G)               // list row                     56
#define KV_H      (5 * G)               // label / value line           40
#define CTRL_H    (5 * G)               // combo box, selector          40
#define HDR_H     (11 * G)              // header                       88
#define TAB_H     (7 * G)               // tab bar                      56
#define BAR_H     (8 * G)               // bottom bar                   64
#define HWCOL_W   (40 * G)              // hardware column             320
#define LABEL_W   (25 * G)              // key column of key/value     200

STATIC
VOID
ChoiceList (
  UINTN         Id,
  CONST CHAR16  ***Names,
  UINTN         *Count,
  UINTN         *Cur
  )
{
  STATIC CONST CHAR16  *Lang[] = { L"日本語", L"English" };

  switch (Id) {
    case IdHvMode:
      *Names = mHvNames;
      *Count = 3;
      *Cur   = mCfg.HvMode;
      break;
    case IdLang:
      *Names = Lang;
      *Count = 2;
      *Cur   = (mCfg.Language == 1) ? 1 : 0;
      break;
    case IdAccent:
      *Names = mAccentNames;
      *Count = Ps4AccentCount;
      *Cur   = mCfg.Accent;
      break;
    case IdFanMode:
      *Names = mFanModeNames;
      *Count = Ps4FanModeCount;
      *Cur   = mCfg.FanMode;
      break;
    case IdGpuMem:
      *Names = mGpuMemNames;
      *Count = ARRAY_SIZE (mGpuMemNames);
      *Cur   = GpuMemIndex ();
      break;
    case IdFanThresh:
      *Names = mFanThreshNames;
      *Count = ARRAY_SIZE (mFanThreshNames);
      *Cur   = (MAX (45, MIN (85, mCfg.FanThreshold)) - 45) / 5;
      break;
    default:
      if ((Id >= IdBootPrio) && (Id < IdBootPrio + mVisCount)) {
        *Names = mVisNames;
        *Count = mVisCount;
        *Cur   = Id - IdBootPrio;
        break;
      }

      if ((Id >= IdFanPt0) && (Id <= IdFanPtLast)) {
        *Names = mFanLevelNames;
        *Count = ARRAY_SIZE (mFanLevelNames);
        *Cur   = MIN (mCfg.FanCurve[Id - IdFanPt0], 100) / 10;
        break;
      }

      *Names = NULL;
      *Count = 0;
      *Cur   = 0;
      break;
  }
}

STATIC
VOID
ChoiceSet (
  UINTN  Id,
  UINTN  Index
  )
{
  switch (Id) {
    case IdHvMode: mCfg.HvMode = (UINT8)Index;
      break;
    case IdLang:   mCfg.Language = (UINT8)Index;
      gJapanese = (Index != 1);
      break;
    case IdAccent: mCfg.Accent = (UINT8)Index;
      break;
    case IdFanMode: mCfg.FanMode = (UINT8)Index;
      break;
    case IdGpuMem: mCfg.GpuMemMb = mGpuMemMb[MIN (Index, ARRAY_SIZE (mGpuMemMb) - 1)];
      break;
    case IdFanThresh: mCfg.FanThreshold = (UINT8)(45 + 5 * Index);
      break;
    default:
      if ((Id >= IdBootPrio) && (Id < IdBootPrio + mVisCount) && (Index < mVisCount)) {
        SwapBoot (mVis[Id - IdBootPrio], mVis[Index]);        // chosen option into this place
      }

      if ((Id >= IdFanPt0) && (Id <= IdFanPtLast)) {
        mCfg.FanCurve[Id - IdFanPt0] = (UINT8)(10 * Index);
      }

      break;
  }
}

STATIC
VOID
SampleTemp (
  VOID
  )
{
  INT32  T;

  T = HwCpuTempMilliC ();
  if (T == MAX_INT32) {
    return;
  }

  if (mTempCount == TEMP_HIST) {
    CopyMem (mTemp, mTemp + 1, (TEMP_HIST - 1) * sizeof (mTemp[0]));
    mTempCount--;
  }

  mTemp[mTempCount++] = T;
}

//
// text helpers: Y arguments are optical centre lines
//
STATIC
INT32
TextC (
  INT32         X,
  INT32         Cy,
  UINT32        Font,
  RGB           C,
  CONST CHAR16  *S
  )
{
  return GfxText (X, GfxTextTop (Font, Cy), Font, C, S);
}

STATIC
VOID
TextR (
  INT32         Right,
  INT32         Cy,
  UINT32        Font,
  RGB           C,
  CONST CHAR16  *S
  )
{
  GfxText (Right - GfxTextWidth (Font, S), GfxTextTop (Font, Cy), Font, C, S);
}

STATIC
VOID
TextClipC (
  INT32         X,
  INT32         Cy,
  UINT32        Font,
  RGB           C,
  CONST CHAR16  *S,
  INT32         MaxW
  )
{
  TextClip (X, GfxTextTop (Font, Cy), Font, C, S, MaxW);
}

/** Card with an optional title; returns the y below the title. **/
STATIC
INT32
Card (
  INT32         X,
  INT32         Y,
  INT32         W,
  INT32         H,
  CONST CHAR16  *Title
  )
{
  GfxRound (X, Y, W, H, RADIUS, C_CARD, 255, C_STROKE, 1);
  if (Title == NULL) {
    return Y + PAD;
  }

  TextClipC (X + PAD, Y + PAD + 2 * G, FontBodyStrong, Accent (), Tr (Title), W - 2 * PAD);
  return Y + PAD + 4 * G + 2 * G;      // title line (32) + 16
}

/** One label / value line, centred in KV_H; returns KV_H. **/
STATIC
INT32
KeyValue (
  INT32         X,
  INT32         Y,
  INT32         W,
  CONST CHAR16  *Key,
  CONST CHAR16  *Val
  )
{
  TextClipC (X, Y + KV_H / 2, FontCaption, C_TEXT3, Tr (Key), LABEL_W - G);
  TextClipC (X + LABEL_W, Y + KV_H / 2, FontCaption, C_TEXT, Val, W - LABEL_W);
  return KV_H;
}

/** Rounded button / tag, 32 px tall, 16 px side padding; returns its width. **/
STATIC
INT32
Pill (
  INT32         X,
  INT32         Cy,
  CONST CHAR16  *S,
  RGB           Fg,
  RGB           Bg
  )
{
  INT32  W, H;

  H = 4 * G;
  W = GfxTextWidth (FontCaption, S) + 4 * G;
  GfxRound (X, Cy - H / 2, W, H, H / 2, Bg, 255, (Bg == C_CTRL) ? C_CTRL_STR : Bg, 1);
  TextC (X + 2 * G, Cy, FontCaption, Fg, S);
  return W;
}

/** (i) info glyph drawn from shapes, 20 px, centred on (Cx, Cy). **/
STATIC
VOID
InfoIcon (
  INT32  Cx,
  INT32  Cy,
  RGB    C
  )
{
  INT32  R;

  R = 5 * G / 4;                         // 10 px radius
  GfxRound (Cx - R, Cy - R, 2 * R, 2 * R, R, 0, 0, C, 2);
  GfxRound (Cx - 1, Cy - R / 2 - 2, 3, 3, 1, C, 255, 0, 0);       // dot
  GfxFill (Cx - 1, Cy - 1, 3, R / 2 + 3, C);                      // stem
}

STATIC
VOID
DrawHeader (
  VOID
  )
{
  STATIC CONST CHAR16  *WdayJa[] = { L"日曜日", L"月曜日", L"火曜日", L"水曜日", L"木曜日", L"金曜日", L"土曜日" };
  STATIC CONST CHAR16  *WdayEn[] = { L"Sunday", L"Monday", L"Tuesday", L"Wednesday", L"Thursday", L"Friday", L"Saturday" };
  EFI_TIME      T;
  CHAR16        Buf[32];
  INT32         X, Right, Cy, Tw;
  UINTN         Wd, Yr, Mo;
  CONST CHAR16  *Mode;

  GfxFill (0, HDR_H - 1, (INT32)gW, 1, C_STROKE2);
  Cy = HDR_H / 2;

  // left: title over mode, then two chips on the same centre line
  X  = MARGIN;
  Mode = Tr (mEz ? L"EZ Mode" : L"Advanced Mode");
  TextC (X, Cy - 3 * G / 2, FontBodyStrong, C_TEXT, Tr (L"42UEFI Setup"));
  TextC (X, Cy + 2 * G, FontCaption, C_TEXT3, Mode);
  X += MAX (GfxTextWidth (FontBodyStrong, Tr (L"42UEFI Setup")), GfxTextWidth (FontCaption, Mode)) + 5 * G;

  GfxFill (X - 2 * G - G / 2, Cy - 2 * G, 1, 4 * G, C_STROKE2);
  mLangX0 = X;
  X      += Pill (X, Cy, gJapanese ? L"日本語" : L"English", C_TEXT2, C_CTRL);
  mLangX1 = X;
  X      += G;
  Pill (X, Cy, Tr (mEz ? L"Advanced Mode(F7)" : L"EZ Mode(F7)"), C_TEXT2, C_CTRL);

  // right: date / weekday stacked, then the clock
  Right = (INT32)gW - MARGIN;
  if (!EFI_ERROR (gRT->GetTime (&T, NULL))) {
    UnicodeSPrint (Buf, sizeof (Buf), L"%02d:%02d", T.Hour, T.Minute);
    Tw = GfxTextWidth (FontSubtitle, Buf);
    TextC (Right - Tw, Cy, FontSubtitle, C_TEXT, Buf);
    Right -= Tw + 3 * G;

    Yr = T.Year;
    Mo = T.Month;
    if (Mo < 3) {
      Mo += 12;
      Yr--;
    }

    Wd = (T.Day + 13 * (Mo + 1) / 5 + Yr + Yr / 4 - Yr / 100 + Yr / 400 + 6) % 7;
    UnicodeSPrint (Buf, sizeof (Buf), L"%04d/%02d/%02d", T.Year, T.Month, T.Day);
    TextR (Right, Cy - 3 * G / 2, FontCaption, C_TEXT2, Buf);
    TextR (Right, Cy + 2 * G, FontCaption, C_TEXT3, gJapanese ? WdayJa[Wd] : WdayEn[Wd]);
  }
}

STATIC
VOID
DrawBottomBar (
  VOID
  )
{
  CONST CHAR16  *Labels[3];
  INT32         X, Y, Cy, W;
  INTN          Index;

  Labels[0] = Tr (L"Default(F5)");
  Labels[1] = Tr (L"Save & Exit(F10)");
  Labels[2] = Tr (mEz ? L"Advanced Mode(F7)" : L"EZ Mode(F7)");

  Y      = (INT32)gH - BAR_H;
  Cy     = Y + BAR_H / 2;
  mBarY0 = Y;
  GfxFill (0, Y, (INT32)gW, 1, C_STROKE2);

  X = (INT32)gW - MARGIN;
  for (Index = 2; Index >= 0; Index--) {
    W                  = GfxTextWidth (FontCaption, Labels[Index]);
    X                 -= W;
    mBarHitX[Index][0] = X - 3 * G / 2;
    mBarHitX[Index][1] = X + W + 3 * G / 2;
    TextC (X, Cy, FontCaption, C_TEXT2, Labels[Index]);
    if (Index > 0) {
      X -= 3 * G;
      GfxFill (X + 3 * G / 2, Cy - 3 * G / 2, 1, 3 * G, C_STROKE2);
    }
  }

  if ((mToast[0] != 0) && (mTick < mToastUntil)) {
    TextClipC (MARGIN, Cy, FontCaption, C_TEXT, mToast, X - MARGIN - 3 * G);
  } else if (CompareMem (&mCfg, &mSaved, sizeof (mCfg)) != 0) {
    GfxRound (MARGIN, Cy - G / 2 - 1, G + 2, G + 2, G / 2 + 1, C_WARN, 255, 0, 0);
    TextC (MARGIN + 2 * G + G / 2, Cy, FontCaption, C_TEXT2, Tr (L"Unsaved changes"));
  }
}

STATIC
VOID
DrawTempGraph (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H
  )
{
  UINTN  Index;
  INT32  Px, Py, Lx, Ly, Gl;

  GfxRound (X, Y, W, H, RADIUS / 2, C_BASE, 255, C_STROKE2, 1);
  for (Gl = 1; Gl < 4; Gl++) {
    GfxFill (X + 1, Y + H * Gl / 4, W - 2, 1, 0x2B2B2B);
  }

  // 20..100 C over the height, newest sample on the right
  Lx = Ly = -1;
  for (Index = 0; Index < mTempCount; Index++) {
    Px = X + W - G - (INT32)(mTempCount - 1 - Index) * (W - 2 * G) / (TEMP_HIST - 1);
    Py = Y + H - G - (MAX (0, MIN (80000, mTemp[Index] - 20000)) * (H - 2 * G)) / 80000;
    if (Lx >= 0) {
      INT32  Steps = MAX (ABS (Px - Lx), ABS (Py - Ly)), K;

      for (K = 0; K <= Steps; K++) {
        GfxFill (Lx + (Px - Lx) * K / MAX (1, Steps), Ly + (Py - Ly) * K / MAX (1, Steps), 2, 2, Accent ());
      }
    }

    Lx = Px;
    Ly = Py;
  }
}

//
// Fan curve: a dotted line through the points (temperature -> fan level),
// flat to the left of the first point and to the right of the last one,
// with the APU temperature now as a vertical marker.
//
#define FG_T0  40         // x axis, degrees C
#define FG_T1  90

// geometry of the last drawn graph, for the mouse: drag a point up / down
STATIC BOOLEAN  mFgShown;
STATIC INT32    mFgGy, mFgGh, mFgPx[PS4_FAN_CURVE_POINTS], mFgPy[PS4_FAN_CURVE_POINTS];
STATIC INT32    mFgX0, mFgX1, mFgY0, mFgY1;
STATIC INTN     mFgDrag = -1;

STATIC
VOID
Dots (
  INT32  X0,
  INT32  Y0,
  INT32  X1,
  INT32  Y1,
  INT32  Dot,             // dot size, px
  INT32  Step,            // centre distance, px
  RGB    C
  )
{
  INT32  Len, K, N;

  Len = MAX (ABS (X1 - X0), ABS (Y1 - Y0));
  N   = MAX (1, Len / MAX (1, Step));
  for (K = 0; K <= N; K++) {
    GfxRound (X0 + (X1 - X0) * K / N - Dot / 2, Y0 + (Y1 - Y0) * K / N - Dot / 2, Dot, Dot, Dot / 2, C, 255, 0, 0);
  }
}

STATIC
VOID
DrawFanGraph (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H
  )
{
  INT32   Gx, Gy, Gw, Gh, Px[PS4_FAN_CURVE_POINTS], Py[PS4_FAN_CURVE_POINTS], I, T, L, Sel;
  CHAR16  Buf[24];
  ROW     *R;

#define FX(t)  (Gx + ((t) - FG_T0) * Gw / (FG_T1 - FG_T0))
#define FY(l)  (Gy + Gh - (l) * Gh / 100)

  GfxRound (X, Y, W, H, RADIUS, C_CARD, 255, C_STROKE, 1);
  Gx = X + 7 * G;
  Gy = Y + 3 * G;
  Gw = W - 10 * G;
  Gh = H - 9 * G;

  // grid: dotted, every 25 % and every 10 C
  for (L = 0; L <= 100; L += 25) {
    Dots (Gx, FY (L), Gx + Gw, FY (L), (INT32)gS, 2 * G, (L == 0) ? C_TEXT3 : C_STROKE2);
    UnicodeSPrint (Buf, sizeof (Buf), L"%d%%", L);
    TextR (Gx - G, FY (L), FontCaption, C_TEXT3, Buf);
  }

  for (T = FG_T0; T <= FG_T1; T += 10) {
    Dots (FX (T), Gy, FX (T), Gy + Gh, (INT32)gS, 2 * G, C_STROKE2);
    UnicodeSPrint (Buf, sizeof (Buf), L"%d°C", T);
    TextC (FX (T) - GfxTextWidth (FontCaption, Buf) / 2, Gy + Gh + 3 * G, FontCaption, C_TEXT3, Buf);
  }

  // the curve
  Sel = -1;
  R   = (mSel[mPage] < mRowCount) ? &mRows[mSel[mPage]] : NULL;
  if ((R != NULL) && (R->Id >= IdFanPt0) && (R->Id <= IdFanPtLast)) {
    Sel = (INT32)(R->Id - IdFanPt0);
  }

  for (I = 0; I < PS4_FAN_CURVE_POINTS; I++) {
    Px[I] = FX (gPs4FanCurveTemps[I]);
    Py[I] = FY (MIN (mCfg.FanCurve[I], 100));
    mFgPx[I] = Px[I];
    mFgPy[I] = Py[I];
  }

  mFgShown = TRUE;
  mFgGy    = Gy;
  mFgGh    = Gh;
  mFgX0    = X;
  mFgX1    = X + W;
  mFgY0    = Y;
  mFgY1    = Y + H;
  if (mFgDrag >= 0) {
    Sel = (INT32)mFgDrag;
  }

  Dots (FX (FG_T0), Py[0], Px[0], Py[0], 2 * (INT32)gS, 3 * (INT32)gS, Accent ());
  for (I = 1; I < PS4_FAN_CURVE_POINTS; I++) {
    Dots (Px[I - 1], Py[I - 1], Px[I], Py[I], 2 * (INT32)gS, 3 * (INT32)gS, Accent ());
  }

  Dots (Px[PS4_FAN_CURVE_POINTS - 1], Py[PS4_FAN_CURVE_POINTS - 1], FX (FG_T1), Py[PS4_FAN_CURVE_POINTS - 1],
    2 * (INT32)gS, 3 * (INT32)gS, Accent ());

  // APU temperature now
  if ((mFanTemp >= FG_T0) && (mFanTemp <= FG_T1)) {
    INT32  Lx = FX ((INT32)mFanTemp);
    INT32  Ly = FY ((INT32)Ps4FanCurveLevel (mCfg.FanCurve, mFanTemp));

    Dots (Lx, Gy, Lx, Gy + Gh, (INT32)gS, G, C_WARN);
    GfxRound (Lx - G, Ly - G, 2 * G, 2 * G, G, C_WARN, 255, 0, 0);
    UnicodeSPrint (Buf, sizeof (Buf), L"%d°C", mFanTemp);
    TextC (Lx + G, Gy + G, FontCaption, C_WARN, Buf);
  }

  // points: the selected one bigger, with its value
  for (I = 0; I < PS4_FAN_CURVE_POINTS; I++) {
    INT32  Rr = (I == Sel) ? 2 * G : 3 * G / 2;

    GfxRound (Px[I] - Rr, Py[I] - Rr, 2 * Rr, 2 * Rr, Rr, Accent (), 255, (I == Sel) ? C_TEXT : C_CARD, (INT32)gS);
    UnicodeSPrint (Buf, sizeof (Buf), L"%d%%", MIN (mCfg.FanCurve[I], 100));
    if (I == Sel) {
      TextC (Px[I] - GfxTextWidth (FontBodyStrong, Buf) / 2, Py[I] - 4 * G, FontBodyStrong, C_TEXT, Buf);
    } else {
      TextC (Px[I] - GfxTextWidth (FontCaption, Buf) / 2, Py[I] - 3 * G, FontCaption, C_TEXT3, Buf);
    }
  }

#undef FX
#undef FY
}

STATIC
VOID
DrawEz (
  INT32  Top,
  INT32  Bottom
  )
{
  INT32         X, Y, W, Lw, Rw, Ry, Cw, Ch, Iw, Ih;
  CHAR16        Buf[96], A[16], B[16];
  UINTN         Index, Shown;
  CONST CHAR16  **Names;
  UINTN         Count, Cur;
  DISK_ENTRY    *D;

  X  = MARGIN;
  W  = (INT32)gW - 2 * MARGIN;
  Rw = (W - GAP) * 36 / 100;
  Lw = W - GAP - Rw;

  // ---- left: information
  Ih = PAD + 6 * G + 6 * G + 6 * KV_H + PAD;      // title, model line, six key/values
  Ry = Card (X, Top, Lw, Ih, L"Information");
  TextClipC (X + PAD, Ry + 2 * G, FontSubtitle, C_TEXT, gHw.Model, Lw - 2 * PAD);
  Ry += 6 * G;
  Iw  = Lw - 2 * PAD;
  Ry += KeyValue (X + PAD, Ry, Iw, L"Generation", gHw.Generation);
  Ry += KeyValue (X + PAD, Ry, Iw, L"APU", gHw.Apu);
  Ry += KeyValue (X + PAD, Ry, Iw, L"Southbridge", gHw.Southbridge);
  UnicodeSPrint (Buf, sizeof (Buf), L"%d x %s  \x00B7  %ld MHz", gHw.Cores, gHw.CpuCore, DivU64x32 (gHw.TscHz, 1000000));
  Ry += KeyValue (X + PAD, Ry, Iw, L"CPU", Buf);
  UnicodeSPrint (Buf, sizeof (Buf), L"%s / %s", HwSize (gHw.MemTotal - gHw.MemFree, A), HwSize (gHw.MemTotal, B));
  Ry += KeyValue (X + PAD, Ry, Iw, L"Memory", Buf);
  UnicodeSPrint (Buf, sizeof (Buf), L"%s  \x00B7  UEFI %d.%d  \x00B7  Setup %s", gHw.FwVendor, gHw.UefiRevision >> 16, (gHw.UefiRevision & 0xFFFF) / 10, FW_VERSION);
  KeyValue (X + PAD, Ry, Iw, L"Firmware", Buf);

  // ---- left, second row: CPU temperature | storage
  Y  = Top + Ih + GAP;
  Ch = Bottom - Y;
  Cw = (Lw - GAP) * 2 / 5;
  Ry = Card (X, Y, Cw, Ch, L"CPU temperature");
  if (mTempCount != 0) {
    UnicodeSPrint (Buf, sizeof (Buf), L"%d.%d\x00B0" L"C", mTemp[mTempCount - 1] / 1000, (mTemp[mTempCount - 1] % 1000) / 100);
  } else {
    StrCpyS (Buf, ARRAY_SIZE (Buf), L"--");
  }

  TextC (X + PAD, Ry + 3 * G, FontTitle, C_TEXT, Buf);
  Ry += 6 * G + 2 * G;
  DrawTempGraph (X + PAD, Ry, Cw - 2 * PAD, Y + Ch - PAD - Ry);

  X += Cw + GAP;
  Cw = Lw - Cw - GAP;
  Ry = Card (X, Y, Cw, Ch, L"Storage information");
  Shown = 0;
  for (Index = 0; (Index < gHw.DiskCount) && (Ry + KV_H <= Y + Ch - PAD); Index++) {
    D = &gHw.Disks[Index];
    Pill (X + PAD, Ry + KV_H / 2, D->Ps4Image ? L"IMG" : (D->Removable ? L"USB" : L"SATA"),
      D->Ps4Image ? Accent () : C_TEXT2, D->Ps4Image ? GfxMix (C_CARD, Accent (), 40) : C_CTRL);
    TextR (X + Cw - PAD, Ry + KV_H / 2, FontCaption, C_TEXT3, HwSize (D->Bytes, A));
    TextClipC (X + PAD + 9 * G, Ry + KV_H / 2, FontCaption, C_TEXT, D->Name, Cw - 2 * PAD - 9 * G - 14 * G);
    Ry += KV_H;
    Shown++;
  }

  if (Shown == 0) {
    TextC (X + PAD, Ry + KV_H / 2, FontCaption, C_TEXT3, Tr (L"No disks"));
  }

  // ---- right: hypervisor selector
  X  = MARGIN + Lw + GAP;
  Ch = PAD + 6 * G + 3 * G + 2 * G + CTRL_H + PAD;
  Ry = Card (X, Top, Rw, Ch, L"Hypervisor");
  TextC (X + PAD, Ry + G, FontCaption, C_TEXT3, Tr (L"Needed to run Windows."));
  Ry += 3 * G + 2 * G;
  ChoiceList (IdHvMode, &Names, &Count, &Cur);
  mEzHvX0 = X + PAD;
  mEzHvX1 = X + Rw - PAD;
  mEzHvY0 = Ry;
  mEzHvY1 = Ry + CTRL_H;
  GfxRound (mEzHvX0, mEzHvY0, mEzHvX1 - mEzHvX0, CTRL_H, RADIUS, C_CTRL, 255,
    (mEzSel == 0) ? Accent () : C_CTRL_STR, (mEzSel == 0) ? 2 : 1);
  TextC (mEzHvX0 + 2 * G, Ry + CTRL_H / 2, FontBody, C_TEXT3, L"\x2039");
  TextR (mEzHvX1 - 2 * G, Ry + CTRL_H / 2, FontBody, C_TEXT3, L"\x203A");
  TextC (mEzHvX0 + (mEzHvX1 - mEzHvX0 - GfxTextWidth (FontBody, Tr (Names[Cur]))) / 2, Ry + CTRL_H / 2, FontBody,
    (mCfg.HvMode == Ps4HvOff) ? C_WARN : C_TEXT, Tr (Names[Cur]));

  // ---- right: boot priority
  Y  = Top + Ch + GAP;
  Ch = Bottom - Y;
  Ry = Card (X, Y, Rw, Ch, L"Boot priority");
  TextC (X + PAD, Ry + G, FontCaption, C_TEXT3, Tr (L"Choose one and press Enter to boot."));
  Ry          += 3 * G + 2 * G;
  mEzBootH     = ROW_H;
  mEzBootX0    = X + PAD;
  mEzBootX1    = X + Rw - PAD;
  mEzBootCount = 0;
  for (Index = 0; (Index < mBootCount) && (mEzBootCount < MAX_BOOT); Index++) {
    BOOLEAN  Sel;

    if ((mBoot[Index].Attributes & LOAD_OPTION_HIDDEN) != 0) {
      continue;
    }

    if (Ry + ROW_H > Y + Ch - PAD) {
      break;
    }

    Sel                       = (mEzSel == mEzBootCount + 1);
    mEzBootIdx[mEzBootCount]  = Index;
    mEzBootY[mEzBootCount]    = Ry;
    GfxRound (mEzBootX0, Ry, mEzBootX1 - mEzBootX0, ROW_H, RADIUS, Sel ? C_CARD_HI : C_BASE, 255,
      Sel ? Accent () : C_STROKE2, Sel ? 2 : 1);
    // order number in a circle
    UnicodeSPrint (Buf, sizeof (Buf), L"%d", mEzBootCount + 1);
    GfxRound (mEzBootX0 + 2 * G, Ry + ROW_H / 2 - 3 * G / 2, 3 * G, 3 * G, 3 * G / 2, Sel ? Accent () : C_CTRL, 255, 0, 0);
    TextC (mEzBootX0 + 2 * G + (3 * G - GfxTextWidth (FontCaption, Buf)) / 2, Ry + ROW_H / 2, FontCaption, Sel ? 0x000000 : C_TEXT2, Buf);
    TextClipC (mEzBootX0 + 7 * G, Ry + ROW_H / 2, FontCaption, C_TEXT, mBoot[Index].Description, mEzBootX1 - mEzBootX0 - 9 * G);
    Ry += ROW_H + G;
    mEzBootCount++;
  }

  if (mEzSel > mEzBootCount) {
    mEzSel = mEzBootCount;
  }
}

STATIC
VOID
DrawTabs (
  VOID
  )
{
  INT32  X, Y, W, Cy;
  UINTN  Index;

  Y      = HDR_H;
  Cy     = Y + TAB_H / 2;
  mTabY0 = Y;
  mTabY1 = Y + TAB_H;
  GfxFill (0, Y + TAB_H - 1, (INT32)gW, 1, C_STROKE2);
  X = MARGIN;
  for (Index = 0; Index < PageCount; Index++) {
    BOOLEAN  On = (Index == (UINTN)mPage);

    W                  = GfxTextWidth (On ? FontBodyStrong : FontBody, Tr (mTabNames[Index]));
    mTabHitX[Index][0] = X - 2 * G;
    mTabHitX[Index][1] = X + W + 2 * G;
    TextC (X, Cy, On ? FontBodyStrong : FontBody, On ? C_TEXT : C_TEXT3, Tr (mTabNames[Index]));
    if (On) {
      mTabX = Ease (mTabX, X);
      GfxRound (mTabX, Y + TAB_H - 3, W, 3, 1, Accent (), 255, 0, 0);
    }

    X += W + 5 * G;
  }
}

STATIC
VOID
DrawHwColumn (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H
  )
{
  CHAR16  Buf[48], A[16];
  INT32   Ry, Lx;

  Ry = Card (X, Y, W, H, L"Hardware information");
  Lx = X + PAD;

#define HW_SECTION(Title)                                                     \
  TextC (Lx, Ry + 2 * G, FontCaption, C_TEXT2, Tr (Title));                    \
  Ry += 4 * G;
#define HW_ROW(K, V)                                                          \
  TextClipC (Lx, Ry + KV_H / 2, FontCaption, C_TEXT3, Tr (K), W - 2 * PAD - G - GfxTextWidth (FontCaption, V));                     \
  TextR (X + W - PAD, Ry + KV_H / 2, FontCaption, C_TEXT, V);                  \
  Ry += KV_H;

  {
    CHAR16  T[16];

    if (mTempCount != 0) {
      UnicodeSPrint (T, sizeof (T), L"%d\x00B0" L"C", mTemp[mTempCount - 1] / 1000);
    } else {
      StrCpyS (T, ARRAY_SIZE (T), L"--");
    }

    HW_SECTION (L"CPU");
    UnicodeSPrint (Buf, sizeof (Buf), L"%ld MHz", DivU64x32 (gHw.TscHz, 1000000));
    HW_ROW (L"Frequency", Buf);
    HW_ROW (L"Temperature", T);
    UnicodeSPrint (Buf, sizeof (Buf), L"%d", gHw.Cores);
    HW_ROW (L"Cores", Buf);
    HW_ROW (L"AMD-V", Tr (gHw.Svm ? L"Supported" : L"Not available"));
  }

  GfxFill (Lx, Ry + G, W - 2 * PAD, 1, C_STROKE2);
  Ry += 3 * G;
  HW_SECTION (L"Memory");
  HW_ROW (L"Capacity", HwSize (gHw.MemTotal, A));
  HW_ROW (L"Free", HwSize (gHw.MemFree, A));

  GfxFill (Lx, Ry + G, W - 2 * PAD, 1, C_STROKE2);
  Ry += 3 * G;
  HW_SECTION (L"Storage");
  UnicodeSPrint (Buf, sizeof (Buf), L"%d", gHw.DiskCount - gHw.ImageCount);
  HW_ROW (L"Disks", Buf);
  UnicodeSPrint (Buf, sizeof (Buf), L"%d", gHw.ImageCount);
  HW_ROW (L"Images", Buf);

#undef HW_SECTION
#undef HW_ROW
}

STATIC
VOID
DrawHelpLine (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H
  )
{
  ROW    *R;
  INT32  Cy, Ix;

  R = (mSel[mPage] < mRowCount) ? &mRows[mSel[mPage]] : NULL;
  GfxRound (X, Y, W, H, RADIUS, 0x1E1E1E, 255, C_STROKE, 1);
  if (R == NULL) {
    return;
  }

  Cy = Y + H / 2;
  Ix = X + PAD;
  // the icon shares the centre line of the first text line
  InfoIcon (Ix + 5 * G / 4, (R->Help[0] != 0) ? Cy - 2 * G : Cy, C_TEXT3);
  Ix += 5 * G / 2 + 2 * G;
  if (R->Help[0] != 0) {
    TextClipC (Ix, Cy - 2 * G, FontCaption, C_TEXT, R->Label, W - (Ix - X) - PAD);
    TextClipC (Ix, Cy + 2 * G, FontCaption, C_TEXT3, R->Help, W - (Ix - X) - PAD);
  } else {
    TextClipC (Ix, Cy, FontCaption, C_TEXT, R->Label, W - (Ix - X) - PAD);
  }
}

STATIC
VOID
DrawPopup (
  VOID
  )
{
  CONST CHAR16  **Names;
  UINTN         Count, Cur, Index;
  INT32         Y;

  ChoiceList (mPopup.Id, &Names, &Count, &Cur);
  mPopup.Count = Count;
  // drop shadow, then the menu
  GfxRound (mPopup.X - 2, mPopup.Y + 2, mPopup.W + 4, (INT32)Count * mPopup.Ih + 2 * G + 4, RADIUS + 2, 0x000000, 90, 0, 0);
  GfxRound (mPopup.X, mPopup.Y, mPopup.W, (INT32)Count * mPopup.Ih + 2 * G, RADIUS, 0x2C2C2C, 255, C_STROKE2, 1);
  for (Index = 0; Index < Count; Index++) {
    Y = mPopup.Y + G + (INT32)Index * mPopup.Ih;
    if (Index == mPopup.Sel) {
      GfxRound (mPopup.X + G / 2, Y, mPopup.W - G, mPopup.Ih, RADIUS / 2, 0x383838, 255, 0, 0);
      GfxRound (mPopup.X + G / 2, Y + mPopup.Ih / 2 - 2 * G, 3, 4 * G, 1, Accent (), 255, 0, 0);
    }

    TextClipC (mPopup.X + 2 * G, Y + mPopup.Ih / 2, FontBody, C_TEXT, Tr (Names[Index]), mPopup.W - 4 * G);
  }
}

STATIC
INT32
RowHeight (
  ROW  *R
  )
{
  return ROW_H;
}

STATIC
VOID
DrawToggle (
  INT32    X,
  INT32    Cy,
  BOOLEAN  On
  )
{
  INT32  W, H, K;

  H = 3 * G;            // 24 x 48
  W = 6 * G;
  K = H / 2 - G / 2 - 1;
  if (On) {
    GfxRound (X, Cy - H / 2, W, H, H / 2, Accent (), 255, 0, 0);
    GfxRound (X + W - H / 2 - K, Cy - K, 2 * K, 2 * K, K, 0x000000, 255, 0, 0);
  } else {
    GfxRound (X, Cy - H / 2, W, H, H / 2, C_CTRL, 255, C_TEXT3, 1);
    GfxRound (X + H / 2 - K + 2, Cy - K + 2, 2 * K - 4, 2 * K - 4, K - 2, C_TEXT2, 255, 0, 0);
  }
}

STATIC INT32  mChoiceBox[MAX_ROWS][2];      // x, width of a choice row's box (popup anchor)

STATIC
VOID
DrawRows (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H
  )
{
  INT32   Ry, Cy, Used, Cw, Inner, Gap;
  UINTN   Index, Sel, Top, Bottom;
  ROW     *R;
  BOOLEAN IsSel, NextInfo, PrevInfo;

  Sel = mSel[mPage];
  Top = mTop[mPage];
  if (Sel < Top) {
    Top = Sel;
    if ((Top > 0) && (mRows[Top - 1].Kind == RowHeader)) {
      Top--;
    }
  }

  for ( ; ;) {
    Used = 0;
    for (Index = Top; Index <= Sel && Index < mRowCount; Index++) {
      Used += ROW_H + G;
    }

    if ((Used <= H) || (Top >= Sel)) {
      break;
    }

    Top++;
  }

  mTop[mPage] = Top;
  mRowsX0     = X;
  mRowsX1     = X + W;
  SetMem (mRowHitY, sizeof (mRowHitY), 0xFF);
  Inner = 3 * G;                          // text inset inside a row
  Cw    = W * 40 / 100;                   // control / value column

  Ry     = Y;
  Bottom = Top;
  for (Index = Top; Index < mRowCount; Index++) {
    R = &mRows[Index];
    if (Ry + ROW_H > Y + H) {
      break;
    }

    Bottom          = Index;
    mRowHitY[Index] = Ry;
    IsSel           = (Index == Sel);
    Cy              = Ry + ROW_H / 2;
    NextInfo        = (R->Kind == RowInfo) && (Index + 1 < mRowCount) && (mRows[Index + 1].Kind == RowInfo);
    PrevInfo        = (R->Kind == RowInfo) && (Index > 0) && (mRows[Index - 1].Kind == RowInfo);

    if (R->Kind == RowHeader) {
      // section title sits on the bottom of its slot, 8 px above the group
      if (R->Label[0] != 0) {
        TextClipC (X + G / 2, Ry + ROW_H - 2 * G, FontCaption, C_TEXT2, R->Label, W - G);
      }

      Ry += ROW_H;
      continue;
    }

    {
      RGB  Fill = IsSel ? C_CARD_HI : C_CARD;

      GfxRound (X, Ry, W, ROW_H, RADIUS, Fill, 255, 0, 0);
      if (PrevInfo) {
        GfxFill (X, Ry, W, RADIUS, Fill);
        GfxFill (X + Inner, Ry, W - 2 * Inner, 1, 0x1F1F1F);
      }

      if (NextInfo) {
        GfxFill (X, Ry + ROW_H - RADIUS, W, RADIUS, Fill);
      }

      if (IsSel) {
        mSelY = Ry;
        GfxRound (X, Cy - 2 * G, 3, 4 * G, 1, Accent (), 255, 0, 0);
      }
    }

    TextClipC (X + Inner, Cy, FontBody, C_TEXT, R->Label, W - Cw - 2 * Inner);

    switch (R->Kind) {
      case RowToggle:
        DrawToggle (X + W - Inner - 6 * G, Cy, R->On);
        TextR (X + W - Inner - 6 * G - 2 * G, Cy, FontBody, C_TEXT2, R->Value);
        break;

      case RowChoice:
      {
        INT32  Bw = MIN (Cw, 30 * G);
        INT32  Bx = X + W - Inner - Bw;
        INT32  By = Cy - CTRL_H / 2;
        INT32  Vx0, Vy0, D;

        mChoiceBox[Index][0] = Bx;
        mChoiceBox[Index][1] = Bw;
        GfxRound (Bx, By, Bw, CTRL_H, RADIUS / 2 + 2, C_CTRL, 255, C_CTRL_STR, 1);
        TextClipC (Bx + 2 * G, Cy, FontBody, C_TEXT, R->Value, Bw - 6 * G);
        // chevron-down: 45 degree, 2 px stroke, 12 px wide, 16 px from the right
        Vx0 = Bx + Bw - 2 * G - 3 * G / 2;
        Vy0 = Cy - G / 2;
        for (D = 0; D < 3 * G / 4; D++) {
          GfxFill (Vx0 + D, Vy0 + D, 2, 2, C_TEXT2);
          GfxFill (Vx0 + 3 * G / 2 - 2 - D, Vy0 + D, 2, 2, C_TEXT2);
        }

        break;
      }

      case RowAction:
        TextR (X + W - Inner, Cy, FontBody, C_TEXT3, L"\x203A");
        if (R->Value[0] != 0) {
          TextR (X + W - Inner - 3 * G, Cy, FontBody, C_TEXT3, R->Value);
        }

        break;

      default:
        if (GfxTextWidth (FontBody, R->Value) > Cw) {
          TextClipC (X + W - Inner - Cw, Cy, FontBody, C_TEXT2, R->Value, Cw);
        } else {
          TextR (X + W - Inner, Cy, FontBody, C_TEXT2, R->Value);
        }

        break;
    }

    Gap = NextInfo ? 0 : G;
    Ry += ROW_H + Gap;
  }

  if ((Top > 0) || (Bottom + 1 < mRowCount)) {
    INT32  Th, Tp;

    Th = MAX (4 * G, H * (INT32)(Bottom - Top + 1) / (INT32)mRowCount);
    Tp = Y + (H - Th) * (INT32)Top / (INT32)MAX (1, mRowCount - (Bottom - Top + 1));
    GfxRound (X + W + G, Tp, 3, Th, 1, 0x6A6A6A, 255, 0, 0);
  }
}

STATIC
VOID
DrawDialog (
  VOID
  )
{
  INT32  W, H, X, Y, Fh, Bh, Th;

  GfxBlend (0, 0, (INT32)gW, (INT32)gH, 0x000000, 120);
  W  = 64 * G;
  Fh = 10 * G;                 // button area
  Bh = CTRL_H;
  Th = 2 * (INT32)GfxCharH (FontCaption);
  H  = PAD + 4 * G + 2 * G + Th + PAD + Fh;
  X  = ((INT32)gW - W) / 2;
  Y  = ((INT32)gH - H) / 2;
  GfxRound (X - 2, Y + 4, W + 4, H + 4, RADIUS + 2, 0x000000, 100, 0, 0);
  GfxRound (X, Y, W, H, RADIUS, C_CARD, 255, C_STROKE2, 1);
  GfxRound (X + 1, Y + H - Fh, W - 2, Fh - 1, RADIUS, C_BASE, 255, 0, 0);
  GfxFill (X + 1, Y + H - Fh, W - 2, RADIUS, C_BASE);
  GfxFill (X + 1, Y + H - Fh, W - 2, 1, C_STROKE);

  TextClipC (X + PAD, Y + PAD + 2 * G, FontBodyStrong, C_TEXT, mDlg.Title, W - 2 * PAD);
  DrawWrapped (X + PAD, Y + PAD + 6 * G, W - 2 * PAD, FontCaption, C_TEXT2, mDlg.Text);

  mDlgBtnW = (W - 2 * PAD - G) / 2;
  mDlgBtnX = X + PAD;
  mDlgBtnY = Y + H - Fh + (Fh - Bh) / 2;
  GfxRound (mDlgBtnX, mDlgBtnY, mDlgBtnW, Bh, RADIUS / 2 + 2, Accent (), 255, 0, 0);
  TextC (mDlgBtnX + (mDlgBtnW - GfxTextWidth (FontBody, Tr (L"Yes"))) / 2, mDlgBtnY + Bh / 2, FontBody, 0x000000, Tr (L"Yes"));
  GfxRound (mDlgBtnX + mDlgBtnW + G, mDlgBtnY, mDlgBtnW, Bh, RADIUS / 2 + 2, C_CTRL, 255, C_CTRL_STR, 1);
  TextC (mDlgBtnX + mDlgBtnW + G + (mDlgBtnW - GfxTextWidth (FontBody, Tr (L"No"))) / 2, mDlgBtnY + Bh / 2, FontBody, C_TEXT, Tr (L"No"));
  GfxRound (mDlgBtnX + (INT32)mDlg.Sel * (mDlgBtnW + G) - 3, mDlgBtnY - 3, mDlgBtnW + 6, Bh + 6, RADIUS / 2 + 5, 0, 0, C_TEXT, 2);
}

STATIC
VOID
DrawCursor (
  VOID
  )
{
  STATIC CONST CHAR8  *Arrow[] = {
    "X",           "XX",          "XoX",         "XooX",
    "XoooX",       "XooooX",      "XoooooX",     "XooooooX",
    "XoooooooX",   "XooooooooX",  "XoooooooooX", "XooooooXXXXX",
    "XoooXooX",    "XooXXooX",    "XoX  XooX",   "XX   XooX",
    "X     XooX",  "      XooX",  "       XX",
  };
  UINTN  Row, Col;
  INT32  S;

  if (!mMouseSeen) {
    return;
  }

  S = (INT32)gS;
  for (Row = 0; Row < ARRAY_SIZE (Arrow); Row++) {
    for (Col = 0; Arrow[Row][Col] != 0; Col++) {
      if (Arrow[Row][Col] != ' ') {
        GfxFill (mMx + (INT32)Col * S, mMy + (INT32)Row * S, S, S, (Arrow[Row][Col] == 'X') ? 0x000000 : 0xFFFFFF);
      }
    }
  }
}

STATIC
VOID
Draw (
  VOID
  )
{
  INT32  Top, Bottom, X, W, Hh, ColX;

  BuildRows ();
  GfxFill (0, 0, (INT32)gW, (INT32)gH, C_BASE2);
  DrawHeader ();
  Bottom = (INT32)gH - BAR_H - PAD;

  if (mEz) {
    DrawEz (HDR_H + PAD, Bottom);
  } else {
    DrawTabs ();
    Top  = HDR_H + TAB_H + PAD;
    ColX = (INT32)gW - MARGIN - HWCOL_W;
    X    = MARGIN;
    W    = ColX - GAP - X;
    Hh   = 11 * G;
    mFgShown = FALSE;
    if ((mPage == PageFan) && (mCfg.FanMode == Ps4FanCurve)) {
      INT32  Gh = 40 * G;

      DrawFanGraph (X, Top, W - 2 * G, Gh);
      Top += Gh + 2 * G;
    }

    DrawRows (X, Top, W - 2 * G, Bottom - Hh - GAP - Top);
    DrawHelpLine (X, Bottom - Hh, W, Hh);
    DrawHwColumn (ColX, Top, HWCOL_W, Bottom - Top);
    if (mPopup.Active) {
      DrawPopup ();
    }
  }

  DrawBottomBar ();
  if (mDlg.Active) {
    DrawDialog ();
  }

  DrawCursor ();
  GfxFlush ();
}

//
// ---------------------------------------------------------------- actions
//
STATIC
VOID
EFIAPI
Toast (
  CONST CHAR16  *Fmt,
  ...
  )
{
  VA_LIST  Va;

  VA_START (Va, Fmt);
  UnicodeVSPrint (mToast, sizeof (mToast), Tr (Fmt), Va);
  VA_END (Va);
  mToastUntil = mTick + 90;
}

STATIC
VOID
Ask (
  CONST CHAR16  *Title,
  CONST CHAR16  *Text,
  UINTN         Action
  )
{
  mDlg.Active = TRUE;
  mDlg.Title  = Tr (Title);
  mDlg.Action = Action;
  mDlg.Sel    = 0;
  StrCpyS (mDlg.Text, ARRAY_SIZE (mDlg.Text), Tr (Text));
  mDlg.NoAction = IdNone;
}

STATIC
VOID
RefreshBoot (
  VOID
  )
{
  if (mBoot != NULL) {
    EfiBootManagerFreeLoadOptions (mBoot, mBootCount);
  }

  mBoot = EfiBootManagerGetLoadOptions (&mBootCount, LoadOptionTypeBoot);
  if (mBoot == NULL) {
    mBootCount = 0;
  }
}

/** Remember the current boot priority in mCfg (descriptions). **/
STATIC
VOID
BootOrderToCfg (
  VOID
  )
{
  UINTN  I, N;

  ZeroMem (mCfg.BootOrder, sizeof (mCfg.BootOrder));
  for (I = 0, N = 0; (I < mBootCount) && (N < PS4_BOOT_ORDER_MAX); I++) {
    if (((mBoot[I].Attributes & LOAD_OPTION_HIDDEN) != 0) || (mBoot[I].Description == NULL)) {
      continue;
    }

    UnicodeStrnToAsciiStrS (mBoot[I].Description, PS4_BOOT_DESC_LEN - 1, mCfg.BootOrder[N], PS4_BOOT_DESC_LEN, NULL);
    N++;
  }
}

/**
  Swap two boot options (indexes into mBoot, which is in BootOrder order).
  BootOrder changes at once; the order is kept in the settings (boot.order)
  so that it survives power-off.
**/
STATIC
VOID
SwapBoot (
  UINTN  A,
  UINTN  B
  )
{
  UINTN   I;
  UINT16  *Order;
  UINT16  T;

  if ((A == B) || (A >= mBootCount) || (B >= mBootCount)) {
    return;
  }

  Order = AllocatePool (mBootCount * sizeof (UINT16));
  if (Order == NULL) {
    return;
  }

  for (I = 0; I < mBootCount; I++) {
    Order[I] = (UINT16)mBoot[I].OptionNumber;
  }

  T        = Order[A];
  Order[A] = Order[B];
  Order[B] = T;
  gRT->SetVariable (
         L"BootOrder",
         &gEfiGlobalVariableGuid,
         EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
         mBootCount * sizeof (UINT16),
         Order
         );
  FreePool (Order);
  RefreshBoot ();
  BootVisible ();
  BootOrderToCfg ();
}

STATIC
BOOLEAN
Save (
  VOID
  )
{
  UINTN  Files;

  if (EFI_ERROR (Ps4ConfigSave (&mCfg, &Files)) || (Files == 0)) {
    Toast (L"Could not save the settings (data/4edk2/img/ps4setup.nv is missing)");
    // the variable still holds them for this boot
    CopyMem (&mSaved, &mCfg, sizeof (mCfg));
    Ps4ConfigVramRequest (&mCfg, NULL);
    return FALSE;
  }

  CopyMem (&mSaved, &mCfg, sizeof (mCfg));
  if (Ps4ConfigVramRequest (&mCfg, NULL)) {
    Toast (L"Saved. GPU memory changes at the next restart");
  } else {
    Toast (L"Settings saved to %d volume(s)", Files);
  }

  return TRUE;
}

STATIC
VOID
TextMode (
  VOID
  )
{
  gST->ConOut->SetAttribute (gST->ConOut, EFI_LIGHTGRAY | EFI_BACKGROUND_BLACK);
  gST->ConOut->ClearScreen (gST->ConOut);
  gST->ConOut->EnableCursor (gST->ConOut, TRUE);
}

STATIC
VOID
StartFvApp (
  EFI_GUID  *File
  )
{
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH  Node;
  EFI_DEVICE_PATH_PROTOCOL           *Dp;
  EFI_HANDLE                         *Fvs;
  EFI_HANDLE                         H;
  EFI_STATUS                         Status;
  UINTN                              Count, Index;

  // the application may sit in any firmware volume: try them all
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiFirmwareVolume2ProtocolGuid, NULL, &Count, &Fvs);
  if (EFI_ERROR (Status)) {
    Toast (L"No firmware volume (%r)", Status);
    return;
  }

  EfiInitializeFwVolDevicepathNode (&Node, File);
  Status = EFI_NOT_FOUND;
  for (Index = 0; Index < Count; Index++) {
    Dp = AppendDevicePathNode (DevicePathFromHandle (Fvs[Index]), (EFI_DEVICE_PATH_PROTOCOL *)&Node);
    if (Dp == NULL) {
      continue;
    }

    Status = gBS->LoadImage (TRUE, mImage, Dp, NULL, 0, &H);
    FreePool (Dp);
    if (!EFI_ERROR (Status)) {
      break;
    }
  }

  FreePool (Fvs);
  if (EFI_ERROR (Status)) {
    Toast (L"Not in this firmware (%r)", Status);
    return;
  }

  TextMode ();
  gBS->StartImage (H, NULL, NULL);
  mSelY = mTabX = -1;
}

STATIC VOID BootNow (UINTN Index);

STATIC
VOID
Execute (
  UINTN  Id
  )
{
  switch (Id) {
    case IdSaveExit:
      Save ();
      mQuit = TRUE;
      break;
    case IdDiscardExit:
      CopyMem (&mCfg, &mSaved, sizeof (mCfg));
      gJapanese = (mCfg.Language != 1);
      mQuit     = TRUE;
      break;
    case IdSaveReset:
      Save ();
      gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
      break;
    case IdReset:
      gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
      break;
    case IdPowerOff:
      gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
      break;
    case IdBootNow:
      if (mPendingBoot < mBootCount) {
        BootNow (mPendingBoot);
      }

      break;
    case IdDefaults:
      Ps4ConfigDefaults (&mCfg);
      gJapanese = (mCfg.Language != 1);
      Toast (L"Defaults loaded - save to keep them");
      break;
    default:
      break;
  }
}

STATIC
VOID
Change (
  ROW   *R,
  INTN  Dir
  )
{
  switch (R->Id) {
    case IdHvMode:    mCfg.HvMode = (UINT8)((mCfg.HvMode + 3 + Dir) % 3);
      break;
    case IdHvNoClass: mCfg.HvNoClass = !mCfg.HvNoClass;
      break;
    case IdHvNoGhost: mCfg.HvNoGhost = !mCfg.HvNoGhost;
      break;
    case IdHvMcfg:    mCfg.HvKeepMcfg = !mCfg.HvKeepMcfg;
      break;
    case IdHvOneCpu:  mCfg.HvOneCpu = !mCfg.HvOneCpu;
      break;
    case IdHvStats:   mCfg.HvStats = !mCfg.HvStats;
      break;
    case IdHvCfgLog:  mCfg.HvCfgLog = !mCfg.HvCfgLog;
      break;
    case IdSecureBoot: mCfg.SecureBoot = !mCfg.SecureBoot;
      break;
    case IdTpm:       mCfg.Tpm = !mCfg.Tpm;
      break;
    case IdAccent:    mCfg.Accent = (UINT8)((mCfg.Accent + Ps4AccentCount + Dir) % Ps4AccentCount);
      break;
    case IdLang:      mCfg.Language = (mCfg.Language == 1) ? 0 : 1;
      gJapanese     = (mCfg.Language != 1);
      break;
    case IdAnim:      mCfg.Animations = !mCfg.Animations;
      break;
    case IdHex:       mCfg.ShowHex = !mCfg.ShowHex;
      break;
    case IdGpuMem:    mCfg.GpuMemMb = mGpuMemMb[(GpuMemIndex () + ARRAY_SIZE (mGpuMemMb) + Dir) % ARRAY_SIZE (mGpuMemMb)];
      break;
    case IdFanMode:   mCfg.FanMode = (UINT8)((mCfg.FanMode + Ps4FanModeCount + Dir) % Ps4FanModeCount);
      break;
    case IdFanThresh: mCfg.FanThreshold = (UINT8)MAX (45, MIN (85, (INTN)mCfg.FanThreshold + 5 * Dir));
      break;
    default:
      if ((R->Id >= IdFanPt0) && (R->Id <= IdFanPtLast)) {
        UINT8  *L = &mCfg.FanCurve[R->Id - IdFanPt0];

        *L = (UINT8)MAX (0, MIN (100, ((INTN)*L / 5 + Dir) * 5));
      } else if ((R->Id >= IdBootPrio) && (R->Id < IdBootPrio + mVisCount) && (mVisCount > 1)) {
        // + moves this option up (earlier), - down; the cursor goes with it
        UINTN  K = R->Id - IdBootPrio;

        if ((Dir > 0) && (K > 0)) {
          SwapBoot (mVis[K], mVis[K - 1]);
          mSel[mPage]--;
        } else if ((Dir < 0) && (K + 1 < mVisCount)) {
          SwapBoot (mVis[K], mVis[K + 1]);
          mSel[mPage]++;
        }
      }

      break;
  }
}

STATIC
VOID
BootNow (
  UINTN  Index
  )
{
  if (CompareMem (&mCfg, &mSaved, sizeof (mCfg)) != 0) {
    Save ();
  }

  TextMode ();
  EfiBootManagerBoot (&mBoot[Index]);
  // back here: the option failed or its image returned
  Toast (L"%s: %r", mBoot[Index].Description, mBoot[Index].Status);
  mSelY = mTabX = -1;
}

/** Boot an option only after a "Boot now?" confirmation. **/
STATIC
VOID
AskBoot (
  UINTN  Index
  )
{
  mPendingBoot = Index;
  Ask (L"Boot now?", L"", IdBootNow);
  UnicodeSPrint (mDlg.Text, sizeof (mDlg.Text), L"%s  \x2192  %s", Tr (L"Start this boot option now?"), mBoot[Index].Description);
}

STATIC
VOID
OpenPopup (
  UINTN  RowIndex
  )
{
  CONST CHAR16  **Names;
  UINTN         Count, Cur, Index;
  INT32         Right;

  ChoiceList (mRows[RowIndex].Id, &Names, &Count, &Cur);
  if ((Count == 0) || (mRowHitY[RowIndex] < 0)) {
    return;
  }

  mPopup.Active = TRUE;
  mPopup.Id     = mRows[RowIndex].Id;
  mPopup.Sel    = Cur;
  mPopup.Count  = Count;
  mPopup.Ih     = 6 * G;
  mPopup.X      = mChoiceBox[RowIndex][0];
  mPopup.W      = mChoiceBox[RowIndex][1];
  Right = mPopup.X + mPopup.W;
  for (Index = 0; Index < Count; ++Index) {
    mPopup.W = MAX (mPopup.W, GfxTextWidth (FontBody, Tr (Names[Index])) + 5 * G);
  }

  mPopup.W = MIN (mPopup.W, Right - MARGIN);
  mPopup.X = Right - mPopup.W;
  mPopup.Y      = mRowHitY[RowIndex] + (ROW_H + CTRL_H) / 2 + G / 2;
  if (mPopup.Y + (INT32)Count * mPopup.Ih + 2 * G > (INT32)gH - BAR_H) {
    mPopup.Y = mRowHitY[RowIndex] + (ROW_H - CTRL_H) / 2 - G / 2 - (INT32)Count * mPopup.Ih - 2 * G;
  }
}

STATIC
VOID
Activate (
  ROW  *R
  )
{
  if (R->Kind == RowChoice) {
    OpenPopup ((UINTN)(R - mRows));
    return;
  }

  if (R->Kind == RowToggle) {
    Change (R, 1);
    return;
  }

  if (R->Kind != RowAction) {
    return;
  }

  if ((R->Id >= IdBootOption) && (R->Id < IdBootOption + MAX_BOOT) && (R->Id - IdBootOption < mBootCount)) {
    AskBoot (R->Id - IdBootOption);
    return;
  }

  switch (R->Id) {
    case IdShell:
      StartFvApp (&mShellGuid);
      break;
    case IdUiApp:
      StartFvApp (&mUiAppGuid);
      break;
    case IdAdvanced:
      mShowAdvanced = !mShowAdvanced;
      break;
    case IdPci:
      mShowPci = !mShowPci;
      break;
    case IdFanTest:
      {
        UINTN  Got = 0;

        if (EFI_ERROR (Ps4FanSetThreshold (PS4_FAN_THRESH_MIN)) ||
            EFI_ERROR (Ps4FanGetThreshold (&Got)) || (Got != PS4_FAN_THRESH_MIN))
        {
          Toast (L"Fan test failed: the system controller did not take the threshold");
          break;
        }

        mFanThresh   = Got;
        mFanTestLeft = 5;                   // 5 polls of 2 s
        Toast (L"Threshold %d °C accepted - the fan should speed up now", Got);
      }
      break;
    case IdRescan:
      EfiBootManagerConnectAll ();
      EfiBootManagerRefreshAllBootOption ();
      RefreshBoot ();
      HwScanDisks ();
      Toast (L"%d boot option(s), %d disk(s)", mBootCount, gHw.DiskCount);
      break;
    case IdSaveExit:
      Execute (IdSaveExit);
      break;
    case IdDiscardExit:
      if (CompareMem (&mCfg, &mSaved, sizeof (mCfg)) != 0) {
        Ask (L"Discard changes?", L"Leave setup and lose the changes you made?", IdDiscardExit);
      } else {
        Execute (IdDiscardExit);
      }

      break;
    case IdSaveReset:
      Ask (L"Save and reset?", L"Save the settings and restart the firmware?", IdSaveReset);
      break;
    case IdReset:
      Ask (L"Reset?", L"Restart the firmware now? Unsaved changes are lost.", IdReset);
      break;
    case IdPowerOff:
      Ask (L"Power off?", L"Switch the console off now? Unsaved changes are lost.", IdPowerOff);
      break;
    case IdDefaults:
      Ask (L"Load defaults?", L"Reset every setting to its default value?", IdDefaults);
      break;
    default:
      break;
  }
}

STATIC
VOID
Move (
  INTN  Dir
  )
{
  UINTN  S;

  S = mSel[mPage];
  for ( ; ;) {
    if ((Dir < 0) && (S == 0)) {
      return;
    }

    if ((Dir > 0) && (S + 1 >= mRowCount)) {
      return;
    }

    S = (Dir < 0) ? S - 1 : S + 1;
    if (mRows[S].Kind != RowHeader) {
      mSel[mPage] = S;
      return;
    }
  }
}

STATIC
VOID
SwitchPage (
  INTN  Dir
  )
{
  mPage = (PAGE)((mPage + PageCount + Dir) % PageCount);
  mSelY = -1;
  BuildRows ();
}

STATIC
VOID
Escape (
  VOID
  )
{
  if (CompareMem (&mCfg, &mSaved, sizeof (mCfg)) != 0) {
    Ask (L"Save before leaving?", L"You have unsaved changes. Save them before leaving? (No: discard)", IdSaveExit);
    mDlg.NoAction = IdDiscardExit;
  } else {
    // never leave on a bare Esc: keys hammered at power-on (to get here)
    // must not throw the user straight out again.  Default is "No"; Esc
    // again only closes the dialog.
    Ask (L"Leave Setup?", L"Leave Setup and continue booting?", IdDiscardExit);
    mDlg.Sel = 1;
  }
}

STATIC
VOID
DialogKey (
  EFI_INPUT_KEY  *K
  )
{
  if ((K->ScanCode == SCAN_LEFT) || (K->ScanCode == SCAN_RIGHT) || (K->UnicodeChar == CHAR_TAB)) {
    mDlg.Sel ^= 1;
  } else if ((K->UnicodeChar == L'y') || (K->UnicodeChar == L'Y')) {
    mDlg.Sel = 0;
    K->UnicodeChar = CHAR_CARRIAGE_RETURN;
  } else if ((K->UnicodeChar == L'n') || (K->UnicodeChar == L'N')) {
    mDlg.Sel = 1;
    K->UnicodeChar = CHAR_CARRIAGE_RETURN;
  }

  if (K->UnicodeChar == CHAR_CARRIAGE_RETURN) {
    mDlg.Active = FALSE;
    if (mDlg.Sel == 0) {
      Execute (mDlg.Action);
    } else if (mDlg.NoAction != IdNone) {
      Execute (mDlg.NoAction);       // "exit with unsaved changes" -> No = leave without saving
    }
  } else if (K->ScanCode == SCAN_ESC) {
    mDlg.Active = FALSE;
  }
}

STATIC
VOID
HandleKey (
  EFI_INPUT_KEY  *K
  )
{
  ROW  *R;

  if (mDlg.Active) {
    DialogKey (K);
    return;
  }

  if (mPopup.Active) {
    if ((K->ScanCode == SCAN_UP) && (mPopup.Sel > 0)) {
      mPopup.Sel--;
    } else if ((K->ScanCode == SCAN_DOWN) && (mPopup.Sel + 1 < mPopup.Count)) {
      mPopup.Sel++;
    } else if ((K->UnicodeChar == CHAR_CARRIAGE_RETURN) || (K->UnicodeChar == L' ')) {
      ChoiceSet (mPopup.Id, mPopup.Sel);
      mPopup.Active = FALSE;
    } else if ((K->ScanCode == SCAN_ESC) || (K->UnicodeChar == CHAR_BACKSPACE)) {
      mPopup.Active = FALSE;
    }

    return;
  }

  switch (K->ScanCode) {
    case SCAN_F7:
      mEz   = !mEz;
      mTabX = -1;
      return;
    case SCAN_F5:
    case SCAN_F9:
      Ask (L"Load defaults?", L"Reset every setting to its default value?", IdDefaults);
      return;
    case SCAN_F10:
      Ask (L"Save and exit?", L"Save the settings and continue booting?", IdSaveExit);
      return;
    case SCAN_ESC:
      Escape ();
      return;
    default:
      break;
  }

  if (mEz) {
    if ((K->ScanCode == SCAN_UP) && (mEzSel > 0)) {
      mEzSel--;
    } else if ((K->ScanCode == SCAN_DOWN) && (mEzSel < mEzBootCount)) {
      mEzSel++;
    } else if ((mEzSel == 0) && ((K->ScanCode == SCAN_LEFT) || (K->ScanCode == SCAN_RIGHT))) {
      mCfg.HvMode = (UINT8)((mCfg.HvMode + 3 + ((K->ScanCode == SCAN_LEFT) ? -1 : 1)) % 3);
    } else if ((K->UnicodeChar == CHAR_CARRIAGE_RETURN) || (K->UnicodeChar == L' ')) {
      if (mEzSel == 0) {
        mCfg.HvMode = (UINT8)((mCfg.HvMode + 1) % 3);
      } else if (mEzSel <= mEzBootCount) {
        AskBoot (mEzBootIdx[mEzSel - 1]);
      }
    } else if (K->UnicodeChar == CHAR_BACKSPACE) {
      Escape ();
    }

    return;
  }

  R = (mSel[mPage] < mRowCount) ? &mRows[mSel[mPage]] : NULL;
  switch (K->ScanCode) {
    case SCAN_UP:        Move (-1);
      return;
    case SCAN_DOWN:      Move (1);
      return;
    case SCAN_PAGE_UP:   { UINTN I; for (I = 0; I < 10; I++) { Move (-1); } }
      return;
    case SCAN_PAGE_DOWN: { UINTN I; for (I = 0; I < 10; I++) { Move (1); } }
      return;
    case SCAN_HOME:      mSel[mPage] = 0; BuildRows ();
      return;
    case SCAN_END:       mSel[mPage] = mRowCount ? mRowCount - 1 : 0;
      return;
    case SCAN_LEFT:      SwitchPage (-1);
      return;
    case SCAN_RIGHT:     SwitchPage (1);
      return;
    case SCAN_F5:                                         // usual BIOS keys: move up / down
    case SCAN_F6:
      if ((R != NULL) && (R->Kind == RowChoice)) {
        Change (R, (K->ScanCode == SCAN_F5) ? 1 : -1);
      }

      return;
    case SCAN_F9:        Ask (L"Load defaults?", L"Reset every setting to its default value?", IdDefaults);
      return;
    case SCAN_F10:       Ask (L"Save and exit?", L"Save the settings and continue booting?", IdSaveExit);
      return;
    case SCAN_ESC:       Escape ();
      return;
    default:
      break;
  }

  if (R == NULL) {
    return;
  }

  switch (K->UnicodeChar) {
    case CHAR_CARRIAGE_RETURN:
    case L' ':
      Activate (R);
      break;
    case L'+':
    case L'=':
      if ((R->Kind == RowChoice) || (R->Kind == RowToggle)) {
        Change (R, 1);
      }

      break;
    case L'-':
      if ((R->Kind == RowChoice) || (R->Kind == RowToggle)) {
        Change (R, -1);
      }

      break;
    case CHAR_TAB:
      SwitchPage (1);
      break;
    case CHAR_BACKSPACE:
      Escape ();
      break;
    default:
      break;
  }
}

//
// ---------------------------------------------------------------- mouse
//
STATIC
VOID
InitMouse (
  VOID
  )
{
  EFI_HANDLE  *Handles;
  UINTN       Count, Index;

  mMx = (INT32)gW / 2;
  mMy = (INT32)gH / 2;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimplePointerProtocolGuid, NULL, &Count, &Handles))) {
    return;
  }

  for (Index = 0; (Index < Count) && (mPtrCount < ARRAY_SIZE (mPtr)); Index++) {
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiSimplePointerProtocolGuid, (VOID **)&mPtr[mPtrCount]))) {
      mPtr[mPtrCount]->Reset (mPtr[mPtrCount], FALSE);
      mPtrCount++;
    }
  }

  FreePool (Handles);
}

STATIC
VOID
Click (
  BOOLEAN  Right
  )
{
  UINTN  Index;

  if (Right) {
    if (mDlg.Active) {
      mDlg.Active = FALSE;
    } else {
      Escape ();
    }

    return;
  }

  if (mDlg.Active) {
    EFI_INPUT_KEY  K;

    if ((mMy < mDlgBtnY) || (mMy >= mDlgBtnY + CTRL_H)) {
      return;
    }

    if ((mMx >= mDlgBtnX) && (mMx < mDlgBtnX + mDlgBtnW)) {
      mDlg.Sel = 0;
    } else if ((mMx >= mDlgBtnX + mDlgBtnW + G) && (mMx < mDlgBtnX + 2 * mDlgBtnW + G)) {
      mDlg.Sel = 1;
    } else {
      return;
    }

    K.ScanCode    = SCAN_NULL;
    K.UnicodeChar = CHAR_CARRIAGE_RETURN;
    DialogKey (&K);
    return;
  }

  // header language chip, bottom bar
  if ((mMy < HDR_H) && (mMx >= mLangX0) && (mMx < mLangX1)) {
    ChoiceSet (IdLang, (mCfg.Language == 1) ? 0 : 1);
    return;
  }

  if (mMy >= mBarY0) {
    if ((mMx >= mBarHitX[0][0]) && (mMx < mBarHitX[0][1])) {
      Ask (L"Load defaults?", L"Reset every setting to its default value?", IdDefaults);
    } else if ((mMx >= mBarHitX[1][0]) && (mMx < mBarHitX[1][1])) {
      Ask (L"Save and exit?", L"Save the settings and continue booting?", IdSaveExit);
    } else if ((mMx >= mBarHitX[2][0]) && (mMx < mBarHitX[2][1])) {
      mEz   = !mEz;
      mTabX = -1;
    }

    return;
  }

  if (mEz) {
    if ((mMy >= mEzHvY0) && (mMy < mEzHvY1) && (mMx >= mEzHvX0) && (mMx < mEzHvX1)) {
      mEzSel      = 0;
      mCfg.HvMode = (UINT8)((mCfg.HvMode + 3 + ((mMx < (mEzHvX0 + mEzHvX1) / 2) ? -1 : 1)) % 3);
      return;
    }

    for (Index = 0; Index < mEzBootCount; Index++) {
      if ((mMx >= mEzBootX0) && (mMx < mEzBootX1) && (mMy >= mEzBootY[Index]) && (mMy < mEzBootY[Index] + mEzBootH)) {
        if (mEzSel == Index + 1) {
          AskBoot (mEzBootIdx[Index]);
        } else {
          mEzSel = Index + 1;
        }

        return;
      }
    }

    return;
  }

  if (mPopup.Active) {
    if ((mMx >= mPopup.X) && (mMx < mPopup.X + mPopup.W) && (mMy >= mPopup.Y + G) &&
        (mMy < mPopup.Y + G + (INT32)mPopup.Count * mPopup.Ih))
    {
      ChoiceSet (mPopup.Id, (UINTN)((mMy - mPopup.Y - G) / mPopup.Ih));
    }

    mPopup.Active = FALSE;
    return;
  }

  if ((mMy >= mTabY0) && (mMy < mTabY1)) {
    for (Index = 0; Index < PageCount; Index++) {
      if ((mMx >= mTabHitX[Index][0]) && (mMx < mTabHitX[Index][1])) {
        mPage = (PAGE)Index;
        mSelY = -1;
        BuildRows ();
      }
    }

    return;
  }

  if ((mMx < mRowsX0) || (mMx >= mRowsX1)) {
    return;
  }

  for (Index = 0; Index < mRowCount; Index++) {
    if ((mRowHitY[Index] >= 0) && (mMy >= mRowHitY[Index]) && (mMy < mRowHitY[Index] + RowHeight (&mRows[Index])) &&
        (mRows[Index].Kind != RowHeader))
    {
      if ((mSel[mPage] == Index) || (mRows[Index].Kind == RowChoice) || (mRows[Index].Kind == RowToggle)) {
        mSel[mPage] = Index;
        Activate (&mRows[Index]);
      } else {
        mSel[mPage] = Index;
      }

      return;
    }
  }
}

/** Left button down on the fan graph: grab the nearest point. **/
STATIC
BOOLEAN
FanGraphPress (
  VOID
  )
{
  INTN   I, Best = -1;
  INT32  D, BestD = MAX_INT32;

  if (!mFgShown || mPopup.Active || mDlg.Active || (mMx < mFgX0) || (mMx >= mFgX1) || (mMy < mFgY0) || (mMy >= mFgY1)) {
    return FALSE;
  }

  for (I = 0; I < PS4_FAN_CURVE_POINTS; I++) {
    D = ABS (mMx - mFgPx[I]);
    if (D < BestD) {
      BestD = D;
      Best  = I;
    }
  }

  if ((Best >= 0) && (BestD <= 4 * G)) {
    UINTN  R;

    mFgDrag = Best;
    for (R = 0; R < mRowCount; R++) {             // the point's row follows
      if (mRows[R].Id == (UINTN)(IdFanPt0 + Best)) {
        mSel[mPage] = R;
      }
    }
  }

  return TRUE;                                    // a click on the graph is the graph's
}

/** Button held: the grabbed point follows the pointer (5 % steps). **/
STATIC
VOID
FanGraphDrag (
  VOID
  )
{
  INT32  L;

  if ((mFgDrag < 0) || (mFgGh <= 0)) {
    return;
  }

  L = (mFgGy + mFgGh - mMy) * 100 / mFgGh;
  L = MAX (0, MIN (100, (L + 2) / 5 * 5));
  mCfg.FanCurve[mFgDrag] = (UINT8)L;
}

STATIC
BOOLEAN
PollMouse (
  VOID
  )
{
  STATIC BOOLEAN            WasL, WasR;
  EFI_SIMPLE_POINTER_STATE  St;
  UINTN                     Index;
  BOOLEAN                   Changed, L, R;
  INT64                     Dx, Dy, Res, Acc;

  Changed = FALSE;
  for (Index = 0; Index < mPtrCount; Index++) {
    if (EFI_ERROR (mPtr[Index]->GetState (mPtr[Index], &St))) {
      continue;
    }

    mMouseSeen = TRUE;
    Res        = (mPtr[Index]->Mode->ResolutionX != 0) ? (INT64)mPtr[Index]->Mode->ResolutionX : 8;
    // counts -> pixels in 1/256 steps, with a little acceleration
    Dx  = St.RelativeMovementX;
    Dy  = St.RelativeMovementY;
    Acc = 256 + MIN (384, 16 * (ABS (Dx) + ABS (Dy)));
    mSubX += Dx * Acc * (INT64)gS * 8 / Res;
    mSubY += Dy * Acc * (INT64)gS * 8 / Res;
    mMx   += (INT32)(mSubX / 256);
    mMy   += (INT32)(mSubY / 256);
    mSubX %= 256;
    mSubY %= 256;
    mMx    = MAX (0, MIN ((INT32)gW - 1, mMx));
    mMy    = MAX (0, MIN ((INT32)gH - 1, mMy));
    if (St.RelativeMovementZ != 0) {
      Move ((St.RelativeMovementZ > 0) ? -1 : 1);
    }

    L = St.LeftButton;
    R = St.RightButton;
    if (L && !WasL) {
      if (!FanGraphPress ()) {
        Click (FALSE);
      }
    }

    if (L) {
      FanGraphDrag ();
    } else {
      mFgDrag = -1;
    }

    if (R && !WasR) {
      Click (TRUE);
    }

    WasL    = L;
    WasR    = R;
    Changed = TRUE;
  }

  return Changed;
}

//
// ---------------------------------------------------------------- main
//
EFI_STATUS
EFIAPI
Ps4SetupMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS     Status;
  EFI_EVENT      Timer, Events[2];
  EFI_INPUT_KEY  Key;
  UINTN          Which;
  UINT8          LastSec;
  EFI_TIME       T;
  BOOLEAN        Redraw;
  INT32          OldSel, OldTab;

  mImage = ImageHandle;
  Status = GfxInit ();
  if (EFI_ERROR (Status)) {
    // no frame buffer or no font: fall back to the stock front page
    DEBUG ((DEBUG_ERROR, "Ps4Setup: no graphics (%r), starting UiApp\n", Status));
    GfxFini ();
    StartFvApp (&mUiAppGuid);
    return EFI_SUCCESS;
  }

  gST->ConOut->EnableCursor (gST->ConOut, FALSE);
  HwCollect ();
  Ps4ConfigLoad (&mCfg);
  CopyMem (&mSaved, &mCfg, sizeof (mCfg));
  gJapanese = (mCfg.Language != 1);
  RefreshBoot ();
  InitMouse ();
  {
    EFI_INPUT_KEY  Drop;

    // keys pressed before Setup was on screen (Esc / F2 held at power-on) are not meant for it
    while (!EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Drop))) {
    }
  }

  gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, NULL, NULL, &Timer);
  gBS->SetTimer (Timer, TimerPeriodic, 33 * 10000);      // ~30 fps
  Events[0] = gST->ConIn->WaitForKey;
  Events[1] = Timer;
  LastSec   = 0xFF;
  Redraw    = TRUE;

  while (!mQuit) {
    if (Redraw) {
      OldSel = mSelY;
      OldTab = mTabX;
      Draw ();
      // keep drawing while something is still sliding
      Redraw = (mSelY != OldSel) || (mTabX != OldTab);
    }

    gBS->WaitForEvent (2, Events, &Which);
    mTick++;
    if (Which == 0) {
      while (!EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
        HandleKey (&Key);
      }

      Redraw = TRUE;
      continue;
    }

    if (PollMouse ()) {
      Redraw = TRUE;
    }

    // clock, pulse and toast expiry
    if (!EFI_ERROR (gRT->GetTime (&T, NULL)) && (T.Second != LastSec)) {
      LastSec = T.Second;
      SampleTemp ();
      if ((T.Second / 2) != mFanLastSec) {
        mFanLastSec = T.Second / 2;
        FanPoll ();
      }

      Redraw  = TRUE;
    }

    if (mCfg.Animations && ((mTick % 4) == 0)) {
      Redraw = TRUE;      // pulse at ~8 fps: cheap enough on Jaguar
    }

    if ((mToast[0] != 0) && (mTick == mToastUntil)) {
      Redraw = TRUE;
    }
  }

  gBS->CloseEvent (Timer);
  if (mBoot != NULL) {
    EfiBootManagerFreeLoadOptions (mBoot, mBootCount);
  }

  GfxFini ();
  TextMode ();
  return EFI_SUCCESS;
}

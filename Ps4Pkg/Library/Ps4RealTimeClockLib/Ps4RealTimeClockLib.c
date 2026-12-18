/** @file
  RealTimeClockLib for the PS4 Belize southbridge (CUH-2xxx).

  The RTC is a free-running seconds counter in the Aeolia/Belize PCIe glue
  function (00:14.4, BAR2 + 0x130, one byte per 32-bit register) counting
  from 2012-01-01 00:00:00 UTC.  Orbis keeps a correction in the ICC NVS
  (major 3, minor 1); on top of that we keep our own correction for
  SetTime() in a non-volatile variable.  Layout from the Linux PS4 driver
  drivers/ps4/sb-rtc.c.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PciCf8Lib.h>
#include <Library/Ps4IccLib.h>
#include <Library/Ps4SbLib.h>
#include <Library/RealTimeClockLib.h>
#include <Library/TimeBaseLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeLib.h>
#include <Guid/EventGroup.h>

#define RTC_GLUE_BAR2      PCI_CF8_LIB_ADDRESS (0, 0x14, 4, 0x18)
#define RTC_GLUE_BAR4      PCI_CF8_LIB_ADDRESS (0, 0x14, 4, 0x20)
#define RTC_REG_OFFSET     0x130
#define RTC_BAIKAL_OFFSET  0x50D0
#define RTC_EPOCH          1325376000ULL    // 2012-01-01 00:00:00 UTC
#define RTC_VALID_AFTER    1577836800ULL    // 2020-01-01: sanity floor
#define RTC_NVS_REPLY_SIZE 0x302
#define RTC_NVS_KEY_A      (2 + 0x6c)
#define RTC_NVS_KEY_B      (2 + 0x1a8)

STATIC CONST CHAR16  mOffsetVariableName[]   = L"Ps4RtcOffset";
STATIC CONST CHAR16  mTimeZoneVariableName[] = L"RtcTimeZone";
STATIC CONST CHAR16  mDaylightVariableName[] = L"RtcDaylight";

STATIC UINTN      mRtcBase;        // MMIO page base (converted at SetVirtualAddressMap)
STATIC UINTN      mRtcRegs;        // mRtcBase + page offset
STATIC BOOLEAN    mRtcWordMode;    // TRUE on Baikal (32-bit reg at BAR4 + 0x50D0)
STATIC INT64      mNvsOffset;      // Orbis correction (seconds)
STATIC EFI_EVENT  mVirtualAddrChangeEvent;

//
// GetTime is a TSC software clock (as PSWloader's Ps5RtcRuntimeDxe): the
// Belize counter and the variables are read once at init / SetTime.
// Windows Boot Manager calls GetTime early, at TPL_HIGH_LEVEL, and expects
// it to advance below one second; reading variables there (they raise TPL
// internally -> ASSERT) or polling MMIO with delays must not happen.
//
STATIC INT64   mBaseSec;           // UTC seconds at mBaseTsc
STATIC UINT64  mBaseTsc;
STATIC UINT64  mTscHz;
STATIC INT16   mTimeZone = EFI_UNSPECIFIED_TIMEZONE;
STATIC UINT8   mDaylight;

STATIC
UINT32
RtcReadRaw (
  VOID
  )
{
  UINT32  Value;
  UINTN   I;

  if (mRtcWordMode) {
    return MmioRead32 (mRtcRegs);
  }

  Value = 0;
  for (I = 0; I < 4; I++) {
    Value |= (MmioRead32 (mRtcRegs + I * 4) & 0xFF) << (I * 8);
  }

  return Value;
}

/** Read until two consecutive samples agree (the byte registers tear). **/
STATIC
EFI_STATUS
RtcReadTicks (
  OUT UINT32  *Ticks
  )
{
  UINT32  Previous;
  UINT32  Current;
  UINTN   Retry;

  if (mRtcRegs == 0) {
    return EFI_DEVICE_ERROR;
  }

  Previous = RtcReadRaw ();
  for (Retry = 0; Retry < 21; Retry++) {
    MicroSecondDelay (100);
    Current = RtcReadRaw ();
    if (Current == Previous) {
      *Ticks = Current;
      return EFI_SUCCESS;
    }

    Previous = Current;
  }

  return EFI_DEVICE_ERROR;
}

STATIC
INT64
UserOffset (
  VOID
  )
{
  INT64       Offset;
  UINTN       Size;
  EFI_STATUS  Status;

  Size   = sizeof (Offset);
  Status = EfiGetVariable ((CHAR16 *)mOffsetVariableName, &gEfiCallerIdGuid, NULL, &Size, &Offset);
  return EFI_ERROR (Status) ? 0 : Offset;
}

STATIC
VOID
GetTzDst (
  OUT EFI_TIME  *Time
  )
{
  INT16  TimeZone;
  UINT8  Daylight;
  UINTN  Size;

  Size = sizeof (TimeZone);
  if (EFI_ERROR (EfiGetVariable ((CHAR16 *)mTimeZoneVariableName, &gEfiCallerIdGuid, NULL, &Size, &TimeZone))) {
    TimeZone = EFI_UNSPECIFIED_TIMEZONE;
  }

  Size = sizeof (Daylight);
  if (EFI_ERROR (EfiGetVariable ((CHAR16 *)mDaylightVariableName, &gEfiCallerIdGuid, NULL, &Size, &Daylight))) {
    Daylight = 0;
  }

  Time->TimeZone = TimeZone;
  Time->Daylight = Daylight;
}

EFI_STATUS
EFIAPI
LibGetTime (
  OUT EFI_TIME               *Time,
  OUT EFI_TIME_CAPABILITIES  *Capabilities
  )
{
  UINT64  Delta;
  UINT64  Rem;
  UINT64  Seconds;

  if (Time == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Delta   = AsmReadTsc () - mBaseTsc;
  Seconds = (UINT64)(mBaseSec + (INT64)DivU64x64Remainder (Delta, mTscHz, &Rem));

  Time->TimeZone = mTimeZone;
  Time->Daylight = mDaylight;
  if (mTimeZone != EFI_UNSPECIFIED_TIMEZONE) {
    // EFI_TIME is local time; TimeZone = minutes *behind* local -> UTC
    Seconds = (UINT64)((INT64)Seconds + (INT64)mTimeZone * 60);
  }

  if ((mDaylight & EFI_TIME_IN_DAYLIGHT) != 0) {
    Seconds += 3600;
  }

  EpochToEfiTime ((UINTN)Seconds, Time);
  Time->Nanosecond = (UINT32)DivU64x64Remainder (MultU64x32 (Rem, 1000000), mTscHz / 1000, NULL);
  Time->TimeZone   = mTimeZone;
  Time->Daylight   = mDaylight;

  if (Capabilities != NULL) {
    Capabilities->Resolution = 1000000000;
    Capabilities->Accuracy   = 50000000;      // 50 ppm
    Capabilities->SetsToZero = FALSE;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
LibSetTime (
  IN EFI_TIME  *Time
  )
{
  UINT32      Ticks;
  INT64       Seconds;
  INT64       Offset;
  EFI_STATUS  Status;

  if (!IsTimeValid (Time)) {
    return EFI_INVALID_PARAMETER;
  }

  Status = RtcReadTicks (&Ticks);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Seconds = (INT64)EfiTimeToEpoch (Time);
  if (Time->TimeZone != EFI_UNSPECIFIED_TIMEZONE) {
    Seconds -= (INT64)Time->TimeZone * 60;
  }

  if ((Time->Daylight & EFI_TIME_IN_DAYLIGHT) != 0) {
    Seconds -= 3600;
  }

  Offset    = Seconds - (INT64)(RTC_EPOCH + Ticks) - mNvsOffset;
  mBaseSec  = Seconds;
  mBaseTsc  = AsmReadTsc ();
  mTimeZone = Time->TimeZone;
  mDaylight = Time->Daylight;
  Status = EfiSetVariable (
             (CHAR16 *)mOffsetVariableName,
             &gEfiCallerIdGuid,
             EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
             sizeof (Offset),
             &Offset
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  EfiSetVariable (
    (CHAR16 *)mTimeZoneVariableName,
    &gEfiCallerIdGuid,
    EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
    sizeof (Time->TimeZone),
    &Time->TimeZone
    );
  EfiSetVariable (
    (CHAR16 *)mDaylightVariableName,
    &gEfiCallerIdGuid,
    EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
    sizeof (Time->Daylight),
    &Time->Daylight
    );
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
LibGetWakeupTime (
  OUT BOOLEAN   *Enabled,
  OUT BOOLEAN   *Pending,
  OUT EFI_TIME  *Time
  )
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
LibSetWakeupTime (
  IN  BOOLEAN   Enabled,
  OUT EFI_TIME  *Time
  )
{
  return EFI_UNSUPPORTED;
}

STATIC
VOID
EFIAPI
VirtualAddressChange (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINTN  PageOff;

  PageOff = mRtcRegs - mRtcBase;
  EfiConvertPointer (0, (VOID **)&mRtcBase);
  mRtcRegs = mRtcBase + PageOff;
}

STATIC
VOID
LoadNvsOffset (
  VOID
  )
{
  STATIC CONST UINT8  Request[] = { 0x00, 0x04, 0x00, 0x10, 0x00, 0x03 };
  UINT8               *Reply;
  UINTN               Len;
  INT64               A;
  INT64               B;
  EFI_STATUS          Status;

  Reply = AllocateZeroPool (RTC_NVS_REPLY_SIZE);
  if (Reply == NULL) {
    return;
  }

  Len    = 0;
  Status = Ps4IccInit ();
  if (!EFI_ERROR (Status)) {
    Status = Ps4IccCommand (3, 1, Request, sizeof (Request), Reply, RTC_NVS_REPLY_SIZE, &Len);
  }

  if (!EFI_ERROR (Status) && (Len >= RTC_NVS_KEY_B + 8)) {
    A          = (INT64)ReadUnaligned64 ((UINT64 *)(Reply + RTC_NVS_KEY_A));
    B          = (INT64)ReadUnaligned64 ((UINT64 *)(Reply + RTC_NVS_KEY_B));
    mNvsOffset = ((A == MAX_INT64) ? 0 : A) + ((B == MAX_INT64) ? 0 : B);
  }

  DEBUG ((DEBUG_INFO, "PS4 RTC: ICC NVS %r len %d offset %ld\n", Status, Len, mNvsOffset));
  FreePool (Reply);
}

EFI_STATUS
EFIAPI
LibRtcInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  UINT32                           Bar;
  UINTN                            Phys;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR  Desc;
  EFI_STATUS                       Status;
  UINT32                           Ticks;

  mRtcWordMode = Ps4SbIsBaikal ();
  Bar          = PciCf8Read32 (mRtcWordMode ? RTC_GLUE_BAR4 : RTC_GLUE_BAR2) & ~0xFu;
  if ((Bar == 0) || (Bar == 0xFFFFFFF0u)) {
    DEBUG ((DEBUG_ERROR, "PS4 RTC: glue %a not assigned\n", mRtcWordMode ? "BAR4" : "BAR2"));
    return EFI_DEVICE_ERROR;
  }

  Phys     = (UINTN)Bar + (mRtcWordMode ? RTC_BAIKAL_OFFSET : RTC_REG_OFFSET);
  mRtcBase = Phys & ~(UINTN)EFI_PAGE_MASK;
  mRtcRegs = Phys;

  // make the register page part of the OS runtime map
  Status = gDS->GetMemorySpaceDescriptor (mRtcBase, &Desc);
  if (!EFI_ERROR (Status) && (Desc.GcdMemoryType == EfiGcdMemoryTypeNonExistent)) {
    Status = gDS->AddMemorySpace (EfiGcdMemoryTypeMemoryMappedIo, mRtcBase, EFI_PAGE_SIZE, EFI_MEMORY_UC | EFI_MEMORY_RUNTIME);
    Status = gDS->GetMemorySpaceDescriptor (mRtcBase, &Desc);
  }

  if (!EFI_ERROR (Status)) {
    Status = gDS->SetMemorySpaceAttributes (mRtcBase, EFI_PAGE_SIZE, Desc.Attributes | EFI_MEMORY_RUNTIME);
  }

  DEBUG ((DEBUG_INFO, "PS4 RTC: regs %lx (runtime map %r)\n", (UINT64)Phys, Status));

  LoadNvsOffset ();
  {
    UINT64     Start, End;
    EFI_TIME   Tz;

    mTscHz = GetPerformanceCounterProperties (&Start, &End);
    GetTzDst (&Tz);
    mTimeZone = Tz.TimeZone;
    mDaylight = Tz.Daylight;
    if (!EFI_ERROR (RtcReadTicks (&Ticks))) {
      mBaseSec = (INT64)(RTC_EPOCH + Ticks) + mNvsOffset + UserOffset ();
    } else {
      mBaseSec = (INT64)RTC_VALID_AFTER;
    }

    mBaseTsc = AsmReadTsc ();
    DEBUG ((DEBUG_INFO, "PS4 RTC: software clock epoch %ld, tsc %ld Hz\n", mBaseSec, mTscHz));
  }

  return gBS->CreateEventEx (
                EVT_NOTIFY_SIGNAL,
                TPL_NOTIFY,
                VirtualAddressChange,
                NULL,
                &gEfiEventVirtualAddressChangeGuid,
                &mVirtualAddrChangeEvent
                );
}

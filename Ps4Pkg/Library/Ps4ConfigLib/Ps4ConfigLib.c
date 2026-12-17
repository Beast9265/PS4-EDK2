/** @file
  PS4 platform settings.  Kept in data/4edk2/img/ps4setup.nv on the PS4's user partition (42EDK II creates it,
  Ps4ImgDiskDxe maps it), so that installing an OS - which recreates its EFI system partition - or changing the
  disk image loses nothing.  No FAT volume (USB, ESP) is read or written;
  a volatile variable carries them within a boot.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/FileInfo.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/Ps4ConfigLib.h>
#include <Library/HobLib.h>
#include <Guid/Ps4WarmReset.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/BlockIo.h>
#include <Protocol/Ps4ImgDisk.h>

STATIC EFI_GUID  mConfigGuid = PS4_CONFIG_VARIABLE_GUID;

#define CFG_MAX  8192

//
// ps4setup.nv: two slots, each a header sector and the settings text; the newer valid one wins, so a write cut
// short leaves the older one.
//
#define NV_NAME     "ps4setup.nv"
#define NV_MAGIC    SIGNATURE_64 ('P', 'S', '4', 'S', 'E', 'T', 'U', 'P')
#define NV_SLOT     32                       // sectors: 1 header + up to CFG_MAX of text
#define NV_SECTORS  (2 * NV_SLOT)

typedef struct {
  UINT64    Magic;
  UINT32    Version;
  UINT32    Length;           ///< bytes of text after the header sector
  UINT64    Seq;
  UINT32    TextCrc;
  UINT32    HdrCrc;           ///< of this header with HdrCrc = 0
} NV_HDR;

STATIC
UINT32
NvHdrCrc (
  IN NV_HDR  *H
  )
{
  NV_HDR  C;

  CopyMem (&C, H, sizeof (C));
  C.HdrCrc = 0;
  return CalculateCrc32 (&C, sizeof (C));
}

/** The Block I/O of ps4setup.nv, or NULL (no 42EDK II file, or not writable). **/
STATIC
EFI_BLOCK_IO_PROTOCOL *
NvBlockIo (
  VOID
  )
{
  EFI_GUID               ImgGuid = PS4_IMG_DISK_PROTOCOL_GUID;
  EFI_GUID               BioGuid = PS4_IMG_PRIVATE_BLOCK_IO_GUID;
  EFI_HANDLE             *Handles;
  UINTN                  Count, Index;
  PS4_IMG_DISK_PROTOCOL  *Img;
  EFI_BLOCK_IO_PROTOCOL  *Bio;

  Bio = NULL;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &ImgGuid, NULL, &Count, &Handles))) {
    return NULL;
  }

  for (Index = 0; Index < Count; Index++) {
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &ImgGuid, (VOID **)&Img)) &&
        (AsciiStrCmp (Img->Name, NV_NAME) == 0) && Img->Writable && (Img->Sectors >= NV_SECTORS) &&
        !EFI_ERROR (gBS->HandleProtocol (Handles[Index], &BioGuid, (VOID **)&Bio)) &&
        (Bio->Media->BlockSize == 512))
    {
      break;
    }

    Bio = NULL;
  }

  FreePool (Handles);
  return Bio;
}

/** The newest valid slot: its text into Buf (NUL-terminated), its slot and sequence.  FALSE if none. **/
STATIC
BOOLEAN
NvRead (
  IN  EFI_BLOCK_IO_PROTOCOL  *Bio,
  OUT CHAR8                  *Buf,
  OUT UINTN                  *Slot,
  OUT UINT64                 *Seq
  )
{
  UINT8    *Tmp;
  NV_HDR   *H;
  UINTN    S;
  BOOLEAN  Found;

  Found = FALSE;
  Tmp   = AllocatePool (NV_SLOT * 512);
  if (Tmp == NULL) {
    return FALSE;
  }

  for (S = 0; S < 2; S++) {
    H = (NV_HDR *)Tmp;
    if (!EFI_ERROR (Bio->ReadBlocks (Bio, Bio->Media->MediaId, S * NV_SLOT, NV_SLOT * 512, Tmp)) &&
        (H->Magic == NV_MAGIC) && (H->Version == 1) && (H->Length < CFG_MAX) &&
        (H->HdrCrc == NvHdrCrc (H)) && (H->TextCrc == CalculateCrc32 (Tmp + 512, H->Length)) &&
        (!Found || (H->Seq > *Seq)))
    {
      CopyMem (Buf, Tmp + 512, H->Length);
      Buf[H->Length] = 0;
      *Slot          = S;
      *Seq           = H->Seq;
      Found          = TRUE;
    }
  }

  FreePool (Tmp);
  return Found;
}

/** Writes Text into the slot that is not the newest, as the newest. **/
STATIC
EFI_STATUS
NvWrite (
  IN EFI_BLOCK_IO_PROTOCOL  *Bio,
  IN CONST CHAR8            *Text,
  IN UINTN                  Len
  )
{
  CHAR8       *Old;
  UINT8       *Tmp;
  NV_HDR      *H;
  UINTN       Slot;
  UINT64      Seq;
  EFI_STATUS  Status;

  if (Len >= CFG_MAX) {
    return EFI_BAD_BUFFER_SIZE;
  }

  Old = AllocatePool (CFG_MAX);
  Tmp = AllocateZeroPool (NV_SLOT * 512);
  if ((Old == NULL) || (Tmp == NULL)) {
    Status = EFI_OUT_OF_RESOURCES;
    goto Done;
  }

  Slot = 1;
  Seq  = 0;
  if (NvRead (Bio, Old, &Slot, &Seq)) {
    Slot ^= 1;                       // over the older one
    Seq++;
  } else {
    Slot = 0;
    Seq  = 1;
  }

  H          = (NV_HDR *)Tmp;
  H->Magic   = NV_MAGIC;
  H->Version = 1;
  H->Length  = (UINT32)Len;
  H->Seq     = Seq;
  CopyMem (Tmp + 512, Text, Len);
  H->TextCrc = CalculateCrc32 (Tmp + 512, Len);
  H->HdrCrc  = NvHdrCrc (H);
  Status     = Bio->WriteBlocks (Bio, Bio->Media->MediaId, Slot * NV_SLOT, NV_SLOT * 512, Tmp);
  if (!EFI_ERROR (Status)) {
    Status = Bio->FlushBlocks (Bio);
  }

Done:
  if (Old != NULL) {
    FreePool (Old);
  }

  if (Tmp != NULL) {
    FreePool (Tmp);
  }

  return Status;
}

STATIC CONST CHAR8  *mHvNames[]     = { "off", "windows", "all" };
STATIC CONST CHAR8  *mAccentNames[] = { "blue", "teal", "purple", "green", "orange" };
STATIC CONST CHAR8  *mFanNames[]    = { "auto", "fixed", "curve" };

VOID
EFIAPI
Ps4ConfigDefaults (
  OUT PS4_CONFIG  *Config
  )
{
  ZeroMem (Config, sizeof (*Config));
  Config->Version    = PS4_CONFIG_VERSION;
  Config->HvMode     = Ps4HvWindows;
  Config->Language   = 1;             // English until ui.lang overrides it
  Config->Accent     = Ps4AccentBlue;
  Config->Animations = TRUE;
  Config->HvStats     = FALSE;        // hv.stats=on to measure (an rdtsc and a table update on every exit)
  Config->HvUartAsync = TRUE;
  Config->HvIoCore    = FALSE;        // until proven on the console
  Config->HvCfgLog    = FALSE;        // bring-up only: on the UART path of every such exit
  Config->HvDiskNmi   = FALSE;        // issue #31, until proven on the console
  Config->HvRtc       = TRUE;         // tools with their own port driver wait on the RTC
  Config->FanMode      = Ps4FanAuto;
  Config->FanThreshold = 75;          // the system controller's default
  Config->FanCurve[0]  = 0;           // 50 C
  Config->FanCurve[1]  = 15;          // 60 C
  Config->FanCurve[2]  = 40;          // 70 C
  Config->FanCurve[3]  = 70;          // 75 C
  Config->FanCurve[4]  = 100;         // 80 C
}

STATIC
UINT8
ParseNum (
  IN CONST CHAR8  **V,
  IN UINT8        Min,
  IN UINT8        Max,
  IN UINT8        Default
  )
{
  UINTN  N = 0, Digits = 0;

  while ((**V == ' ') || (**V == ',')) {
    (*V)++;
  }

  while ((**V >= '0') && (**V <= '9') && (Digits < 4)) {
    N = N * 10 + (**V - '0');
    (*V)++;
    Digits++;
  }

  if ((Digits == 0) || (N < Min) || (N > Max)) {
    return Default;
  }

  return (UINT8)N;
}

STATIC
BOOLEAN
ParseBool (
  IN CONST CHAR8  *V
  )
{
  return (AsciiStrnCmp (V, "on", 2) == 0) || (AsciiStrnCmp (V, "1", 1) == 0) ||
         (AsciiStrnCmp (V, "yes", 3) == 0) || (AsciiStrnCmp (V, "true", 4) == 0);
}

STATIC
UINT8
ParseName (
  IN CONST CHAR8  *V,
  IN CONST CHAR8  **Names,
  IN UINTN        Count,
  IN UINT8        Default
  )
{
  UINTN  Index;

  for (Index = 0; Index < Count; Index++) {
    if (AsciiStrnCmp (V, Names[Index], AsciiStrLen (Names[Index])) == 0) {
      return (UINT8)Index;
    }
  }

  return Default;
}

STATIC
VOID
ParseConfig (
  IN OUT CHAR8       *Text,
  IN OUT PS4_CONFIG  *Config
  )
{
  CHAR8  *Line, *Next, *Eq, *Key, *Val;

  for (Line = Text; Line != NULL && *Line != 0; Line = Next) {
    Next = Line;
    while ((*Next != 0) && (*Next != '\n')) {
      Next++;
    }

    if (*Next == '\n') {
      *Next++ = 0;
    } else {
      Next = NULL;
    }

    while ((*Line == ' ') || (*Line == '\t')) {
      Line++;
    }

    if ((*Line == '#') || (*Line == 0)) {
      continue;
    }

    Eq = Line;
    while ((*Eq != 0) && (*Eq != '=')) {
      Eq++;
    }

    if (*Eq != '=') {
      continue;
    }

    *Eq = 0;
    Key = Line;
    Val = Eq + 1;
    while ((*Val == ' ') || (*Val == '\t')) {
      Val++;
    }

    for (Eq = Eq - 1; (Eq >= Key) && ((*Eq == ' ') || (*Eq == '\t')); Eq--) {
      *Eq = 0;
    }

    if (AsciiStrCmp (Key, "hv") == 0) {
      Config->HvMode = ParseName (Val, mHvNames, ARRAY_SIZE (mHvNames), Ps4HvWindows);
    } else if (AsciiStrCmp (Key, "hv.noclass") == 0) {
      Config->HvNoClass = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "hv.noghost") == 0) {
      Config->HvNoGhost = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "hv.mcfg") == 0) {
      Config->HvKeepMcfg = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "hv.onecpu") == 0) {
      Config->HvOneCpu = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "hv.stats") == 0) {
      Config->HvStats = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "hv.uartasync") == 0) {
      Config->HvUartAsync = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "hv.iocore") == 0) {
      Config->HvIoCore = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "hv.disknmi") == 0) {
      Config->HvDiskNmi = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "hv.cfglog") == 0) {
      Config->HvCfgLog = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "hv.rtc") == 0) {
      Config->HvRtc = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "sec.secureboot") == 0) {
      Config->SecureBoot = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "sec.tpm") == 0) {
      Config->Tpm = ParseBool (Val);
    } else if ((AsciiStrCmp (Key, "oc.cpu") == 0) || (AsciiStrCmp (Key, "oc.gpu") == 0)) {
      // decimal MHz; "off" or anything out of range = stock clock
      UINTN  N = 0;

      while ((*Val >= '0') && (*Val <= '9') && (N < 100000)) {
        N = N * 10 + (UINTN)(*Val++ - '0');
      }

      if (Key[3] == 'c') {
        Config->OcCpuMhz = ((N >= PS4_OC_CPU_MIN) && (N <= PS4_OC_CPU_MAX) && (N % 100 == 0)) ? (UINT16)N : 0;
      } else {
        Config->OcGpuMhz = ((N > 800) && (N <= 1000)) ? (UINT16)N : 0;
      }
    } else if (AsciiStrCmp (Key, "oc.cpu.vid") == 0) {
      CONST CHAR8  *P = Val;
      Config->OcCpuVid = ParseNum (&P, 0, PS4_OC_VID_STEPS_MAX, 0);
    } else if (AsciiStrCmp (Key, "oc.gpu.vid") == 0) {
      CONST CHAR8  *P = Val;
      Config->OcGpuVid = ParseNum (&P, 0, PS4_OC_VID_STEPS_MAX, 0);
    } else if (AsciiStrCmp (Key, "ui.accent") == 0) {
      Config->Accent = ParseName (Val, mAccentNames, ARRAY_SIZE (mAccentNames), Ps4AccentBlue);
    } else if (AsciiStrCmp (Key, "ui.animations") == 0) {
      Config->Animations = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "ui.lang") == 0) {
      Config->Language = (AsciiStrnCmp (Val, "ja", 2) == 0) ? 0 : 1;
    } else if (AsciiStrCmp (Key, "ui.hex") == 0) {
      Config->ShowHex = ParseBool (Val);
    } else if (AsciiStrCmp (Key, "boot.order") == 0) {
      // descriptions separated by '|'
      CONST CHAR8  *P = Val;
      UINTN        N, L;

      ZeroMem (Config->BootOrder, sizeof (Config->BootOrder));
      for (N = 0; (N < PS4_BOOT_ORDER_MAX) && (*P != 0) && (*P != '\r'); N++) {
        for (L = 0; (P[L] != 0) && (P[L] != '|') && (P[L] != '\r'); L++) {
        }

        CopyMem (Config->BootOrder[N], P, MIN (L, PS4_BOOT_DESC_LEN - 1));
        P += L;
        if (*P == '|') {
          P++;
        }
      }
    } else if (AsciiStrCmp (Key, "gpu.vram") == 0) {
      // decimal MiB; "auto" or anything that is not an offered size = automatic
      UINTN  N = 0;

      while ((*Val >= '0') && (*Val <= '9') && (N < 10000)) {
        N = N * 10 + (UINTN)(*Val++ - '0');
      }

      Config->GpuMemMb = ((N == 256) || (N == 512) || (N == 1024) || (N == 2048)) ? (UINT16)N : 0;
    } else if (AsciiStrCmp (Key, "fan") == 0) {
      Config->FanMode = ParseName (Val, mFanNames, ARRAY_SIZE (mFanNames), Ps4FanAuto);
    } else if (AsciiStrCmp (Key, "fan.threshold") == 0) {
      CONST CHAR8  *P = Val;
      Config->FanThreshold = ParseNum (&P, 45, 85, 75);
    } else if (AsciiStrCmp (Key, "fan.curve") == 0) {
      CONST CHAR8  *P = Val;
      UINTN        I;
      for (I = 0; I < PS4_FAN_CURVE_POINTS; I++) {
        Config->FanCurve[I] = ParseNum (&P, 0, 100, Config->FanCurve[I]);
      }
    }
  }
}

STATIC
UINTN
FormatConfig (
  IN  CONST PS4_CONFIG  *C,
  OUT CHAR8             *Buf,
  IN  UINTN             Size
  )
{
  UINTN  Len, N;

  Len = AsciiSPrint (
           Buf,
           Size,
           "# PS4 UEFI settings (Ps4SetupApp). key=value, '#' starts a comment.\n"
           "# hv: off | windows | all\n"
           "hv=%a\n"
           "hv.noclass=%a\n"
           "hv.noghost=%a\n"
           "hv.mcfg=%a\n"
           "hv.onecpu=%a\n"
           "# hv.stats: exit / NVMe statistics on the UART every minute\n"
           "hv.stats=%a\n"
           "# hv.cfglog: log the OS's config writes to 00:14.x (Aeolia) on the UART\n"
           "hv.cfglog=%a\n"
           "# hv.uartasync: hypervisor UART output buffered (off: synchronous, as before)\n"
           "hv.uartasync=%a\n"
           "# hv.iocore: CPU 7 is kept from the OS and runs the virtual NVMe disk\n"
           "hv.iocore=%a\n"
           "# hv.disknmi: the disk's own interrupt runs the virtual NVMe disk, all 8 CPUs stay with the OS\n"
           "hv.disknmi=%a\n"
           "# hv.rtc: a legacy RTC (ports 0x70-0x73) for programs that read one; the PS4 has none\n"
           "hv.rtc=%a\n"
           "# ui.accent: blue | teal | purple | green | orange\n"
           "ui.accent=%a\n"
           "ui.animations=%a\n"
           "ui.hex=%a\n"
           "# ui.lang: ja | en\n"
           "ui.lang=%a\n"
           "# fan: auto | fixed | curve\n"
           "fan=%a\n"
           "# fan.threshold: fixed mode, 45..85 C (system controller default 75)\n"
           "fan.threshold=%d\n"
           "# fan.curve: fan level 0..100 at 50,60,70,75,80 C\n"
           "fan.curve=%d,%d,%d,%d,%d\n",
           mHvNames[C->HvMode < ARRAY_SIZE (mHvNames) ? C->HvMode : 1],
           C->HvNoClass ? "on" : "off",
           C->HvNoGhost ? "on" : "off",
           C->HvKeepMcfg ? "on" : "off",
           C->HvOneCpu ? "on" : "off",
           C->HvStats ? "on" : "off",
           C->HvCfgLog ? "on" : "off",
           C->HvUartAsync ? "on" : "off",
           C->HvIoCore ? "on" : "off",
           C->HvDiskNmi ? "on" : "off",
           C->HvRtc ? "on" : "off",
           mAccentNames[C->Accent < ARRAY_SIZE (mAccentNames) ? C->Accent : 0],
           C->Animations ? "on" : "off",
           C->ShowHex ? "on" : "off",
           (C->Language == 1) ? "en" : "ja",
           mFanNames[C->FanMode < ARRAY_SIZE (mFanNames) ? C->FanMode : 0],
           C->FanThreshold,
           C->FanCurve[0], C->FanCurve[1], C->FanCurve[2], C->FanCurve[3], C->FanCurve[4]
           );

  // boot.order=desc|desc|...
  Len += AsciiSPrint (Buf + Len, Size - Len, "# boot.order: boot priority by description, '|' between\nboot.order=");
  for (N = 0; (N < PS4_BOOT_ORDER_MAX) && (C->BootOrder[N][0] != 0); N++) {
    Len += AsciiSPrint (Buf + Len, Size - Len, "%a%a", (N != 0) ? "|" : "", C->BootOrder[N]);
  }

  Len += AsciiSPrint (Buf + Len, Size - Len, "\n");
  Len += AsciiSPrint (
           Buf + Len,
           Size - Len,
           "# gpu.vram: memory reserved for the GPU in MiB: auto | 256 | 512 | 1024 | 2048.\n"
           "# It is the minimum; the GPU driver adds system memory on demand (shared memory).\n"
           );
  if (C->GpuMemMb == 0) {
    Len += AsciiSPrint (Buf + Len, Size - Len, "gpu.vram=auto\n");
  } else {
    Len += AsciiSPrint (Buf + Len, Size - Len, "gpu.vram=%d\n", C->GpuMemMb);
  }

  Len += AsciiSPrint (
           Buf + Len,
           Size - Len,
           "# sec.secureboot: UEFI Secure Boot with the keys built into the firmware (re-enrolled at every boot)\n"
           "sec.secureboot=%a\n"
           "# sec.tpm: firmware TPM 2.0 (hypervisor)\n"
           "sec.tpm=%a\n",
           C->SecureBoot ? "on" : "off",
           C->Tpm ? "on" : "off"
           );

  Len += AsciiSPrint (
           Buf + Len,
           Size - Len,
           "# oc.cpu: forced CPU clock in MHz, off | 1700..2100 (COFVID, the P-state table is left alone)\n"
           "# oc.gpu: forced GPU SCLK in MHz, off | 853 | 914 | 984 (SCLK divider)\n"
           "# oc.*.vid: extra voltage in 12.5 mV steps, 0..4\n"
           );
  if (C->OcCpuMhz == 0) {
    Len += AsciiSPrint (Buf + Len, Size - Len, "oc.cpu=off\n");
  } else {
    Len += AsciiSPrint (Buf + Len, Size - Len, "oc.cpu=%d\n", C->OcCpuMhz);
  }

  if (C->OcGpuMhz == 0) {
    Len += AsciiSPrint (Buf + Len, Size - Len, "oc.gpu=off\n");
  } else {
    Len += AsciiSPrint (Buf + Len, Size - Len, "oc.gpu=%d\n", C->OcGpuMhz);
  }

  Len += AsciiSPrint (Buf + Len, Size - Len, "oc.cpu.vid=%d\noc.gpu.vid=%d\n", C->OcCpuVid, C->OcGpuVid);

  return Len;
}

BOOLEAN
EFIAPI
Ps4ConfigLoad (
  OUT PS4_CONFIG  *Config
  )
{
  UINTN                            Size;
  CHAR8                            *Buf;
  EFI_BLOCK_IO_PROTOCOL            *Bio;
  UINTN                            Slot;
  UINT64                           Seq;

  Size = sizeof (*Config);
  if (!EFI_ERROR (gRT->GetVariable (PS4_CONFIG_VARIABLE_NAME, &mConfigGuid, NULL, &Size, Config)) &&
      (Size == sizeof (*Config)) && (Config->Version == PS4_CONFIG_VERSION))
  {
    return TRUE;
  }

  Ps4ConfigDefaults (Config);
  Buf   = AllocatePool (CFG_MAX);
  if (Buf == NULL) {
    return FALSE;
  }

  Bio = NvBlockIo ();
  if ((Bio != NULL) && NvRead (Bio, Buf, &Slot, &Seq)) {
    ParseConfig (Buf, Config);
    FreePool (Buf);
    DEBUG ((DEBUG_INFO, "PS4 CONFIG: loaded data/4edk2/img/%a (slot %d, #%ld): hv %d secureboot %d tpm %d\n", NV_NAME, (UINT32)Slot, Seq, Config->HvMode, Config->SecureBoot, Config->Tpm));
    return TRUE;
  }

  FreePool (Buf);
  DEBUG ((
    DEBUG_INFO,
    "PS4 CONFIG: defaults (%a)\n",
    (Bio != NULL) ? NV_NAME " is empty" : "no writable data/4edk2/img/" NV_NAME
    ));
  return FALSE;
}

EFI_STATUS
EFIAPI
Ps4ConfigSave (
  IN  CONST PS4_CONFIG  *Config,
  OUT UINTN             *Volumes OPTIONAL
  )
{
  EFI_STATUS                       Status;
  UINTN                            Len;
  CHAR8                            *Buf;
  EFI_BLOCK_IO_PROTOCOL            *Bio;
  EFI_STATUS                       NvStatus;

  Status = gRT->SetVariable (
                  PS4_CONFIG_VARIABLE_NAME,
                  &mConfigGuid,
                  EFI_VARIABLE_BOOTSERVICE_ACCESS,
                  sizeof (*Config),
                  (VOID *)Config
                  );
  Buf = AllocatePool (CFG_MAX);
  if (Buf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Len = FormatConfig (Config, Buf, CFG_MAX);
  Bio = NvBlockIo ();
  NvStatus = (Bio != NULL) ? NvWrite (Bio, Buf, Len) : EFI_NOT_FOUND;
  FreePool (Buf);
  if (Volumes != NULL) {
    *Volumes = EFI_ERROR (NvStatus) ? 0 : 1;
  }

  DEBUG ((
    DEBUG_INFO,
    "PS4 CONFIG: saved (%a %r, variable %r): hv %d secureboot %d tpm %d vram %d\n",
    NV_NAME,
    NvStatus,
    Status,
    Config->HvMode,
    Config->SecureBoot,
    Config->Tpm,
    Config->GpuMemMb
    ));
  return NvStatus;
}

BOOLEAN
EFIAPI
Ps4ConfigVramRequest (
  IN  CONST PS4_CONFIG  *Config,
  OUT UINT32            *CurrentMb OPTIONAL
  )
{
  STATIC EFI_GUID      WarmGuid = PS4_WARM_RESET_HOB_GUID;
  EFI_HOB_GUID_TYPE    *Hob;
  PS4_WARM_RESET_INFO  *Info;
  PS4_VRAM_REQUEST     *Req;
  UINT32               Target;

  if (CurrentMb != NULL) {
    *CurrentMb = 0;
  }

  Hob = GetFirstGuidHob (&WarmGuid);
  if (Hob == NULL) {
    return FALSE;
  }

  Info = GET_GUID_HOB_DATA (Hob);
  if ((Info->Signature != PS4_WARM_MAGIC) || (Info->AreaSize < PS4_WARM_VRAM_OFF + sizeof (*Req))) {
    return FALSE;
  }

  Req = (PS4_VRAM_REQUEST *)(UINTN)(Info->AreaPhys + PS4_WARM_VRAM_OFF);
  if (Req->Signature != PS4_VRAM_REQ_MAGIC) {
    return FALSE;
  }

  if (CurrentMb != NULL) {
    *CurrentMb = Req->CurrentMb;
  }

  Req->RequestMb = Config->GpuMemMb;
  Target         = (Config->GpuMemMb != 0) ? Config->GpuMemMb : Req->AutoMb;
  if (Target == Req->CurrentMb) {
    return FALSE;
  }

  // the loader already tried this very request and could not do it: no reset loop
  // (a cold boot has AttemptMb 0 and CurrentMb == AutoMb, so "automatic" never gets here on one)
  return (BOOLEAN)(Req->AttemptMb != Req->RequestMb);
}

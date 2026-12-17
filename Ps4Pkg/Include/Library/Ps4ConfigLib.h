/** @file
  PS4 platform settings (Ps4SetupApp), shared by the drivers that honour them.

  The firmware's variable store is emulated (lost at power-off), so the
  settings live in data/4edk2/img/ps4setup.nv on the PS4's user partition
  ("key=value" text in two CRC-checked slots) and, for the current boot, in the
  volatile variable "Ps4Setup" (PS4_CONFIG_VARIABLE_GUID).  Ps4ConfigLoad()
  takes the variable when it is set, else ps4setup.nv, else the defaults.
  No FAT volume (USB, ESP) is read or written.

  A consumer must load the settings after Ps4ImgDiskDxe has published
  ps4setup.nv (ReadyToBoot or later).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_CONFIG_LIB_H_
#define PS4_CONFIG_LIB_H_

#include <Uefi.h>

#define PS4_CONFIG_VARIABLE_GUID \
  { 0xd135f693, 0xfb84, 0x4034, { 0xbe, 0xce, 0x1c, 0x75, 0xf3, 0xdc, 0x6d, 0x4a } }

#define PS4_CONFIG_VARIABLE_NAME  L"Ps4Setup"
#define PS4_CONFIG_VERSION        9

typedef enum {
  Ps4HvOff     = 0,     ///< never start the hypervisor
  Ps4HvWindows = 1,     ///< only for Windows Boot Manager (default)
  Ps4HvAll     = 2      ///< for every OS loader
} PS4_HV_MODE;

typedef enum {
  Ps4AccentBlue = 0,
  Ps4AccentTeal,
  Ps4AccentPurple,
  Ps4AccentGreen,
  Ps4AccentOrange,
  Ps4AccentCount
} PS4_ACCENT;

typedef enum {
  Ps4FanAuto  = 0,      ///< leave the system controller's own setting
  Ps4FanFixed = 1,      ///< one threshold temperature (ps4fancontrol)
  Ps4FanCurve = 2,      ///< threshold moved with the temperature (Ps4FanLib)
  Ps4FanModeCount
} PS4_FAN_MODE;

#define PS4_FAN_CURVE_POINTS  5       ///< at Ps4FanLib's gPs4FanCurveTemps
#define PS4_BOOT_ORDER_MAX    8       ///< boot options remembered by description
#define PS4_BOOT_DESC_LEN     48

typedef struct {
  UINT32    Version;
  UINT8     HvMode;         ///< PS4_HV_MODE
  BOOLEAN   HvNoClass;    
  BOOLEAN   HvNoGhost;    
  BOOLEAN   HvKeepMcfg;   
  BOOLEAN   HvOneCpu;     
  UINT8     Accent;         ///< PS4_ACCENT, Setup colour scheme
  BOOLEAN   Animations;     ///< Setup UI effects
  BOOLEAN   ShowHex;        ///< Setup: raw register values on the info pages
  UINT8     Language;       ///< Setup: 0 Japanese, 1 English
  UINT8     FanMode;        ///< PS4_FAN_MODE
  UINT8     FanThreshold;   ///< Ps4FanFixed: degrees C, 45..85
  UINT8     FanCurve[PS4_FAN_CURVE_POINTS];   ///< Ps4FanCurve: fan level 0..100 %
  /// Boot priority, by boot option description (the variable store does not
  /// survive power-off, so BootOrder is rebuilt from this at every boot by
  /// PlatformBootManagerLib).  Empty strings end the list.
  CHAR8     BootOrder[PS4_BOOT_ORDER_MAX][PS4_BOOT_DESC_LEN];
  BOOLEAN   HvStats;        ///< hv.stats: exit / NVMe statistics on the UART once a minute
  BOOLEAN   HvUartAsync;    ///< hv.uartasync: host UART output through a ring buffer
  BOOLEAN   HvIoCore;       ///< hv.iocore: one CPU kept from the OS runs the virtual NVMe
  BOOLEAN   HvDiskNmi;      ///< hv.disknmi: the disk's interrupt (as an NMI) runs the virtual NVMe, no CPU kept
  BOOLEAN   HvCfgLog;       ///< hv.cfglog: log every guest config write to 00:14.x on the UART
  BOOLEAN   HvRtc;          ///< hv.rtc: MC146818 RTC emulated on ports 0x70-0x73 (the PS4 has none)
  /// gpu.vram: memory reserved for the GPU (the VRAM carve-out) in MiB: 0 = automatic
  /// (what the loader carved), else 256/512/1024/2048.  It is the minimum: the GPU
  /// drivers take system memory on top of it when they need more (shared memory).
  UINT16    GpuMemMb;
  BOOLEAN   SecureBoot;     ///< sec.secureboot: PK/KEK/db/dbx from the firmware enrolled at every boot
  BOOLEAN   Tpm;            ///< sec.tpm: firmware TPM 2.0 in the hypervisor
  /// Forced overclock (docs/overclock-research.md), applied by Ps4FanDxe at ReadyToBoot.
  /// The clock itself is set (CPU: COFVID control, GPU: SCLK divider through the SMU),
  /// the P-state table is not touched.  0 = off (stock clocks).
  UINT16    OcCpuMhz;       ///< oc.cpu: core clock in MHz, PS4_OC_CPU_MIN..PS4_OC_CPU_MAX step 100
  UINT8     OcCpuVid;       ///< oc.cpu.vid: extra core voltage in 12.5 mV steps, 0..PS4_OC_VID_STEPS_MAX
  UINT16    OcGpuMhz;       ///< oc.gpu: GPU SCLK in MHz (one of the divider steps, see Ps4FanDxe/Ps4Oc.c)
  UINT8     OcGpuVid;       ///< oc.gpu.vid: extra VDDNB in 12.5 mV steps, 0..PS4_OC_VID_STEPS_MAX
} PS4_CONFIG;

#define PS4_OC_CPU_MIN         1700
#define PS4_OC_CPU_MAX         2100    ///< the Pro's Jaguar runs 2133 MHz on the same core
#define PS4_OC_VID_STEPS_MAX   4       ///< +50 mV at most

/** Fill Config with the built-in defaults. **/
VOID
EFIAPI
Ps4ConfigDefaults (
  OUT PS4_CONFIG  *Config
  );

/**
  Load the settings: variable, else ps4setup.nv, else defaults.
  @retval TRUE  the settings came from the variable or ps4setup.nv
**/
BOOLEAN
EFIAPI
Ps4ConfigLoad (
  OUT PS4_CONFIG  *Config
  );

/**
  Store the settings in the variable and in ps4setup.nv.
  @param[out] Volumes  1 when ps4setup.nv was written, else 0 (optional)
**/
EFI_STATUS
EFIAPI
Ps4ConfigSave (
  IN  CONST PS4_CONFIG  *Config,
  OUT UINTN             *Volumes OPTIONAL
  );

/**
  Hand the "GPU memory" setting to the loader (Guid/Ps4WarmReset.h): the
  carve-out can only change on a warm re-entry of the loader.

  @param[out] CurrentMb  carve-out of this boot in MiB, 0 when unknown (optional)
  @retval TRUE   a reset will change the carve-out to what Config asks for
  @retval FALSE  nothing to do, not supported by this loader, or already refused once
**/
BOOLEAN
EFIAPI
Ps4ConfigVramRequest (
  IN  CONST PS4_CONFIG  *Config,
  OUT UINT32            *CurrentMb OPTIONAL
  );

#endif

/** @file
  Warm reset hand-off between the PS4 bzImage loader and the UEFI runtime.

  On first boot the loader saves a pristine copy of itself and of the
  Linux-style boot_params in reserved memory and publishes this structure
  through a GUID HOB. UEFI's ResetSystem() later re-enters the saved loader
  (identity paging, interrupts off, APs in INIT) with:
      RDI = PS4_WARM_MAGIC, RSI = BootParamsPhys, RDX = PS4_WARM_ACTION_*
  so a reboot requested by an OS comes back to UEFI instead of Orbis, and a
  power-off is done by the loader through ICC.

  Shared by phase4/ (plain C) and Ps4Pkg (EDK2), so only fixed-width types.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_WARM_RESET_H_
#define PS4_WARM_RESET_H_

#define PS4_WARM_RESET_HOB_GUID \
  { 0x6f1c2b8a, 0x4d3e, 0x4b9a, { 0x8e, 0x17, 0x2c, 0x5a, 0x91, 0x0d, 0x7e, 0x43 } }

#define PS4_WARM_MAGIC               0x5453524D52415734ULL  /* "4WARMRST" */
#define PS4_WARM_ACTION_REBOOT       1  /* re-enter UEFI */
#define PS4_WARM_ACTION_POWEROFF     2  /* ICC power off */
#define PS4_WARM_ACTION_HARD_REBOOT  3  /* ICC restart (back to Orbis) */
#define PS4_WARM_FROM_OS            (1ULL << 16) /* runtime reset, not Setup */

typedef struct {
  unsigned long long    Signature;       /* PS4_WARM_MAGIC */
  unsigned long long    LoaderPhys;      /* saved loader image */
  unsigned long long    LoaderSize;
  unsigned long long    EntryPhys;       /* 64-bit entry (LoaderPhys + 0x200) */
  unsigned long long    BootParamsPhys;  /* saved boot_params (4 KiB) */
  unsigned long long    AreaPhys;        /* whole reserved area */
  unsigned long long    AreaSize;
} PS4_WARM_RESET_INFO;

/*
 * GPU memory request (Setup's "GPU memory"): lives in the warm area at
 * AreaPhys + PS4_WARM_VRAM_OFF.  The loader fills it on the cold boot; UEFI
 * writes RequestMb and resets; the warm re-entry resizes the VRAM carve-out
 * (phase4/vram.c) and reports what it did.  0 = automatic (the cold boot's size).
 */
#define PS4_WARM_VRAM_OFF   0x00F04000ULL
#define PS4_VRAM_REQ_MAGIC  0x3151455256345350ULL           /* "PS4VREQ1" */

typedef struct {
  unsigned long long    Signature;       /* PS4_VRAM_REQ_MAGIC */
  unsigned int          RequestMb;       /* UEFI: wanted carve-out in MiB, 0 = automatic */
  unsigned int          AttemptMb;       /* loader: the RequestMb it last acted on */
  unsigned int          CurrentMb;       /* loader: carve-out of this boot */
  unsigned int          AutoMb;          /* loader: the cold boot's own size */
} PS4_VRAM_REQUEST;

#endif

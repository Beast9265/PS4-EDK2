/** @file
  PS4 GPU microcode blobs handed from the bzImage loader to UEFI and Windows.

  The PS4 Linux/UEFI loader payload (ps4-uefi.bin) extracts the eight GPU
  microcode images (pfp, me, ce, mec, mec2, rlc, sdma, sdma1) from Orbis and
  appends them as lib/firmware/amdgpu/{liverpool,gladius}_*.bin in the
  initramfs cpio archive.

  Because an EFI_HOB_GUID_TYPE is limited to 64 KiB, phase4 copies the eight
  blobs into a contiguous PS4_GPU_FW_STORE in the warm-reset reserved area
  and passes its physical address and total size in PS4_GPU_FW_HOB.  Ps4AcpiDxe
  then publishes the store as an ACPI table ('PS4F') so the Windows driver
  (ps4gpu.sys) can load the microcode via AuxKlibGetSystemFirmwareTable without
  redistributing proprietary AMD firmware files.

  Shared by phase4/ (plain C) and Ps4Pkg (EDK2), so only fixed-width types.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_GPU_FW_H_
#define PS4_GPU_FW_H_

#define PS4_GPU_FW_HOB_GUID \
  { 0x8d3a1f52, 0x4c9e, 0x47b1, { 0xa3, 0x64, 0x19, 0x7e, 0x5c, 0x02, 0xb8, 0x41 } }

#define PS4_GPU_FW_COUNT       8u
#define PS4_GPU_FW_MAGIC       0x5746555047345350ULL   /* "PS4GPUFW" */
#define PS4_GPU_FW_VERSION     1u
#define PS4_GPU_FW_MAX_TOTAL   (256u * 1024u)

#define PS4_GPU_FW_ACPI_SIG    0x46345350u             /* 'PS4F' */

/* Engine indices matching ps4gpu LVP_FW_* */
#define PS4_GPU_FW_PFP         0u
#define PS4_GPU_FW_ME          1u
#define PS4_GPU_FW_CE          2u
#define PS4_GPU_FW_MEC         3u
#define PS4_GPU_FW_MEC2        4u
#define PS4_GPU_FW_RLC         5u
#define PS4_GPU_FW_SDMA        6u
#define PS4_GPU_FW_SDMA1       7u

typedef struct {
  unsigned int  Offset;   /* byte offset from the start of PS4_GPU_FW_STORE */
  unsigned int  Size;     /* byte size of the firmware blob */
} PS4_GPU_FW_ENTRY;

typedef struct {
  unsigned long long  Magic;        /* PS4_GPU_FW_MAGIC */
  unsigned int        Version;      /* PS4_GPU_FW_VERSION */
  unsigned int        TotalBytes;   /* sizeof(PS4_GPU_FW_STORE) + packed blobs */
  PS4_GPU_FW_ENTRY    Entries[PS4_GPU_FW_COUNT];
} PS4_GPU_FW_STORE;

typedef struct {
  unsigned long long  StorePhys;    /* physical address of PS4_GPU_FW_STORE */
  unsigned int        TotalBytes;
  unsigned int        Reserved;
} PS4_GPU_FW_HOB;

#endif

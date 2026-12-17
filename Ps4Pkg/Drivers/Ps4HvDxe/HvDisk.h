/** @file
  Ps4HvDxe: the image disk behind the guest's virtual NVMe controller.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef HV_DISK_H_
#define HV_DISK_H_

#include <Uefi.h>
#include <Library/Ps4XtsLib.h>
#include <Protocol/Ps4ImgDisk.h>

#define HV_DISK_MAX_SECTORS  256                 // one request: 128 KiB (the NVMe MDTS)
#define HV_DISK_SECTOR       512

//
// Everything the host side needs to reach the image once the firmware's
// drivers are gone.  Filled in before ExitBootServices (Ps4HvDxe.c); all
// addresses are physical and held as integers.
//
typedef struct {
  UINT32         Present;                        // an image was found: the NVMe device exists
  UINT32         Ready;                          // AHCI port taken over (after ExitBootServices)
  UINT32         Writable;
  UINT32         Failed;                         // I/O errors seen
  UINT64         Abar;                           // AHCI HBA of the internal drive
  UINT64         Clb;                            // command list, received FIS, command table: below 2 GiB
  UINT64         Fis;
  UINT64         Tbl;
  UINT64         Bounce;                         // HV_DISK_MAX_SECTORS sectors, below 2 GiB (31-bit DMA)
  UINT64         Extents;                        // PS4_IMG_EXTENT[ExtentCount], reserved memory
  UINT64         ExtentCount;
  UINT64         Sectors;                        // size of the image
  UINT64         PartStart;                      // user partition on the drive
  UINT64         IvOffset;                       // XTS tweak = IvOffset + sector in the partition
  PS4_XTS_CTX    Xts;
  UINT8          Check[HV_DISK_SECTOR];          // last sector of the image as the firmware read it
  UINT32         Plain;                          // QEMU test bed only: no XTS (always 0 on the PS4)
} HV_DISK;

extern HV_DISK  gHvDisk;

/** Take the AHCI port over (polling, no interrupts).  After ExitBootServices. **/
BOOLEAN
HvDiskStart (
  VOID
  );

/**
  Read or write Sectors (<= HV_DISK_MAX_SECTORS) sectors of the image at
  Lba, from/to the bounce buffer (plaintext).  A write leaves ciphertext in
  the buffer.
**/
BOOLEAN
HvDiskRw (
  IN UINT64   Lba,
  IN UINT32   Sectors,
  IN BOOLEAN  Write
  );

BOOLEAN
HvDiskFlush (
  VOID
  );

/** Sectors of the user partition itself (plaintext in Data), not of the image. **/
BOOLEAN
HvDiskPartRw (
  IN     UINT64   Part,
  IN     UINT32   Sectors,
  IN OUT UINT8    *Data,
  IN     BOOLEAN  Write
  );

//
// The same, without waiting (hv disk NMI mode): Begin starts the request,
// HvDiskPoll says when it has ended.  One request at a time.
//
VOID     HvDiskIrqOn (VOID);
BOOLEAN  HvDiskBegin (IN UINT64 Lba, IN UINT32 Sectors, IN BOOLEAN Write);
BOOLEAN  HvDiskBeginFlush (VOID);
INTN     HvDiskPoll (OUT BOOLEAN *Raised);
VOID     HvDiskDump (VOID);

// The disk's completions arrive as NMIs and are served by whichever CPU takes
// them (Ps4HvDxe.c arms it, HvNvme.c runs it): no CPU is kept from the OS.
extern UINT32  gHvDiskNmi;
#ifdef PS4_HV_QEMU
VOID     HvDiskNmiRearm (VOID);
#endif
BOOLEAN  EFIAPI HvNvmeNmi (VOID);                // from the NMI exit: TRUE when the NMI was the disk's
VOID     HvNvmeWatch (VOID);                     // from every exit's tail: a completion whose NMI got lost

// raw UART output that works on the host side and after ExitBootServices (HvExit.c)
VOID  HvPuts (CONST CHAR8 *S);
VOID  HvPutHex (UINT64 V, UINTN Digits);
VOID  HvPutc (CHAR8 C);

// ring-buffered output and exit statistics (HvStat.c)
extern UINT32  gHvStatOn;
extern UINT32  gHvUartAsync;
extern UINT64  gHvTscPerSec;
extern UINT64  gHvUartMmio;
extern UINT32  gHvUartPort;
UINT64  HvTsc (VOID);
VOID    HvUartPump (VOID);
VOID    EFIAPI HvUartFlush (VOID);
VOID    EFIAPI HvLeave (VOID);
VOID    HvSpinCheck (VOID);
extern volatile UINT32  gHvLastExit[8];
VOID    EFIAPI HvPutcAsm (UINT64 C);
VOID    EFIAPI HvExitTail (UINT8 *Vmcb, UINT64 T0, UINT64 Cpu);
VOID    HvStatPoll (VOID);
VOID    HvStatNvmeCmd (UINT64 Ticks);
VOID    HvStatLockWait (UINT64 Ticks);

// dedicated I/O core (HvNvme.c): hv.iocore
extern UINT32  gHvIoCoreApic;                    // APIC ID given to the I/O core, 0xFF: none
extern volatile UINT32  gHvIoCoreRunning;
VOID    EFIAPI HvIoCoreMain (UINT64 Cpu);

// HvRtc.c: the MC146818 RTC on ports 0x70..0x73 (hv.rtc)
BOOLEAN EFIAPI HvRtcInit (VOID);
VOID    EFIAPI HvRtcIo (UINT8 *Vmcb, VOID *Gprs, UINT32 Port);

//
// Virtual NVMe controller (HvNvme.c)
//
#define HV_NVME_DEV   0x10                       // 00:10.0, otherwise an absent slot
// BAR0: 16 KiB that nothing backs.  The address is the one Windows itself
// assigns to this device (top of the root bridge's 0xFC000000-0xFEBFFFFF
// window): a BAR elsewhere got moved there, and the register page is only
// trapped where the hypervisor expects it.
#define HV_NVME_GPA   0xFEBFC000ULL
#define HV_NVME_SIZE  0x4000

VOID
HvNvmeInit (
  VOID
  );

/** CF8/CFC access to the controller's configuration space (called from Hv.nasm). **/
VOID
EFIAPI
HvNvmeCfgIo (
  IN UINT8   *Vmcb,
  IN VOID    *Gprs,
  IN UINT32  Cf8
  );

UINT64
HvNvmeMmioRead (
  IN UINT32  Offset,
  IN UINTN   Size
  );

VOID
HvNvmeMmioWrite (
  IN UINT32  Offset,
  IN UINTN   Size,
  IN UINT64  Value
  );

#endif

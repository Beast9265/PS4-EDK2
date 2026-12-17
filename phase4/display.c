/*
 * Early display bring-up in phase4, before the Universal Payload runs.
 *
 * Runs Ps4DisplayDxe's own sequence, built from the same sources
 * (AtomDisplay.c, Dce8.c, Bridge.c, Mn864729.c with AtomBiosLib, Ps4IccLib
 * and Mn864729Lib; edk2shim.c supplies the EDK2 library calls):
 *   1. VBIOS from the GPU's expansion ROM BAR, ATOM interpreter
 *   2. DCCG display clock + DIG PHY init, CRTC0 1920x1080@60 (DTD timing),
 *      DIG0 DP link training 4 lanes @ 1.62 Gbps (ATOM)
 *   3. Select the prepared primary surface before enabling HDMI video.
 *   4. ICC service 0x10, MN864729 DP receiver lock + HDMI video (VIC 16)
 *   5. HDMI audio: DCE8 audio DTO / endpoint, bridge audio path
 * What came up is recorded in PS4_EARLY_CON.DisplayUp; Ps4DisplayDxe
 * then skips exactly those steps and installs its GOP on the running output.
 */
#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Ps4EarlyCon.h>
#include "Ps4Display.h"
#include "atom.h"
#include "display.h"

#pragma GCC visibility push(hidden)

#define GPU_DEV   1          /* 00:01.0 Liverpool */
#define FB_W      1920
#define FB_H      1080

static UINT32 cfg_rd (UINT32 Dev, UINT32 Reg)
{
  UINT32 V;
  __asm__ volatile ("outl %0, %1" : : "a" (0x80000000u | (Dev << 11) | Reg), "Nd" ((UINT16)0xCF8));
  __asm__ volatile ("inl %1, %0" : "=a" (V) : "Nd" ((UINT16)0xCFC));
  return V;
}

static void cfg_wr (UINT32 Dev, UINT32 Reg, UINT32 V)
{
  __asm__ volatile ("outl %0, %1" : : "a" (0x80000000u | (Dev << 11) | Reg), "Nd" ((UINT16)0xCF8));
  __asm__ volatile ("outl %0, %1" : : "a" (V), "Nd" ((UINT16)0xCFC));
}

/* ---- ATOM register callbacks (as Ps4DisplayDxe/Atom.c) ---- */
static UINTN mAtomMmio;
static void     AtomRegWrite (struct card_info *I, u32 Reg, uint32_t V) { MmioWrite32 (mAtomMmio + (UINTN)Reg * 4, V); }
static uint32_t AtomRegRead (struct card_info *I, uint32_t Reg)        { return MmioRead32 (mAtomMmio + (UINTN)Reg * 4); }
static void     AtomNopWrite (struct card_info *I, u32 Reg, uint32_t V) { }
static uint32_t AtomNopRead (struct card_info *I, uint32_t Reg)        { return 0; }

static struct card_info mCard = {
  NULL, AtomRegWrite, AtomRegRead, AtomNopWrite, AtomNopRead, AtomNopWrite, AtomNopRead,
};

/* The VBIOS through the expansion ROM BAR, placed after the register BAR as Ps4DisplayDxe does it. */
static EFI_STATUS LoadVbios (PS4_DISPLAY_DEV *Dev, UINT8 **Bios, UINTN *Size)
{
  UINT32 Saved = cfg_rd (GPU_DEV, 0x30), Mask, RomSize, RomBar;
  UINT8  *Rom;
  UINTN  Len;

  /* legacy VGA BIOS shadow first: what Ps4DisplayDxe finds on this console (the ROM BAR reads 0xFF) */
  Rom = (UINT8 *)(UINTN)0xC0000;
  if ((Rom[0] == 0x55) && (Rom[1] == 0xAA) && (Rom[2] != 0)) {
    Len = (UINTN)Rom[2] * 512;
    DEBUG ((DEBUG_INFO, "PS4 ATOM: VBIOS from shadow 0xC0000 (%d bytes)\n", Len));
    *Bios = AllocateCopyPool (Len, Rom);
    *Size = Len;
    return (*Bios == NULL) ? EFI_OUT_OF_RESOURCES : EFI_SUCCESS;
  }

  cfg_wr (GPU_DEV, 0x30, 0xFFFFF800u);
  Mask    = cfg_rd (GPU_DEV, 0x30);
  RomSize = ~(Mask & 0xFFFFF800u) + 1;
  if (((Mask & 0xFFFFF800u) == 0) || (RomSize > SIZE_1MB)) {
    cfg_wr (GPU_DEV, 0x30, Saved);
    DEBUG ((DEBUG_ERROR, "PS4 ATOM: no usable expansion ROM (mask %x)\n", Mask));
    return EFI_NOT_FOUND;
  }

  RomBar = (UINT32)ALIGN_VALUE (Dev->Mmio + SIZE_1MB, RomSize) | 1;
  cfg_wr (GPU_DEV, 0x30, RomBar);
  Rom = (UINT8 *)(UINTN)(RomBar & ~1u);
  Len = MIN ((UINTN)Rom[2] * 512, (UINTN)RomSize);
  DEBUG ((DEBUG_INFO, "PS4 ATOM: ROM BAR at %x: %02x %02x len %d\n", RomBar & ~1u, Rom[0], Rom[1], Len));
  if ((Rom[0] != 0x55) || (Rom[1] != 0xAA) || (Len == 0)) {
    cfg_wr (GPU_DEV, 0x30, Saved);
    return EFI_NOT_FOUND;
  }

  *Bios = AllocateCopyPool (Len, Rom);
  cfg_wr (GPU_DEV, 0x30, Saved);
  *Size = Len;
  return (*Bios == NULL) ? EFI_OUT_OF_RESOURCES : EFI_SUCCESS;
}

static EFI_STATUS AtomInit (PS4_DISPLAY_DEV *Dev)
{
  UINT8                *Bios;
  UINTN                Size;
  struct atom_context  *Ctx;
  EFI_STATUS           Status;

  mAtomMmio = Dev->Mmio;
  Status    = LoadVbios (Dev, &Bios, &Size);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Ctx = amdgpu_atom_parse (&mCard, Bios, (uint32_t)Size);
  if (Ctx == NULL) {
    DEBUG ((DEBUG_ERROR, "PS4 ATOM: VBIOS parse failed\n"));
    return EFI_DEVICE_ERROR;
  }

  Dev->Atom = Ctx;
  DEBUG ((DEBUG_INFO, "PS4 ATOM: name '%a' ver '%a'\n", Ctx->name, Ctx->vbios_ver_str));
  return EFI_SUCCESS;
}

/* Ps4BridgeBringUp / Mn864729EnableAudio come from Bridge.c / Mn864729.c unchanged. */

unsigned int
ps4_display_early (
  PS4_EARLY_CON  *Con,
  const char     *Title
  )
{
  static PS4_DISPLAY_DEV  Dev;
  EFI_STATUS              Status;
  unsigned int            Up = 0;
  UINT32                  Bar5;

  ZeroMem (&Dev, sizeof (Dev));
  Dev.Signature = PS4_DISPLAY_SIGNATURE;
  if ((cfg_rd (GPU_DEV, 0) & 0xFFFF) != PS4_GPU_VENDOR_ID) {
    DEBUG ((DEBUG_ERROR, "early display: no GPU at 00:01.0\n"));
    return 0;
  }

  cfg_wr (GPU_DEV, 0x04, cfg_rd (GPU_DEV, 0x04) | 0x6);   /* memory decode + bus master, as PciIo EFI_PCI_DEVICE_ENABLE */
  Bar5     = cfg_rd (GPU_DEV, 0x24);
  Dev.Mmio = (UINTN)(Bar5 & ~0xFu);
  if ((Dev.Mmio == 0) || EFI_ERROR (Dce8LocateVram (&Dev))) {
    DEBUG ((DEBUG_ERROR, "early display: GPU mmio %lx / VRAM not set up\n", (UINT64)Dev.Mmio));
    return 0;
  }

  /* Prepare black or the opt-in console before enabling the link. */
  Ps4EconSetup (Con, Dev.VramCpu, Dev.VramMc, FB_W, FB_H, FB_W, Title);
  Con->DisplayUp = 0;
  Con->VideoStartTsc = 0;
  DEBUG ((DEBUG_INFO, "early display: GPU mmio %lx, framebuffer cpu %lx mc %lx\n", (UINT64)Dev.Mmio, Dev.VramCpu, Dev.VramMc));

  Status = AtomInit (&Dev);
  DEBUG ((DEBUG_INFO, "early display: ATOM init: %r\n", Status));
  if (!EFI_ERROR (Status)) {
    Ps4AtomDisplayHwInit (&Dev);
    Ps4AtomCrtcModeSet (&Dev);
    Ps4AtomDpEnable (&Dev);
    Up |= PS4_ECON_UP_CRTC;
  }

  // The first frame sent by the bridge must already have a valid surface.
  if ((Up & PS4_ECON_UP_CRTC) != 0) {
    Dce8SetPrimarySurface (&Dev, Dev.VramMc, FB_W, FB_H, FB_W);
    Up |= PS4_ECON_UP_SURFACE;
  }

  /* the bridge locks to the link trained above: without it, leave both to Ps4DisplayDxe */
  Status = (Up & PS4_ECON_UP_CRTC) ? Ps4BridgeBringUp () : EFI_NOT_STARTED;
  DEBUG ((DEBUG_INFO, "early display: bridge bring-up: %r\n", Status));
  if (!EFI_ERROR (Status)) {
    Con->VideoStartTsc = GetPerformanceCounter ();
    Up |= PS4_ECON_UP_BRIDGE;
    Dce8EnableAudio (&Dev, 0, 148500);
    Status = Mn864729EnableAudio ();
    DEBUG ((DEBUG_INFO, "early display: hdmi audio: %r\n", Status));
    if (!EFI_ERROR (Status)) {
      Up |= PS4_ECON_UP_AUDIO;
    }
  }

  Con->DisplayUp = Up;
  DEBUG ((DEBUG_INFO, "early display: up %x\n", Up));
  return Up;
}

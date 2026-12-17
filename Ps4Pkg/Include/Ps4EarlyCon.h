/** @file
  PS4 early display console: the screen phase4 (the bzImage loader) brings up
  before it jumps to the Universal Payload, and the text console that runs on
  it - colour bars in the background, the boot log on top.

  phase4 does the whole display bring-up (ATOM CRTC mode set, DP link
  training, MN864729 bridge video + audio), points CRTC0 at a 1920x1080
  ARGB8888 framebuffer at the start of VRAM and fills in PS4_EARLY_CON at
  PS4_EARLY_CON_PHYS (a reserved page).  Afterwards:
    - every SerialPortWrite in the UEFI (Ps4SerialPortLib) is also drawn on
      the screen while Enabled is set;
    - Ps4DisplayDxe sees DisplayUp and installs its GOP on the running
      display instead of setting the mode / training the link again; it
      clears Enabled when the GOP is first used (SetMode / Blt) or at
      ExitBootServices, so the console never draws over the boot UI / the OS.

  The renderer (Library/Ps4EarlyConLib/EarlyCon.c) is plain C without any
  EDK2 dependency: phase4 and the UEFI libraries build the same file.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef PS4_EARLY_CON_H_
#define PS4_EARLY_CON_H_

#define PS4_EARLY_CON_PHYS       0x0DFFF000ULL   // one page under the warm-reset area (phase4 WARM_BASE)
#define PS4_EARLY_CON_SIGNATURE  0x4E4F4345u     // 'ECON'
#define PS4_EARLY_CON_VERSION    3

// DisplayUp bits: what phase4 brought up (Ps4DisplayDxe skips these)
#define PS4_ECON_UP_CRTC    0x01u   // CRTC0 1080p60 + DIG0 DP link trained (ATOM)
#define PS4_ECON_UP_BRIDGE  0x02u   // ICC service 0x10 + MN864729 video enable
#define PS4_ECON_UP_AUDIO   0x04u   // DCE8 audio DTO / endpoint + bridge audio
#define PS4_ECON_UP_SURFACE 0x08u   // GRPH primary surface = FbMc, 1920x1080 ARGB8888

#pragma pack(1)
typedef struct {
  unsigned int          Signature;
  unsigned int          Version;
  volatile unsigned int Enabled;     // 1: draw log text; 0: stopped for good (this boot)
  unsigned int          DisplayUp;   // PS4_ECON_UP_*
  unsigned long long    FbCpu;       // CPU physical address of the framebuffer
  unsigned long long    FbMc;        // GPU (MC) address of the same
  unsigned int          Width;
  unsigned int          Height;
  unsigned int          Pitch;       // pixels per scan line
  unsigned int          Cols;
  unsigned int          Rows;
  unsigned int          FirstLogRow; // rows above it: title band
  unsigned int          Col;         // cursor
  unsigned int          Row;
  unsigned int          Lines;       // lines written
  unsigned int          Reserved;
  unsigned long long    VideoStartTsc; // first live HDMI scanout, shared with Ps4LogoDxe
  unsigned short        RowCols[128];// columns drawn in each row (what a new line must clear)
} PS4_EARLY_CON;
#pragma pack()

/** A null Title prepares a black surface with logging disabled. Otherwise draw the diagnostic console. **/
void
Ps4EconSetup (
  PS4_EARLY_CON       *Con,
  unsigned long long  FbCpu,
  unsigned long long  FbMc,
  unsigned int        Width,
  unsigned int        Height,
  unsigned int        Pitch,
  const char          *Title
  );

/** Draw Length bytes of text (\n new line, \r ignored, other control bytes skipped). **/
void
Ps4EconWrite (
  PS4_EARLY_CON  *Con,
  const char     *Text,
  unsigned long  Length
  );

/** Black screen, Lines centred (first one larger), glyphs scaled by Scale. Used for the warm-reboot notice. **/
void
Ps4EconMessage (
  unsigned long long  FbCpu,
  unsigned int        Width,
  unsigned int        Height,
  unsigned int        Pitch,
  const char *const   *Lines,
  unsigned int        Count,
  unsigned int        Scale
  );

/** The console at PS4_EARLY_CON_PHYS if phase4 set one up and it is still drawing, else 0. **/
static inline PS4_EARLY_CON *
Ps4EconActive (
  void
  )
{
  PS4_EARLY_CON  *Con = (PS4_EARLY_CON *)(unsigned long)PS4_EARLY_CON_PHYS;

  if ((Con->Signature != PS4_EARLY_CON_SIGNATURE) || (Con->Version != PS4_EARLY_CON_VERSION) || (Con->Enabled != 1)) {
    return 0;
  }

  return Con;
}

#endif

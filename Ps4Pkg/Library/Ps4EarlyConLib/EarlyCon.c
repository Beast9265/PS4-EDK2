/** @file
  PS4 early display console renderer (see Include/Ps4EarlyCon.h).

  Plain C, no EDK2 or libc dependency: built by phase4 (freestanding clang)
  and by Ps4SerialPortLib.

  Layout on the 1920x1080 framebuffer, 8x19 glyphs (240 x 56 cells):
    - background: seven 75% colour bars (white, yellow, cyan, green,
      magenta, red, blue) over the whole screen;
    - rows 0..1: title band, black text box;
    - rows 2..: the log, white text on the bars darkened to a quarter, only
      as wide as the text.  At the bottom the console wraps to the first log
      row (never scrolls: reading VRAM back is slow).

  The framebuffer may be uncached (the carve-out's MTRR is UC until the GOP
  makes it write-combining), so only the cells that change are written: a
  character cell when it is drawn, and on a new line the text that was in
  that row before (back to bare bars).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Ps4EarlyCon.h>
#include <Ps4EarlyConFont.h>

#define TITLE_ROWS  2

static const unsigned int  mBars[7] = {
  0xC0C0C0, 0xC0C000, 0x00C0C0, 0x00C000, 0xC000C0, 0xC00000, 0x0000C0
};

static unsigned int
BarColour (
  PS4_EARLY_CON  *Con,
  unsigned int   X
  )
{
  unsigned int  I = X * 7 / Con->Width;

  return mBars[I < 7 ? I : 6];
}

static inline unsigned int *
Pixel (
  PS4_EARLY_CON  *Con,
  unsigned int   X,
  unsigned int   Y
  )
{
  return (unsigned int *)(unsigned long)Con->FbCpu + (unsigned long)Y * Con->Pitch + X;
}

/** The display engine does not snoop the CPU caches: push the written cells out (harmless when UC / WC). **/
static void
Flush (
  PS4_EARLY_CON  *Con,
  unsigned int   Row,
  unsigned int   Col0,
  unsigned int   Col1
  )
{
  unsigned int  Y;

  if (Col1 <= Col0) {
    return;
  }

  for (Y = Row * PS4_ECON_GLYPH_H; Y < (Row + 1) * PS4_ECON_GLYPH_H && Y < Con->Height; Y++) {
    unsigned char  *P   = (unsigned char *)Pixel (Con, Col0 * PS4_ECON_GLYPH_W, Y);
    unsigned char  *End = (unsigned char *)Pixel (Con, Col1 * PS4_ECON_GLYPH_W, Y);

    for (P = (unsigned char *)((unsigned long)P & ~63ul); P < End; P += 64) {
      __asm__ volatile ("clflush (%0)" : : "r" (P) : "memory");
    }
  }

  __asm__ volatile ("mfence" ::: "memory");
}

/** Bare bars over columns [Col0, Col1) of a text row. **/
static void
ClearCells (
  PS4_EARLY_CON  *Con,
  unsigned int   Row,
  unsigned int   Col0,
  unsigned int   Col1
  )
{
  unsigned int  Y;
  unsigned int  X;
  unsigned int  X0 = Col0 * PS4_ECON_GLYPH_W;
  unsigned int  X1 = Col1 * PS4_ECON_GLYPH_W;

  if (X1 > Con->Width) {
    X1 = Con->Width;
  }

  for (Y = Row * PS4_ECON_GLYPH_H; Y < (Row + 1) * PS4_ECON_GLYPH_H && Y < Con->Height; Y++) {
    unsigned int  *P = Pixel (Con, 0, Y);

    for (X = X0; X < X1; X++) {
      P[X] = BarColour (Con, X);
    }
  }
}

/** One cell, every pixel written once: Fg on the glyph, else Bg (Bg = ~0u: the bar darkened to a quarter). **/
static void
DrawGlyph (
  PS4_EARLY_CON  *Con,
  unsigned int   Col,
  unsigned int   Row,
  char           Ch,
  unsigned int   Fg,
  unsigned int   Bg
  )
{
  const unsigned char  *G;
  unsigned int         Y;
  unsigned int         X;
  unsigned int         X0 = Col * PS4_ECON_GLYPH_W;
  unsigned int         B[PS4_ECON_GLYPH_W];

  if ((Ch < 0x20) || (Ch > 0x7E)) {
    Ch = '?';
  }

  for (X = 0; X < PS4_ECON_GLYPH_W; X++) {
    B[X] = (Bg == ~0u) ? ((BarColour (Con, X0 + X) >> 2) & 0x3F3F3F) : Bg;
  }

  G = mPs4EconFont[Ch - 0x20];
  for (Y = 0; Y < PS4_ECON_GLYPH_H; Y++) {
    unsigned int  *P = Pixel (Con, X0, Row * PS4_ECON_GLYPH_H + Y);

    for (X = 0; X < PS4_ECON_GLYPH_W; X++) {
      P[X] = (G[Y] & (0x80 >> X)) ? Fg : B[X];
    }
  }
}

static void
NewLine (
  PS4_EARLY_CON  *Con
  )
{
  Con->Col = 0;
  Con->Lines++;
  if (++Con->Row >= Con->Rows) {
    Con->Row = Con->FirstLogRow;
  }

  // what this row showed one lap ago goes back to bare bars
  if (Con->RowCols[Con->Row] != 0) {
    ClearCells (Con, Con->Row, 0, Con->RowCols[Con->Row]);
    Flush (Con, Con->Row, 0, Con->RowCols[Con->Row]);
    Con->RowCols[Con->Row] = 0;
  }
}

void
Ps4EconSetup (
  PS4_EARLY_CON       *Con,
  unsigned long long  FbCpu,
  unsigned long long  FbMc,
  unsigned int        Width,
  unsigned int        Height,
  unsigned int        Pitch,
  const char          *Title
  )
{
  unsigned int  Row;
  unsigned int  I;

  Con->Enabled     = 0;
  Con->Signature   = PS4_EARLY_CON_SIGNATURE;
  Con->Version     = PS4_EARLY_CON_VERSION;
  Con->FbCpu       = FbCpu;
  Con->FbMc        = FbMc;
  Con->Width       = Width;
  Con->Height      = Height;
  Con->Pitch       = Pitch;
  Con->Cols        = Width / PS4_ECON_GLYPH_W;
  Con->Rows        = Height / PS4_ECON_GLYPH_H;
  if (Con->Rows > sizeof (Con->RowCols) / sizeof (Con->RowCols[0])) {
    Con->Rows = sizeof (Con->RowCols) / sizeof (Con->RowCols[0]);
  }

  Con->FirstLogRow = TITLE_ROWS;
  Con->Col         = 0;
  Con->Row         = TITLE_ROWS;
  Con->Lines       = 0;

  // Clear before scanout so no old VRAM contents or diagnostic bars flash.
  if (Title == 0) {
    for (Row = 0; Row < Height; Row++) {
      unsigned int  *P = Pixel (Con, 0, Row);

      for (I = 0; I < Width; I++) {
        P[I] = 0;
      }
    }

    for (Row = 0; Row * PS4_ECON_GLYPH_H < Height; Row++) {
      Flush (Con, Row, 0, Con->Cols);
    }

    return;
  }

  for (Row = 0; Row * PS4_ECON_GLYPH_H < Height; Row++) {
    ClearCells (Con, Row, 0, (Width + PS4_ECON_GLYPH_W - 1) / PS4_ECON_GLYPH_W);
    if (Row < sizeof (Con->RowCols) / sizeof (Con->RowCols[0])) {
      Con->RowCols[Row] = 0;
    }
  }

  for (I = 0; Title[I] != 0 && I + 2 < Con->Cols; I++) {
  }

  {
    unsigned int  Start = (Con->Cols - I) / 2;
    unsigned int  J;

    for (J = 0; J < I; J++) {
      DrawGlyph (Con, Start + J, 0, Title[J], 0xFFFFFF, 0x000000);
    }
  }

  for (Row = 0; Row * PS4_ECON_GLYPH_H < Height; Row++) {
    Flush (Con, Row, 0, Con->Cols);
  }

  Con->Enabled = 1;
}

void
Ps4EconWrite (
  PS4_EARLY_CON  *Con,
  const char     *Text,
  unsigned long  Length
  )
{
  unsigned long  I;
  unsigned int   Col0 = Con->Col;

  for (I = 0; I < Length && Con->Enabled == 1; I++) {
    char  Ch = Text[I];

    if ((Ch == '\n') || (Con->Col >= Con->Cols)) {
      Flush (Con, Con->Row, Col0, Con->Col);
      NewLine (Con);
      Col0 = 0;
      if (Ch == '\n') {
        continue;
      }
    }

    if ((Ch == '\r') || ((unsigned char)Ch < 0x20 && Ch != '\t')) {
      continue;
    }

    DrawGlyph (Con, Con->Col, Con->Row, Ch == '\t' ? ' ' : Ch, 0xFFFFFF, ~0u);
    Con->Col++;
    if (Con->Col > Con->RowCols[Con->Row]) {
      Con->RowCols[Con->Row] = (unsigned short)Con->Col;
    }
  }

  if (Con->Enabled == 1) {
    Flush (Con, Con->Row, Col0, Con->Col);
  }
}

/** A black screen with Lines[] centred on it, glyphs scaled by Scale (the warm-reboot / power-off notice). **/
void
Ps4EconMessage (
  unsigned long long  FbCpu,
  unsigned int        Width,
  unsigned int        Height,
  unsigned int        Pitch,
  const char *const   *Lines,
  unsigned int        Count,
  unsigned int        Scale
  )
{
  unsigned int  *Fb = (unsigned int *)(unsigned long)FbCpu;
  unsigned int  X;
  unsigned int  Y;
  unsigned int  L;
  unsigned int  LineH = (PS4_ECON_GLYPH_H + 6) * Scale;
  unsigned int  Top   = (Height > Count * LineH) ? (Height - Count * LineH) / 2 : 0;

  for (Y = 0; Y < Height; Y++) {
    for (X = 0; X < Width; X++) {
      Fb[(unsigned long)Y * Pitch + X] = 0;
    }
  }

  for (L = 0; L < Count; L++) {
    const char    *S = Lines[L];
    unsigned int  N  = 0;
    unsigned int  Sc = (L == 0) ? Scale : (Scale > 1 ? Scale - 1 : 1);   // first line larger
    unsigned int  X0;
    unsigned int  I;

    while (S[N] != 0) {
      N++;
    }

    X0 = (Width > N * PS4_ECON_GLYPH_W * Sc) ? (Width - N * PS4_ECON_GLYPH_W * Sc) / 2 : 0;
    for (I = 0; I < N; I++) {
      const unsigned char  *G = mPs4EconFont[((S[I] < 0x20) || (S[I] > 0x7E) ? '?' : S[I]) - 0x20];
      unsigned int         Gy;
      unsigned int         Gx;

      for (Gy = 0; Gy < PS4_ECON_GLYPH_H * Sc; Gy++) {
        for (Gx = 0; Gx < PS4_ECON_GLYPH_W * Sc; Gx++) {
          unsigned int  Px = X0 + I * PS4_ECON_GLYPH_W * Sc + Gx;
          unsigned int  Py = Top + L * LineH + Gy;

          if ((Px < Width) && (Py < Height) && (G[Gy / Sc] & (0x80 >> (Gx / Sc)))) {
            Fb[(unsigned long)Py * Pitch + Px] = (L == 0) ? 0xFFFFFF : 0xB0B0B0;
          }
        }
      }
    }
  }

  for (Y = 0; Y < Height; Y++) {
    unsigned char  *P = (unsigned char *)&Fb[(unsigned long)Y * Pitch];
    unsigned char  *E = P + Width * 4;

    for ( ; P < E; P += 64) {
      __asm__ volatile ("clflush (%0)" : : "r" (P) : "memory");
    }
  }

  __asm__ volatile ("mfence" ::: "memory");
}

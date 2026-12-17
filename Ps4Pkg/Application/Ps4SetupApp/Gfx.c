/** @file
  Ps4SetupApp: software renderer on a back buffer, flushed to GOP.

  Text: anti-aliased glyphs of Noto Sans CJK JP pre-rasterized by
  tools/mkfont.py (FontData.h) at the sizes of the WinUI type ramp, with
  proportional advances and kerning; coverage is blended onto the buffer.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Ps4Setup.h"
#include "FontData.h"

UINT32  gW, gH, gS;

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL   *mGop;
STATIC EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *mBuf;
STATIC UINT32                         mPitch;     // pixels per row in mBuf

EFI_STATUS
GfxInit (
  VOID
  )
{
  EFI_STATUS  Status;

  Status = gBS->HandleProtocol (gST->ConsoleOutHandle, &gEfiGraphicsOutputProtocolGuid, (VOID **)&mGop);
  if (EFI_ERROR (Status)) {
    Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mGop);
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  gW     = mGop->Mode->Info->HorizontalResolution;
  gH     = mGop->Mode->Info->VerticalResolution;
  mPitch = gW;
  gS     = (gW >= 1600) ? 2 : 1;
  mBuf   = AllocateZeroPool ((UINTN)gW * gH * sizeof (*mBuf));
  if (mBuf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  return EFI_SUCCESS;
}

VOID
GfxFini (
  VOID
  )
{
  if (mBuf != NULL) {
    FreePool (mBuf);
    mBuf = NULL;
  }
}

VOID
GfxFlush (
  VOID
  )
{
  mGop->Blt (mGop, mBuf, EfiBltBufferToVideo, 0, 0, 0, 0, gW, gH, 0);
}

RGB
GfxMix (
  RGB    A,
  RGB    B,
  UINT8  T
  )
{
  UINT32  R, G, Bl;

  R  = (((A >> 16) & 0xFF) * (255 - T) + ((B >> 16) & 0xFF) * T) / 255;
  G  = (((A >> 8) & 0xFF) * (255 - T) + ((B >> 8) & 0xFF) * T) / 255;
  Bl = ((A & 0xFF) * (255 - T) + (B & 0xFF) * T) / 255;
  return (R << 16) | (G << 8) | Bl;
}

STATIC
inline
VOID
Put (
  INT32  X,
  INT32  Y,
  RGB    C,
  UINT8  A
  )
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *P;

  if ((X < 0) || (Y < 0) || ((UINT32)X >= gW) || ((UINT32)Y >= gH)) {
    return;
  }

  P = &mBuf[(UINTN)Y * mPitch + X];
  if (A == 255) {
    P->Red   = (UINT8)(C >> 16);
    P->Green = (UINT8)(C >> 8);
    P->Blue  = (UINT8)C;
  } else if (A != 0) {
    P->Red   = (UINT8)((P->Red * (255 - A) + ((C >> 16) & 0xFF) * A) / 255);
    P->Green = (UINT8)((P->Green * (255 - A) + ((C >> 8) & 0xFF) * A) / 255);
    P->Blue  = (UINT8)((P->Blue * (255 - A) + (C & 0xFF) * A) / 255);
  }
}

STATIC
VOID
Span (
  INT32  X0,
  INT32  X1,
  INT32  Y,
  RGB    C,
  UINT8  A
  )
{
  INT32                          X;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *P;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Px;

  if ((Y < 0) || ((UINT32)Y >= gH)) {
    return;
  }

  if (X0 < 0) {
    X0 = 0;
  }

  if (X1 > (INT32)gW) {
    X1 = (INT32)gW;
  }

  if (X0 >= X1) {
    return;
  }

  P = &mBuf[(UINTN)Y * mPitch + X0];
  if (A == 255) {
    Px.Red      = (UINT8)(C >> 16);
    Px.Green    = (UINT8)(C >> 8);
    Px.Blue     = (UINT8)C;
    Px.Reserved = 0;
    for (X = X0; X < X1; X++) {
      *P++ = Px;
    }
  } else {
    for (X = X0; X < X1; X++) {
      Put (X, Y, C, A);
    }
  }
}

VOID
GfxFill (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  RGB    C
  )
{
  GfxBlend (X, Y, W, H, C, 255);
}

VOID
GfxBlend (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  RGB    C,
  UINT8  A
  )
{
  INT32  Row;

  for (Row = Y; Row < Y + H; Row++) {
    Span (X, X + W, Row, C, A);
  }
}

VOID
GfxGradientV (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  RGB    Top,
  RGB    Bottom
  )
{
  INT32  Row;

  for (Row = 0; Row < H; Row++) {
    Span (X, X + W, Y + Row, GfxMix (Top, Bottom, (UINT8)((Row * 255) / (H > 1 ? H - 1 : 1))), 255);
  }
}

VOID
GfxGradientH (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  RGB    Left,
  RGB    Right,
  UINT8  A0,
  UINT8  A1
  )
{
  INT32  Col, Row;
  RGB    C;
  UINT8  A;

  for (Col = 0; Col < W; Col++) {
    C = GfxMix (Left, Right, (UINT8)((Col * 255) / (W > 1 ? W - 1 : 1)));
    A = (UINT8)(A0 + ((INT32)A1 - A0) * Col / (W > 1 ? W - 1 : 1));
    for (Row = Y; Row < Y + H; Row++) {
      Put (X + Col, Row, C, A);
    }
  }
}

VOID
GfxFrame (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  RGB    C,
  INT32  T
  )
{
  GfxFill (X, Y, W, T, C);
  GfxFill (X, Y + H - T, W, T, C);
  GfxFill (X, Y, T, H, C);
  GfxFill (X + W - T, Y, T, H, C);
}

VOID
GfxPanel (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  INT32  Cut,
  RGB    Fill,
  UINT8  A,
  RGB    Border
  )
{
  INT32  Row, L, R;

  for (Row = 0; Row < H; Row++) {
    L = (Row < Cut) ? Cut - Row : 0;
    R = (Row >= H - Cut) ? Row - (H - Cut) + 1 : 0;
    Span (X + L, X + W - R, Y + Row, Fill, A);
    // outline: the two ends of the span, and the full top / bottom rows
    if ((Row == 0) || (Row == H - 1)) {
      Span (X + L, X + W - R, Y + Row, Border, 255);
    } else {
      Put (X + L, Y + Row, Border, 255);
      Put (X + W - R - 1, Y + Row, Border, 255);
    }
  }
}

VOID
GfxSlant (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  INT32  Slant,
  RGB    C,
  UINT8  A
  )
{
  INT32  Row, Off;

  for (Row = 0; Row < H; Row++) {
    Off = Slant * (H - 1 - Row) / (H > 1 ? H - 1 : 1);
    Span (X + Off, X + Off + W, Y + Row, C, A);
  }
}

VOID
GfxScanlines (
  VOID
  )
{
  UINT32  Row;

  for (Row = 0; Row < gH; Row += 3) {
    Span (0, (INT32)gW, (INT32)Row, 0x000000, 18);
  }
}


//
// rounded rectangles, 4x4 supersampled at the corners
//
STATIC
BOOLEAN
InRound (
  INT32  Sx,      // sample position in 1/4 px, relative to the rect
  INT32  Sy,
  INT32  W4,
  INT32  H4,
  INT32  R4
  )
{
  INT32  Cx, Cy;

  if ((Sx < 0) || (Sy < 0) || (Sx >= W4) || (Sy >= H4)) {
    return FALSE;
  }

  if (R4 <= 0) {
    return TRUE;
  }

  Cx = (Sx < R4) ? R4 : ((Sx >= W4 - R4) ? W4 - R4 : Sx);
  Cy = (Sy < R4) ? R4 : ((Sy >= H4 - R4) ? H4 - R4 : Sy);
  return (Sx - Cx) * (Sx - Cx) + (Sy - Cy) * (Sy - Cy) <= R4 * R4;
}

VOID
GfxRound (
  INT32  X,
  INT32  Y,
  INT32  W,
  INT32  H,
  INT32  R,
  RGB    Fill,
  UINT8  FillA,
  RGB    Stroke,
  INT32  T
  )
{
  INT32  Row, Col, Sx, Sy, Out, In, Ri;
  BOOLEAN Corner;

  if ((W <= 0) || (H <= 0)) {
    return;
  }

  if (R * 2 > W) {
    R = W / 2;
  }

  if (R * 2 > H) {
    R = H / 2;
  }

  Ri = (R > T) ? R - T : 0;
  for (Row = 0; Row < H; Row++) {
    Corner = (Row < R) || (Row >= H - R);
    if (!Corner) {
      // straight part: stroke | fill | stroke
      if (T > 0) {
        Span (X, X + T, Y + Row, Stroke, 255);
        Span (X + W - T, X + W, Y + Row, Stroke, 255);
      }

      if (FillA != 0) {
        Span (X + T, X + W - T, Y + Row, Fill, FillA);
      }

      continue;
    }

    for (Col = 0; Col < W; Col++) {
      if ((Col >= R) && (Col < W - R)) {
        if ((Row < T) || (Row >= H - T)) {
          Put (X + Col, Y + Row, Stroke, 255);
        } else if (FillA != 0) {
          Put (X + Col, Y + Row, Fill, FillA);
        }

        continue;
      }

      Out = In = 0;
      for (Sy = 0; Sy < 4; Sy++) {
        for (Sx = 0; Sx < 4; Sx++) {
          if (InRound (Col * 4 + Sx, Row * 4 + Sy, W * 4, H * 4, R * 4)) {
            Out++;
            if ((T == 0) || InRound ((Col - T) * 4 + Sx, (Row - T) * 4 + Sy, (W - 2 * T) * 4, (H - 2 * T) * 4, Ri * 4)) {
              In++;
            }
          }
        }
      }

      if ((FillA != 0) && (In != 0)) {
        Put (X + Col, Y + Row, Fill, (UINT8)(FillA * In / 16));
      }

      if ((T > 0) && (Out > In)) {
        Put (X + Col, Y + Row, Stroke, (UINT8)(255 * (Out - In) / 16));
      }
    }
  }
}

//
// ---------------------------------------------------------------- text
//
STATIC
CONST FONT_FACE *
Face (
  UINT32  Font
  )
{
  return &mFaces[(Font < ARRAY_SIZE (mFaces)) ? Font : FontBody];
}

STATIC
CONST FONT_GLYPH *
FindGlyph (
  CONST FONT_FACE  *F,
  CHAR16           C
  )
{
  UINTN  Lo, Hi, Mid;

  Lo = 0;
  Hi = F->Count;
  while (Lo < Hi) {
    Mid = (Lo + Hi) / 2;
    if (F->Glyphs[Mid].Cp == C) {
      return &F->Glyphs[Mid];
    }

    if (F->Glyphs[Mid].Cp < C) {
      Lo = Mid + 1;
    } else {
      Hi = Mid;
    }
  }

  return NULL;
}

STATIC
INT32
Kern (
  CONST FONT_FACE  *F,
  CHAR16           A,
  CHAR16           B
  )
{
  UINT32  Key;
  UINTN   Lo, Hi, Mid;

  if ((A > 0x7E) || (B > 0x7E)) {
    return 0;
  }

  Key = ((UINT32)A << 16) | B;
  Lo  = 0;
  Hi  = F->KernCount;
  while (Lo < Hi) {
    Mid = (Lo + Hi) / 2;
    if (F->Kern[Mid].Pair == Key) {
      return F->Kern[Mid].K;
    }

    if (F->Kern[Mid].Pair < Key) {
      Lo = Mid + 1;
    } else {
      Hi = Mid;
    }
  }

  return 0;
}

STATIC
CONST FONT_GLYPH *
GlyphOf (
  CONST FONT_FACE  *F,
  CHAR16           C
  )
{
  CONST FONT_GLYPH  *G;

  G = FindGlyph (F, C);
  if ((G == NULL) && (F != &mFaces[FontBody])) {
    return NULL;
  }

  return (G != NULL) ? G : FindGlyph (F, L'?');
}

UINT32
GfxCharH (
  UINT32  Font
  )
{
  return Face (Font)->Line;
}

UINT32
GfxCharW (
  UINT32  Font
  )
{
  return Face (Font)->Px / 2;
}

INT32
GfxCharWidth (
  UINT32  Font,
  CHAR16  C,
  CHAR16  Next
  )
{
  CONST FONT_FACE   *F;
  CONST FONT_GLYPH  *G;

  F = Face (Font);
  G = FindGlyph (F, C);
  if (G == NULL) {
    // not in this face (e.g. a kanji in the title face): use the body face
    G = FindGlyph (&mFaces[FontBody], C);
    if (G == NULL) {
      return F->Px / 2;
    }

    return G->Adv * F->Px / mFaces[FontBody].Px;
  }

  return G->Adv + Kern (F, C, Next);
}

INT32
GfxTextWidth (
  UINT32        Font,
  CONST CHAR16  *S
  )
{
  INT32  W;

  for (W = 0; *S != 0; S++) {
    W += GfxCharWidth (Font, S[0], S[1]);
  }

  return W;
}

STATIC
VOID
DrawGlyph (
  INT32             X,
  INT32             Y,
  CONST FONT_FACE   *F,
  CONST FONT_GLYPH  *G,
  RGB               C,
  UINT8             A
  )
{
  CONST UINT8  *M;
  INT32        Gx, Gy;

  M = F->Bits + G->Off;
  for (Gy = 0; Gy < G->H; Gy++) {
    for (Gx = 0; Gx < G->W; Gx++) {
      if (M[Gy * G->W + Gx] != 0) {
        Put (X + G->Ox + Gx, Y + G->Oy + Gy, C, (UINT8)((M[Gy * G->W + Gx] * A + 127) / 255));
      }
    }
  }
}

INT32
GfxTextA (
  INT32         X,
  INT32         Y,
  UINT32        Font,
  RGB           C,
  UINT8         A,
  CONST CHAR16  *S
  )
{
  CONST FONT_FACE   *F;
  CONST FONT_GLYPH  *G;
  INT32             X0;

  F  = Face (Font);
  X0 = X;
  for ( ; *S != 0; S++) {
    G = FindGlyph (F, *S);
    if (G != NULL) {
      DrawGlyph (X, Y, F, G, C, A);
    } else if ((G = GlyphOf (&mFaces[FontBody], *S)) != NULL) {
      // missing in a size-limited face: body glyph, vertically centred
      DrawGlyph (X, Y + (F->Ascent - mFaces[FontBody].Ascent), &mFaces[FontBody], G, C, A);
    }

    X += GfxCharWidth (Font, S[0], S[1]);
  }

  return X - X0;
}

INT32
GfxText (
  INT32         X,
  INT32         Y,
  UINT32        Font,
  RGB           C,
  CONST CHAR16  *S
  )
{
  return GfxTextA (X, Y, Font, C, 255, S);
}

INT32
GfxTextBold (
  INT32         X,
  INT32         Y,
  UINT32        Font,
  RGB           C,
  CONST CHAR16  *S
  )
{
  // the strong weight is a face of its own; title and subtitle are Medium already
  return GfxText (X, Y, ((Font == FontBody) || (Font == FontCaption)) ? FontBodyStrong : Font, C, S);
}

VOID
GfxBlitArgb (
  INT32         X,
  INT32         Y,
  INT32         W,
  INT32         H,
  CONST UINT32  *Px
  )
{
  INT32   Row, Col;
  UINT32  P;

  for (Row = 0; Row < H; Row++) {
    for (Col = 0; Col < W; Col++) {
      P = Px[Row * W + Col];
      if ((P >> 24) != 0) {
        Put (X + Col, Y + Row, P & 0xFFFFFF, (UINT8)(P >> 24));
      }
    }
  }
}

/**
  Top of the line box that puts the text's optical centre (the middle of
  the cap height) on CenterY.  Centering the whole line box instead leaves
  text visibly low: Noto's box has a tall ascent for CJK.
**/
INT32
GfxTextTop (
  UINT32  Font,
  INT32   CenterY
  )
{
  CONST FONT_FACE  *F;

  F = Face (Font);
  return CenterY - (F->Ascent - (F->Px * 36) / 100);
}

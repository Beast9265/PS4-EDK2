/** @file
  Draw the 60 Hz mark over interpolated colour keyframes. No floating point,
  file system, codec or per-frame allocations are needed at boot.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include "Satin.h"
#include "LogoData.h"

#define GRID_W  61
#define GRID_H  37
#define STEP_X  32
#define STEP_Y  30

STATIC_ASSERT (MARK_SIZE * MARK_SIZE == ARRAY_SIZE (((SATIN_STATE *)0)->Mark), "Wrong logo size");
STATIC_ASSERT (ARRAY_SIZE (mOffsets) == LAST_MARK + 2, "Missing logo frames");
STATIC_ASSERT (sizeof (mFields) == (STILL_FRAME - FIRST_FIELD) / 2 * GRID_W * GRID_H * 3, "Missing colour fields");
STATIC_ASSERT (SPLASH_WIDTH == (GRID_W - 1) * STEP_X, "Wrong width");
STATIC_ASSERT (SPLASH_HEIGHT == (GRID_H - 1) * STEP_Y, "Wrong height");

// Three 16-bit lanes, with five fractional bits after vertical interpolation.
STATIC
UINT64
Sample (
  CONST UINT8  *Bgr
  )
{
  return Bgr[0] | ((UINT64)Bgr[1] << 16) | ((UINT64)Bgr[2] << 32);
}

// X64 SSE2 processes four BGRX pixels at a time. The gradient varies slowly,
// but grain remains independent at full resolution. Precompute signed noise
// as two saturated byte operations so no channel can wrap near black.
typedef UINT32 QUAD __attribute__((vector_size(16), aligned(1), may_alias));
typedef struct {
  QUAD  Add;
  QUAD  Sub;
} GRAIN;

STATIC GRAIN    mGrain[17][256];
STATIC BOOLEAN  mReady;

STATIC
VOID
InitGrain (
  VOID
  )
{
  UINT32  Seed, Level, Pattern, I;
  INT32   N;

  for (Level = 0; Level <= 16; ++Level) {
    Seed = 0x9E3779B9U;
    for (Pattern = 0; Pattern < 256; ++Pattern) {
      for (I = 0; I < 4; ++I) {
        Seed = Seed * 1664525U + 1013904223U;
        N = (INT32)(Seed >> 28) - (INT32)((Seed >> 16) & 15);
        N = N * (INT32)Level / 16;
        mGrain[Level][Pattern].Add[I] = MAX (N, 0) * 0x010101U;
        mGrain[Level][Pattern].Sub[I] = MAX (-N, 0) * 0x010101U;
      }
    }
  }

  mReady = TRUE;
}

STATIC
__attribute__((target("sse2")))
VOID
Background (
  UINT32  *Pixels,
  UINT32  Tick
  )
{
  CONST UINT8  *Grid, *Cell;
  UINTN        X, Y, I, Weight;
  UINT64       Row[GRID_W];
  UINT64       V, Step, Top, Bottom;
  UINT32       Random;
  UINT32       B, G, R, Colour, Level;
  CONST GRAIN  *Grain;
  QUAD         Quad;

  Grid = mFields + (Tick / 2) * GRID_W * GRID_H * 3;
  for (Y = 0; Y < SPLASH_HEIGHT; ++Y) {
    Weight = ((Y % STEP_Y) * 32 + STEP_Y / 2) / STEP_Y;
    for (X = 0; X < GRID_W; ++X) {
      Cell   = Grid + X * 3;
      Top    = Sample (Cell);
      Bottom = Sample (Cell + GRID_W * 3);
      if (((Tick & 1) != 0) && (Tick + 1 < STILL_FRAME - FIRST_FIELD)) {
        // Odd ticks sit halfway between samples. Interpolate before
        // expanding the grid to avoid storing another 35 full fields.
        Cell  += GRID_W * GRID_H * 3;
        Top    = ((Top + Sample (Cell)) >> 1) & 0xFF00FF00FFULL;
        Bottom = ((Bottom + Sample (Cell + GRID_W * 3)) >> 1) & 0xFF00FF00FFULL;
      }

      Row[X] = Top * (32 - Weight) + Bottom * Weight;
    }

    // Keep most of the film grain stable from frame to frame.
    Random = 0x9E3779B9U * (UINT32)(Y + 1);
    for (X = 0; X < GRID_W - 1; ++X) {
      V = Row[X] + 0x001000100010ULL;
      // Adding 256 per lane prevents borrow between packed channels.
      Step = ((Row[X + 1] + 0x201020102010ULL - Row[X]) >> 5);
      Step = (Step & 0x03FF03FF03FFULL) - 0x010001000100ULL;
      V += Step;
      for (I = 0; I < STEP_X; I += 4) {
        B = MIN ((UINT32)((V >> 5) & 0x7FF), 255U);
        G = MIN ((UINT32)((V >> 21) & 0x7FF), 255U);
        R = MIN ((UINT32)((V >> 37) & 0x7FF), 255U);
        Colour = B | (G << 8) | (R << 16);
        Level  = MIN ((B + G + R + 8) >> 4, 16U);
        Random = Random * 1664525U + 1013904223U;
        Grain  = &mGrain[Level][Random >> 24];
        Quad   = (QUAD){ Colour, Colour, Colour, Colour };
        __asm__ ("paddusb %1, %0; psubusb %2, %0"
                 : "+&x" (Quad) : "x" (Grain->Add), "x" (Grain->Sub));
        *(QUAD *)Pixels = Quad;
        Pixels += 4;
        V += Step * 4;
      }
    }

    if (Y % STEP_Y == STEP_Y - 1) {
      Grid += GRID_W * 3;
    }
  }
}

VOID
SatinRender (
  IN OUT SATIN_STATE  *State,
  OUT UINT32          *Pixels,
  IN UINT32           Frame
  )
{
  CONST UINT8        *P, *End;
  CONST SATIN_PIXEL  *Src;
  UINT32             *Dst;
  UINT32             Index, A, Light, Back;
  UINTN              X, Y, Bytes;

  if (!mReady) {
    InitGrain ();
  }

  // Consume skipped deltas too. Each run starts with a 24-bit pixel
  // offset, followed by the number of two-byte coverage samples.
  while ((State->Next <= Frame) && (State->Next <= LAST_MARK)) {
    P   = mChanges + mOffsets[State->Next];
    End = mChanges + mOffsets[++State->Next];
    while (P < End) {
      Index = P[0] | (P[1] << 8) | (P[2] << 16);
      Bytes = P[3] * sizeof (SATIN_PIXEL);
      CopyMem (&State->Mark[Index], P + 4, Bytes);
      P += 4 + Bytes;
    }
  }

  if ((Frame >= FIRST_FIELD) && (Frame < STILL_FRAME)) {
    Background (Pixels, Frame - FIRST_FIELD);
  } else {
    ZeroMem (Pixels, SPLASH_WIDTH * SPLASH_HEIGHT * sizeof (*Pixels));
  }

  Src = State->Mark;
  for (Y = 0; Y < MARK_SIZE; ++Y) {
    Dst = Pixels + ((SPLASH_HEIGHT - MARK_SIZE) / 2 + Y) * SPLASH_WIDTH + (SPLASH_WIDTH - MARK_SIZE) / 2;
    for (X = 0; X < MARK_SIZE; ++X, ++Src, ++Dst) {
      A = Src->Alpha;
      if (A == 0) {
        continue;
      }

      // The moving stroke brightens from grey to the final white.
      Light = A * 250 - Src->Shade * 90;
      Back  = 255 - A;
      *Dst  = ((Light + (*Dst & 255) * Back + 127) / 255) |
              (((Light + ((*Dst >> 8) & 255) * Back + 127) / 255) << 8) |
              (((Light + ((*Dst >> 16) & 255) * Back + 127) / 255) << 16);
    }
  }
}

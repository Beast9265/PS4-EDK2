/** @file
  Integer-only compositor for the 42EDK II boot splash.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#ifndef PS4_SATIN_H_
#define PS4_SATIN_H_

#define SPLASH_WIDTH    1920
#define SPLASH_HEIGHT   1080
#define SPLASH_FPS      60
#define FIRST_FIELD     88
#define STILL_FRAME     158

typedef struct {
  UINT8  Alpha;
  UINT8  Shade;
} SATIN_PIXEL;

typedef struct {
  SATIN_PIXEL  Mark[306 * 306];
  UINT32       Next;
} SATIN_STATE;

VOID
SatinRender (
  IN OUT SATIN_STATE  *State,
  OUT UINT32          *Pixels,
  IN UINT32           Frame
  );

#endif

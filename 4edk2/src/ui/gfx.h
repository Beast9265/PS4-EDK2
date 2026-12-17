// 42EDK II UI - software rasteriser: anti-aliased shapes and TrueType text
// into a 32-bit X8R8G8B8 buffer (the VideoOut A8R8G8B8 layout).
#pragma once
#include <stdint.h>
#include <string>
#include <vector>
#include <unordered_map>

struct Col {
  uint8_t r, g, b, a;
};
static inline Col Rgb (uint32_t rgb, uint8_t a = 255)
{
  Col c = { (uint8_t)(rgb >> 16), (uint8_t)(rgb >> 8), (uint8_t)rgb, a };
  return c;
}
static inline Col WithA (Col c, float a)
{
  c.a = (uint8_t)(c.a * (a < 0 ? 0 : a > 1 ? 1 : a));
  return c;
}
Col Mix (Col a, Col b, float t);

struct Canvas {
  uint32_t *px     = nullptr;
  int       w      = 0, h = 0, stride = 0;
  int       cx0    = 0, cy0 = 0, cx1 = 0, cy1 = 0;   // clip, exclusive end
  float     alpha  = 1.0f;                          // global opacity (fades)

  void Init (uint32_t *p, int W, int H) { px = p; w = W; h = H; stride = W; ResetClip(); }
  void ResetClip () { cx0 = 0; cy0 = 0; cx1 = w; cy1 = h; }
  void Clip (float x, float y, float W, float H);   // intersects with the current clip

  inline void Blend (int x, int y, Col c, int cov)  // cov 0..256
  {
    uint32_t *d = &px[y * stride + x];
    int a = (c.a * cov) >> 8;
    a = (int)(a * alpha);
    if (a <= 0) return;
    if (a >= 255) { *d = 0x80000000u | (c.r << 16) | (c.g << 8) | c.b; return; }
    uint32_t v = *d;
    int r = (v >> 16) & 255, g = (v >> 8) & 255, b = v & 255;
    r += ((c.r - r) * a) >> 8;
    g += ((c.g - g) * a) >> 8;
    b += ((c.b - b) * a) >> 8;
    *d = 0x80000000u | (r << 16) | (g << 8) | b;
  }

  void Fill (Col c);
  void FillRect (float x, float y, float W, float H, Col c);
  void FillRound (float x, float y, float W, float H, float r, Col c);
  void StrokeRound (float x, float y, float W, float H, float r, float t, Col c);
  void Shadow (float x, float y, float W, float H, float r, float blur, Col c);
  void GradientRound (float x, float y, float W, float H, float r, Col c0, Col c1, bool horizontal);
  void Line (float x0, float y0, float x1, float y1, float t, Col c);
  void Disc (float cx, float cy, float r, Col c);
  void Ring (float cx, float cy, float r, float t, Col c, float a0 = 0, float a1 = 6.2832f);
  void Triangle (float x0, float y0, float x1, float y1, float x2, float y2, Col c);
};

// ---------------------------------------------------------------- text

class Font {
public:
  bool Load (const char *path);
  bool LoadMem (std::vector<uint8_t> &&bytes);
  bool Ok () const { return ok_; }

  float Ascent (int px);
  float LineHeight (int px);
  float Measure (const char *utf8, int px);
  // Draws at (x, top); returns the advance.
  float Draw (Canvas &c, float x, float top, const char *utf8, int px, Col col);
  // One glyph with its em box (px high) centred on (cx, cy): icon fonts.
  void  DrawCentered (Canvas &c, uint32_t cp, float cx, float cy, int px, Col col);
  bool  Has (uint32_t cp);

private:
  struct Glyph {
    int                  w, h, xo, yo;
    float                adv;
    std::vector<uint8_t> bm;
  };
  const Glyph &Get (uint32_t cp, int px);

  bool                                ok_ = false;
  std::vector<uint8_t>                data_;
  std::vector<uint8_t>                info_;      // stbtt_fontinfo storage
  std::unordered_map<uint64_t, Glyph> cache_;
};

uint32_t Utf8Next (const char *&s);

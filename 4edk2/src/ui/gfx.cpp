// 42EDK II UI - software rasteriser (see gfx.h)
#include "gfx.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <stb/stb_truetype.h>

static inline float Clamp01 (float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }
static inline int   Cov (float v) { return (int)(Clamp01(v) * 256.0f + 0.5f); }

Col Mix (Col a, Col b, float t)
{
  t = Clamp01(t);
  Col c = { (uint8_t)(a.r + (b.r - a.r) * t), (uint8_t)(a.g + (b.g - a.g) * t),
            (uint8_t)(a.b + (b.b - a.b) * t), (uint8_t)(a.a + (b.a - a.a) * t) };
  return c;
}

void Canvas::Clip (float x, float y, float W, float H)
{
  int x0 = (int)floorf(x), y0 = (int)floorf(y), x1 = (int)ceilf(x + W), y1 = (int)ceilf(y + H);
  if (x0 > cx0) cx0 = x0;
  if (y0 > cy0) cy0 = y0;
  if (x1 < cx1) cx1 = x1;
  if (y1 < cy1) cy1 = y1;
  if (cx1 < cx0) cx1 = cx0;
  if (cy1 < cy0) cy1 = cy0;
}

void Canvas::Fill (Col c)
{
  uint32_t v = 0x80000000u | (c.r << 16) | (c.g << 8) | c.b;
  for (int y = cy0; y < cy1; y++) {
    uint32_t *d = &px[y * stride];
    for (int x = cx0; x < cx1; x++) d[x] = v;
  }
}

// Signed distance to a rounded box (centre cx,cy; half extents hx,hy; radius r)
static inline float RoundBoxSd (float px, float py, float cx, float cy, float hx, float hy, float r)
{
  float qx = fabsf(px - cx) - (hx - r);
  float qy = fabsf(py - cy) - (hy - r);
  float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
  float in = qx > qy ? qx : qy;
  return sqrtf(ox * ox + oy * oy) + (in < 0 ? in : 0) - r;
}

// One row [xa, xb) with the same coverage: the alpha is worked out once, opaque spans are plain stores.
static inline void Span (Canvas &cv, int py, int xa, int xb, Col c, int cov)
{
  if (xa >= xb || cov <= 0) return;
  int a = (int)(((c.a * cov) >> 8) * cv.alpha);
  if (a <= 0) return;
  uint32_t *d = &cv.px[py * cv.stride + xa], *e = d + (xb - xa);
  if (a >= 255) {
    uint32_t v = 0x80000000u | (c.r << 16) | (c.g << 8) | c.b;
    while (d < e) *d++ = v;
    return;
  }
  // both colour pairs at once: (dst * (256 - a) + src * a) >> 8 on 00RR00BB and 0000GG00
  uint32_t ia = 256 - a, srb = ((c.r << 16) | c.b) * a, sg = (c.g << 8) * a;
  for (; d < e; d++) {
    uint32_t v = *d;
    *d = 0x80000000u | ((((v & 0xFF00FF) * ia + srb) >> 8) & 0xFF00FF) | ((((v & 0x00FF00) * ia + sg) >> 8) & 0x00FF00);
  }
}

// Generic rounded-box raster.  Coverage is worked out per pixel only in the
// four corner zones and the left/right borders; between them a row has one
// coverage (the top/bottom border rows) or is solid (the inside).  'band' is
// how far from the outline the coverage is not constant.
template <typename F>
static void RasterBox (Canvas &cv, float x, float y, float W, float H, float r, float band, F covAt, Col c, bool hollow)
{
  int x0 = (int)floorf(x), y0 = (int)floorf(y), x1 = (int)ceilf(x + W), y1 = (int)ceilf(y + H);
  if (x0 < cv.cx0) x0 = cv.cx0;
  if (y0 < cv.cy0) y0 = cv.cy0;
  if (x1 > cv.cx1) x1 = cv.cx1;
  if (y1 > cv.cy1) y1 = cv.cy1;
  if (x0 >= x1 || y0 >= y1) return;
  float edge = (r > band ? r : band) + 1.5f;
  int   l = (int)ceilf(x + edge), rr = (int)floorf(x + W - edge);     // [l, rr): pixel centres clear of the corners
  if (l < x0) l = x0;
  if (rr > x1) rr = x1;
  if (rr < l) { l = x1; rr = x1; }                                    // too narrow: everything per pixel
  float midx = x + W * 0.5f, midy = y + H * 0.5f;
  // Away from the corners the left and right borders have one coverage per column: worked out once.
  enum { COLS = 160 };
  int16_t lc[COLS], rc[COLS];
  int     nl = l - x0, nr = x1 - rr;
  bool    cols = nl <= COLS && nr <= COLS && H > 2 * edge;
  if (cols) {
    for (int i = 0; i < nl; i++) lc[i] = (int16_t)Cov(covAt(x0 + i + 0.5f, midy));
    for (int i = 0; i < nr; i++) rc[i] = (int16_t)Cov(covAt(rr + i + 0.5f, midy));
  }
  for (int py = y0; py < y1; py++) {
    float fy = py + 0.5f;
    bool  rowEdge = (fy < y + edge) || (fy > y + H - edge);
    if (!rowEdge && cols) {
      for (int i = 0; i < nl; i++) if (lc[i] > 0) cv.Blend(x0 + i, py, c, lc[i]);
      if (!hollow) Span(cv, py, l, rr, c, 256);
      for (int i = 0; i < nr; i++) if (rc[i] > 0) cv.Blend(rr + i, py, c, rc[i]);
      continue;
    }
    for (int px = x0; px < l; px++) {
      int cov = Cov(covAt(px + 0.5f, fy));
      if (cov > 0) cv.Blend(px, py, c, cov);
    }
    if (rowEdge) Span(cv, py, l, rr, c, Cov(covAt(midx, fy)));
    else if (!hollow) Span(cv, py, l, rr, c, 256);
    for (int px = rr; px < x1; px++) {
      int cov = Cov(covAt(px + 0.5f, fy));
      if (cov > 0) cv.Blend(px, py, c, cov);
    }
  }
}

void Canvas::FillRect (float x, float y, float W, float H, Col c)
{
  FillRound(x, y, W, H, 0, c);
}

void Canvas::FillRound (float x, float y, float W, float H, float r, Col c)
{
  if (W <= 0 || H <= 0) return;
  if (r > W / 2) r = W / 2;
  if (r > H / 2) r = H / 2;
  float cx = x + W / 2, cy = y + H / 2, hx = W / 2, hy = H / 2;
  RasterBox(*this, x, y, W, H, r, 1, [&](float px, float py) {
    return 0.5f - RoundBoxSd(px, py, cx, cy, hx, hy, r);
  }, c, false);
}

void Canvas::StrokeRound (float x, float y, float W, float H, float r, float t, Col c)
{
  if (W <= 0 || H <= 0) return;
  if (r > W / 2) r = W / 2;
  if (r > H / 2) r = H / 2;
  float cx = x + W / 2, cy = y + H / 2, hx = W / 2, hy = H / 2;
  float ir = r - t > 0 ? r - t : 0;
  RasterBox(*this, x, y, W, H, r, t + 1, [&](float px, float py) {
    float o = Clamp01(0.5f - RoundBoxSd(px, py, cx, cy, hx, hy, r));
    float i = Clamp01(0.5f - RoundBoxSd(px, py, cx, cy, hx - t, hy - t, ir));
    return o - i;
  }, c, true);
}

void Canvas::Shadow (float x, float y, float W, float H, float r, float blur, Col c)
{
  float cx = x + W / 2, cy = y + H / 2, hx = W / 2, hy = H / 2;
  RasterBox(*this, x - blur, y - blur, W + 2 * blur, H + 2 * blur, r + blur, blur * 2, [&](float px, float py) {
    float d = RoundBoxSd(px, py, cx, cy, hx, hy, r);
    float t = Clamp01((d + blur * 0.3f) / (blur * 1.3f));
    float a = 1 - t;
    return a * a * (3 - 2 * a);
  }, c, false);
}

void Canvas::GradientRound (float x, float y, float W, float H, float r, Col c0, Col c1, bool horizontal)
{
  // row/column strips through a clip: cheap and exact enough
  int sx0 = cx0, sy0 = cy0, sx1 = cx1, sy1 = cy1;
  int n = (int)ceilf(horizontal ? W : H);
  int step = 4;
  for (int i = 0; i < n; i += step) {
    Col c = Mix(c0, c1, (i + step * 0.5f) / (float)n);
    if (horizontal) Clip(x + i, y, step, H);
    else Clip(x, y + i, W, step);
    FillRound(x, y, W, H, r, c);
    cx0 = sx0; cy0 = sy0; cx1 = sx1; cy1 = sy1;
  }
}

void Canvas::Line (float x0, float y0, float x1, float y1, float t, Col c)
{
  float h = t / 2;
  float minx = (x0 < x1 ? x0 : x1) - h - 1, maxx = (x0 > x1 ? x0 : x1) + h + 1;
  float miny = (y0 < y1 ? y0 : y1) - h - 1, maxy = (y0 > y1 ? y0 : y1) + h + 1;
  float dx = x1 - x0, dy = y1 - y0, ll = dx * dx + dy * dy;
  for (int py = (int)floorf(miny); py < (int)ceilf(maxy); py++) {
    if (py < cy0 || py >= cy1) continue;
    for (int px = (int)floorf(minx); px < (int)ceilf(maxx); px++) {
      if (px < cx0 || px >= cx1) continue;
      float fx = px + 0.5f - x0, fy = py + 0.5f - y0;
      float k = ll > 0 ? Clamp01((fx * dx + fy * dy) / ll) : 0;
      float ex = fx - dx * k, ey = fy - dy * k;
      int cov = Cov(h + 0.5f - sqrtf(ex * ex + ey * ey));
      if (cov > 0) Blend(px, py, c, cov);
    }
  }
}

void Canvas::Disc (float cx, float cy, float r, Col c)
{
  FillRound(cx - r, cy - r, 2 * r, 2 * r, r, c);
}

void Canvas::Ring (float cx, float cy, float r, float t, Col c, float a0, float a1)
{
  bool full = (a1 - a0) >= 6.28f;
  for (int py = (int)floorf(cy - r - 1); py < (int)ceilf(cy + r + 1); py++) {
    if (py < cy0 || py >= cy1) continue;
    for (int px = (int)floorf(cx - r - 1); px < (int)ceilf(cx + r + 1); px++) {
      if (px < cx0 || px >= cx1) continue;
      float fx = px + 0.5f - cx, fy = py + 0.5f - cy;
      float d = sqrtf(fx * fx + fy * fy);
      float cov = Clamp01(t / 2 + 0.5f - fabsf(d - (r - t / 2)));
      if (cov <= 0) continue;
      if (!full) {
        float a = atan2f(fy, fx);                     // -pi..pi, 0 = right, clockwise on screen
        if (a < 0) a += 6.2832f;
        float s = fmodf(a0, 6.2832f);
        if (s < 0) s += 6.2832f;
        float rel = a - s;
        if (rel < 0) rel += 6.2832f;
        if (rel > (a1 - a0)) continue;
      }
      Blend(px, py, c, Cov(cov));
    }
  }
}

void Canvas::Triangle (float x0, float y0, float x1, float y1, float x2, float y2, Col c)
{
  float minx = fminf(x0, fminf(x1, x2)), maxx = fmaxf(x0, fmaxf(x1, x2));
  float miny = fminf(y0, fminf(y1, y2)), maxy = fmaxf(y0, fmaxf(y1, y2));
  float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
  if (fabsf(area) < 1e-3f) return;
  float sg = area > 0 ? 1.0f : -1.0f;
  float ex[3] = { x1 - x0, x2 - x1, x0 - x2 }, ey[3] = { y1 - y0, y2 - y1, y0 - y2 };
  float vx[3] = { x0, x1, x2 }, vy[3] = { y0, y1, y2 };
  float len[3];
  for (int i = 0; i < 3; i++) len[i] = sqrtf(ex[i] * ex[i] + ey[i] * ey[i]);
  for (int py = (int)floorf(miny); py < (int)ceilf(maxy); py++) {
    if (py < cy0 || py >= cy1) continue;
    for (int px = (int)floorf(minx); px < (int)ceilf(maxx); px++) {
      if (px < cx0 || px >= cx1) continue;
      float m = 1e9f;
      for (int i = 0; i < 3; i++) {
        float d = sg * (ex[i] * (py + 0.5f - vy[i]) - ey[i] * (px + 0.5f - vx[i])) / len[i];
        if (d < m) m = d;
      }
      int cov = Cov(m + 0.5f);
      if (cov > 0) Blend(px, py, c, cov);
    }
  }
}

// ---------------------------------------------------------------- text

uint32_t Utf8Next (const char *&s)
{
  const unsigned char *p = (const unsigned char *)s;
  uint32_t c = *p++;
  if (c >= 0xf0 && p[0] && p[1] && p[2]) { c = ((c & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
  else if (c >= 0xe0 && p[0] && p[1]) { c = ((c & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
  else if (c >= 0xc0 && p[0]) { c = ((c & 31) << 6) | (p[0] & 63); p += 1; }
  s = (const char *)p;
  return c;
}

#define INFO ((stbtt_fontinfo *)info_.data())

bool Font::LoadMem (std::vector<uint8_t> &&bytes)
{
  data_ = std::move(bytes);
  info_.resize(sizeof(stbtt_fontinfo));
  int off = stbtt_GetFontOffsetForIndex(data_.data(), 0);
  ok_ = (off >= 0) && stbtt_InitFont(INFO, data_.data(), off);
  return ok_;
}

bool Font::Load (const char *path)
{
  FILE *f = fopen(path, "rb");
  if (f == NULL) return false;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  std::vector<uint8_t> b(n > 0 ? n : 0);
  bool rd = (n > 0) && (fread(b.data(), 1, n, f) == (size_t)n);
  fclose(f);
  return rd && LoadMem(std::move(b));
}

float Font::Ascent (int px)
{
  if (!ok_) return px * 0.8f;
  int a, d, g;
  stbtt_GetFontVMetrics(INFO, &a, &d, &g);
  return a * stbtt_ScaleForPixelHeight(INFO, (float)px);
}

float Font::LineHeight (int px)
{
  return px * 1.36f;
}

const Font::Glyph &Font::Get (uint32_t cp, int px)
{
  uint64_t key = ((uint64_t)px << 32) | cp;
  auto it = cache_.find(key);
  if (it != cache_.end()) return it->second;
  Glyph g = { 0, 0, 0, 0, px * 0.5f, {} };
  if (ok_) {
    float sc = stbtt_ScaleForPixelHeight(INFO, (float)px);
    int gi = stbtt_FindGlyphIndex(INFO, (int)cp);
    if (gi == 0 && cp != ' ') gi = stbtt_FindGlyphIndex(INFO, 0x25a1);   // white square
    int adv, lsb, x0, y0, x1, y1;
    stbtt_GetGlyphHMetrics(INFO, gi, &adv, &lsb);
    g.adv = adv * sc;
    stbtt_GetGlyphBitmapBox(INFO, gi, sc, sc, &x0, &y0, &x1, &y1);
    g.w = x1 - x0;
    g.h = y1 - y0;
    g.xo = x0;
    g.yo = y0;
    if (g.w > 0 && g.h > 0) {
      g.bm.resize(g.w * g.h);
      stbtt_MakeGlyphBitmap(INFO, g.bm.data(), g.w, g.h, g.w, sc, sc, gi);
    }
  }
  return cache_.emplace(key, std::move(g)).first->second;
}

float Font::Measure (const char *s, int px)
{
  float w = 0;
  while (*s) w += Get(Utf8Next(s), px).adv;
  return w;
}

float Font::Draw (Canvas &c, float x, float top, const char *s, int px, Col col)
{
  float base = top + roundf((LineHeight(px) - px) * 0.5f + Ascent(px));
  float pen = x;
  while (*s) {
    const Glyph &g = Get(Utf8Next(s), px);
    int gx = (int)roundf(pen) + g.xo, gy = (int)base + g.yo;
    for (int j = 0; j < g.h; j++) {
      int yy = gy + j;
      if (yy < c.cy0 || yy >= c.cy1) continue;
      const uint8_t *row = &g.bm[j * g.w];
      for (int i = 0; i < g.w; i++) {
        int xx = gx + i;
        if (row[i] == 0 || xx < c.cx0 || xx >= c.cx1) continue;
        c.Blend(xx, yy, col, row[i] + (row[i] >> 7));
      }
    }
    pen += g.adv;
  }
  return pen - x;
}

bool Font::Has (uint32_t cp)
{
  return ok_ && stbtt_FindGlyphIndex(INFO, (int)cp) != 0;
}

void Font::DrawCentered (Canvas &c, uint32_t cp, float cx, float cy, int px, Col col)
{
  if (!ok_) return;
  const Glyph &g = Get(cp, px);
  int ia, id, lg;
  stbtt_GetFontVMetrics(INFO, &ia, &id, &lg);
  float sc = stbtt_ScaleForPixelHeight(INFO, (float)px);
  int   gx = (int)roundf(cx - g.adv * 0.5f) + g.xo;
  int   gy = (int)roundf(cy + (ia + id) * 0.5f * sc) + g.yo;      // baseline: the em box's middle is at cy
  for (int j = 0; j < g.h; j++) {
    int yy = gy + j;
    if (yy < c.cy0 || yy >= c.cy1) continue;
    const uint8_t *row = &g.bm[j * g.w];
    for (int i = 0; i < g.w; i++) {
      int xx = gx + i;
      if (row[i] == 0 || xx < c.cx0 || xx >= c.cx1) continue;
      c.Blend(xx, yy, col, row[i] + (row[i] >> 7));
    }
  }
}

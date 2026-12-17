// 42EDK II UI toolkit (see ui.h)
#include "logo_mask.h"
#include "ui.h"
#include <math.h>
#include <string.h>
#include <algorithm>

namespace ui {

Theme th;
Root *root;
bool  confirmCircle;            // Circle confirms (hints show swapped glyphs)
bool  keyboardHints;            // the last input was a keyboard: hints show key caps

static Font *gReg, *gMed;
static const float kPi = 3.14159265f;

float Now () { return root ? root->time : 0; }

// ---------------------------------------------------------------- theme

void ApplyTheme (bool dark)
{
  Theme &t = th;
  t.dark = dark;
  if (dark) {
    t.base = Rgb(0x1c1c1f); t.baseTint = Rgb(0x16222e); t.layer = Rgb(0xffffff, 8);
    t.card = Rgb(0x2b2b2e); t.cardHover = Rgb(0x343438); t.cardPressed = Rgb(0x28282a);
    t.stroke = Rgb(0x000000, 70); t.divider = Rgb(0xffffff, 22);
    t.text = Rgb(0xffffff); t.text2 = Rgb(0xc9c9cc); t.text3 = Rgb(0x9a9a9e); t.textDisabled = Rgb(0x6e6e72);
    t.accent = Rgb(0x4cc2ff); t.accentHover = Rgb(0x6ccfff); t.onAccent = Rgb(0x000000); t.accentSoft = Rgb(0x4cc2ff, 40);
    t.ctrl = Rgb(0xffffff, 16); t.ctrlHover = Rgb(0xffffff, 24); t.ctrlStroke = Rgb(0xffffff, 26); t.knob = Rgb(0xcfcfd2);
    t.focus = Rgb(0xffffff); t.focusInner = Rgb(0x000000, 200); t.smoke = Rgb(0x000000, 120); t.shadow = 1;
    t.dialog = Rgb(0x2b2b2e); t.dialogFooter = Rgb(0x202023); t.flyout = Rgb(0x2e2e31);
    t.ok = Rgb(0x6ccb5f); t.okBg = Rgb(0x393d1b); t.warn = Rgb(0xfce100); t.warnBg = Rgb(0x433519);
    t.err = Rgb(0xff99a4); t.errBg = Rgb(0x442726); t.infoBg = Rgb(0x1f3346);
  } else {
    t.base = Rgb(0xf3f3f3); t.baseTint = Rgb(0xe6eef8); t.layer = Rgb(0xffffff, 120);
    t.card = Rgb(0xfdfdfd); t.cardHover = Rgb(0xf5f7fa); t.cardPressed = Rgb(0xf0f0f0);
    t.stroke = Rgb(0x000000, 22); t.divider = Rgb(0x000000, 24);
    t.text = Rgb(0x1a1a1a); t.text2 = Rgb(0x5c5c5c); t.text3 = Rgb(0x8a8a8a); t.textDisabled = Rgb(0xa8a8a8);
    t.accent = Rgb(0x005fb8); t.accentHover = Rgb(0x1a6fc2); t.onAccent = Rgb(0xffffff); t.accentSoft = Rgb(0x005fb8, 30);
    t.ctrl = Rgb(0xffffff, 200); t.ctrlHover = Rgb(0xf6f6f6); t.ctrlStroke = Rgb(0x000000, 40); t.knob = Rgb(0x6a6a6a);
    t.focus = Rgb(0x005fb8); t.focusInner = Rgb(0xffffff, 0); t.smoke = Rgb(0x000000, 60); t.shadow = 0.22f;
    t.dialog = Rgb(0xffffff); t.dialogFooter = Rgb(0xf3f3f3); t.flyout = Rgb(0xfbfbfb);
    t.ok = Rgb(0x0f7b0f); t.okBg = Rgb(0xdff6dd); t.warn = Rgb(0x9d5d00); t.warnBg = Rgb(0xfff4ce);
    t.err = Rgb(0xc42b1c); t.errBg = Rgb(0xfde7e9); t.infoBg = Rgb(0xe3eef9);
  }
  if (root) root->Invalidate();
}

// ---------------------------------------------------------------- text

void SetFonts (Font *regular, Font *medium) { gReg = regular; gMed = medium; }

int Px (Style s)
{
  static const int px[] = { 24, 30, 30, 38, 52, 68 };   // sized for a TV across the room
  return px[s];
}
static Font &FontOf (Style s) { return (s >= STRONG && gMed && gMed->Ok()) ? *gMed : *gReg; }
float LineH (Style s) { return roundf(Px(s) * 1.36f); }
float TextW (const std::string &t, Style s) { return FontOf(s).Measure(t.c_str(), Px(s)); }

float Text (Canvas &c, float x, float y, const std::string &t, Style s, Col col, float maxW)
{
  Font &f = FontOf(s);
  if (maxW > 0 && f.Measure(t.c_str(), Px(s)) > maxW) {
    std::string cut = t;
    float ell = f.Measure("…", Px(s));
    while (!cut.empty() && f.Measure(cut.c_str(), Px(s)) + ell > maxW) {
      size_t n = cut.size() - 1;
      while (n > 0 && ((unsigned char)cut[n] & 0xc0) == 0x80) n--;
      cut.resize(n);
    }
    cut += "…";
    return f.Draw(c, x, y, cut.c_str(), Px(s), col);
  }
  return f.Draw(c, x, y, t.c_str(), Px(s), col);
}

void Wrap (const std::string &t, Style s, float w, std::vector<std::string> &out)
{
  out.clear();
  Font       &f = FontOf(s);
  std::string line;
  size_t      lastSpace = std::string::npos;
  const char *p = t.c_str();
  while (*p) {
    const char *q = p;
    uint32_t    cp = Utf8Next(q);
    if (cp == '\n') { out.push_back(line); line.clear(); lastSpace = std::string::npos; p = q; continue; }
    std::string next = line + std::string(p, q - p);
    if (!line.empty() && f.Measure(next.c_str(), Px(s)) > w) {
      if (cp == ' ') { out.push_back(line); line.clear(); lastSpace = std::string::npos; p = q; continue; }
      bool cjk = cp >= 0x2e80;
      if (!cjk && lastSpace != std::string::npos) {
        out.push_back(line.substr(0, lastSpace));
        line = line.substr(lastSpace + 1);
      } else {
        // keep closing punctuation on the line (kinsoku, minimal)
        if (cp == 0x3001 || cp == 0x3002 || cp == 0xff09 || cp == 0x300d) { line = next; p = q; continue; }
        out.push_back(line);
        line.clear();
      }
      lastSpace = std::string::npos;
      continue;
    }
    if (cp == ' ') lastSpace = line.size();
    line = next;
    p = q;
  }
  if (!line.empty() || out.empty()) out.push_back(line);
}

// ---------------------------------------------------------------- icons

#include "icons_fluent.h"
static Font *gIcons;
void SetIconFont (Font *icons) { gIcons = icons; }
static void IconDrawn (Canvas &c, IconId id, float cx, float cy, float s, Col col);

void Icon (Canvas &c, IconId id, float cx, float cy, float s, Col col)
{
  if (id == I_NONE) return;
  if (gIcons && gIcons->Ok()) {
    for (const auto &e : kFluentIcons) {
      if (e.id == id && gIcons->Has(e.cp)) {
        gIcons->DrawCentered(c, e.cp, cx, cy, (int)roundf(s), col);
        return;
      }
    }
  }
  IconDrawn(c, id, cx, cy, s, col);
}

// The fallback when assets/fonts/FluentIcons.ttf is missing: the same symbols from lines and arcs.
static void IconDrawn (Canvas &c, IconId id, float cx, float cy, float s, Col col)
{
  float t = s * 0.085f;
  if (t < 2) t = 2;
  float h = s / 2;
  switch (id) {
    case I_NONE: break;
    case I_POWER:
      c.Ring(cx, cy + s * 0.04f, s * 0.38f, t, col, 4.712f + 0.62f, 4.712f + 0.62f + 6.283f - 1.24f);
      c.Line(cx, cy - s * 0.44f, cx, cy - s * 0.02f, t, col);
      break;
    case I_USB:
      c.Line(cx, cy - s * 0.32f, cx, cy + s * 0.34f, t, col);
      c.Triangle(cx - s * 0.12f, cy - s * 0.28f, cx + s * 0.12f, cy - s * 0.28f, cx, cy - s * 0.46f, col);
      c.Line(cx, cy + s * 0.12f, cx - s * 0.24f, cy - s * 0.02f, t, col);
      c.Line(cx - s * 0.24f, cy - s * 0.02f, cx - s * 0.24f, cy - s * 0.14f, t, col);
      c.Disc(cx - s * 0.24f, cy - s * 0.18f, s * 0.07f, col);
      c.Line(cx, cy + s * 0.20f, cx + s * 0.24f, cy + s * 0.06f, t, col);
      c.Line(cx + s * 0.24f, cy + s * 0.06f, cx + s * 0.24f, cy - s * 0.06f, t, col);
      c.FillRect(cx + s * 0.18f, cy - s * 0.18f, s * 0.12f, s * 0.12f, col);
      c.Disc(cx, cy + s * 0.38f, s * 0.08f, col);
      break;
    case I_CLOUD:      // download
      c.Line(cx, cy - s * 0.42f, cx, cy + s * 0.14f, t, col);
      c.Line(cx - s * 0.22f, cy - s * 0.06f, cx, cy + s * 0.16f, t, col);
      c.Line(cx + s * 0.22f, cy - s * 0.06f, cx, cy + s * 0.16f, t, col);
      c.Line(cx - s * 0.36f, cy + s * 0.40f, cx + s * 0.36f, cy + s * 0.40f, t, col);
      break;
    case I_DISK:
      c.StrokeRound(cx - s * 0.42f, cy - s * 0.24f, s * 0.84f, s * 0.48f, s * 0.08f, t, col);
      c.Line(cx - s * 0.42f, cy + s * 0.04f, cx + s * 0.42f, cy + s * 0.04f, t, col);
      c.Disc(cx + s * 0.24f, cy + s * 0.14f, s * 0.05f, col);
      break;
    case I_ADD:
      c.Line(cx, cy - s * 0.38f, cx, cy + s * 0.38f, t, col);
      c.Line(cx - s * 0.38f, cy, cx + s * 0.38f, cy, t, col);
      break;
    case I_DELETE:
      c.Line(cx - s * 0.38f, cy - s * 0.28f, cx + s * 0.38f, cy - s * 0.28f, t, col);
      c.Line(cx - s * 0.12f, cy - s * 0.40f, cx + s * 0.12f, cy - s * 0.40f, t, col);
      c.StrokeRound(cx - s * 0.28f, cy - s * 0.28f, s * 0.56f, s * 0.70f, s * 0.08f, t, col);
      c.Line(cx - s * 0.09f, cy - s * 0.10f, cx - s * 0.09f, cy + s * 0.26f, t * 0.8f, col);
      c.Line(cx + s * 0.09f, cy - s * 0.10f, cx + s * 0.09f, cy + s * 0.26f, t * 0.8f, col);
      break;
    case I_GEAR:
      c.Ring(cx, cy, s * 0.30f, t, col);
      c.Ring(cx, cy, s * 0.12f, t, col);
      for (int i = 0; i < 8; i++) {
        float a = i * kPi / 4;
        c.Line(cx + cosf(a) * s * 0.30f, cy + sinf(a) * s * 0.30f, cx + cosf(a) * s * 0.43f, cy + sinf(a) * s * 0.43f, t * 1.5f, col);
      }
      break;
    case I_INFO:
      c.Ring(cx, cy, s * 0.42f, t, col);
      c.Disc(cx, cy - s * 0.18f, t * 0.75f, col);
      c.Line(cx, cy - s * 0.04f, cx, cy + s * 0.22f, t, col);
      break;
    case I_GLOBE:
      c.Ring(cx, cy, s * 0.42f, t, col);
      c.Line(cx - s * 0.40f, cy, cx + s * 0.40f, cy, t * 0.8f, col);
      c.Ring(cx + s * 0.34f, cy, s * 0.52f, t * 0.8f, col, 2.32f, 2.32f + 1.64f);
      c.Ring(cx - s * 0.34f, cy, s * 0.52f, t * 0.8f, col, -0.82f, -0.82f + 1.64f);
      break;
    case I_CHIP:
      c.StrokeRound(cx - s * 0.28f, cy - s * 0.28f, s * 0.56f, s * 0.56f, s * 0.06f, t, col);
      c.FillRound(cx - s * 0.12f, cy - s * 0.12f, s * 0.24f, s * 0.24f, s * 0.03f, col);
      for (int i = -1; i <= 1; i++) {
        float o = i * s * 0.15f;
        c.Line(cx + o, cy - s * 0.44f, cx + o, cy - s * 0.30f, t, col);
        c.Line(cx + o, cy + s * 0.30f, cx + o, cy + s * 0.44f, t, col);
        c.Line(cx - s * 0.44f, cy + o, cx - s * 0.30f, cy + o, t, col);
        c.Line(cx + s * 0.30f, cy + o, cx + s * 0.44f, cy + o, t, col);
      }
      break;
    case I_LOG:
    case I_FILE:
      c.StrokeRound(cx - s * 0.30f, cy - s * 0.42f, s * 0.60f, s * 0.84f, s * 0.08f, t, col);
      if (id == I_LOG) {
        for (int i = 0; i < 3; i++) c.Line(cx - s * 0.16f, cy - s * 0.18f + i * s * 0.17f, cx + s * 0.16f, cy - s * 0.18f + i * s * 0.17f, t * 0.9f, col);
      } else {
        c.Line(cx - s * 0.14f, cy + s * 0.12f, cx + s * 0.14f, cy + s * 0.12f, t * 0.9f, col);
      }
      break;
    case I_CHECK:
      c.Line(cx - s * 0.34f, cy + s * 0.02f, cx - s * 0.10f, cy + s * 0.26f, t * 1.2f, col);
      c.Line(cx - s * 0.10f, cy + s * 0.26f, cx + s * 0.36f, cy - s * 0.24f, t * 1.2f, col);
      break;
    case I_WARN:
      c.Line(cx, cy - s * 0.40f, cx - s * 0.44f, cy + s * 0.36f, t, col);
      c.Line(cx, cy - s * 0.40f, cx + s * 0.44f, cy + s * 0.36f, t, col);
      c.Line(cx - s * 0.44f, cy + s * 0.36f, cx + s * 0.44f, cy + s * 0.36f, t, col);
      c.Line(cx, cy - s * 0.12f, cx, cy + s * 0.10f, t, col);
      c.Disc(cx, cy + s * 0.22f, t * 0.7f, col);
      break;
    case I_ERROR:
      c.Ring(cx, cy, s * 0.42f, t, col);
      c.Line(cx - s * 0.16f, cy - s * 0.16f, cx + s * 0.16f, cy + s * 0.16f, t, col);
      c.Line(cx + s * 0.16f, cy - s * 0.16f, cx - s * 0.16f, cy + s * 0.16f, t, col);
      break;
    case I_CHEVRON_R:
      c.Line(cx - s * 0.12f, cy - s * 0.26f, cx + s * 0.14f, cy, t, col);
      c.Line(cx + s * 0.14f, cy, cx - s * 0.12f, cy + s * 0.26f, t, col);
      break;
    case I_CHEVRON_D:
      c.Line(cx - s * 0.26f, cy - s * 0.10f, cx, cy + s * 0.14f, t, col);
      c.Line(cx, cy + s * 0.14f, cx + s * 0.26f, cy - s * 0.10f, t, col);
      break;
    case I_HOME:
      c.Line(cx - s * 0.42f, cy - s * 0.02f, cx, cy - s * 0.40f, t, col);
      c.Line(cx, cy - s * 0.40f, cx + s * 0.42f, cy - s * 0.02f, t, col);
      c.Line(cx - s * 0.30f, cy - s * 0.12f, cx - s * 0.30f, cy + s * 0.38f, t, col);
      c.Line(cx + s * 0.30f, cy - s * 0.12f, cx + s * 0.30f, cy + s * 0.38f, t, col);
      c.Line(cx - s * 0.30f, cy + s * 0.38f, cx + s * 0.30f, cy + s * 0.38f, t, col);
      break;
    case I_FOLDER:
      c.StrokeRound(cx - s * 0.42f, cy - s * 0.24f, s * 0.84f, s * 0.60f, s * 0.06f, t, col);
      c.Line(cx - s * 0.42f, cy - s * 0.24f, cx - s * 0.36f, cy - s * 0.36f, t, col);
      c.Line(cx - s * 0.36f, cy - s * 0.36f, cx - s * 0.06f, cy - s * 0.36f, t, col);
      c.Line(cx - s * 0.06f, cy - s * 0.36f, cx + s * 0.02f, cy - s * 0.24f, t, col);
      break;
    case I_THEME: {
      c.Ring(cx, cy, s * 0.40f, t, col);
      int sx0 = c.cx0, sy0 = c.cy0, sx1 = c.cx1, sy1 = c.cy1;
      c.Clip(cx - h, cy - h, h, s);
      c.Disc(cx, cy, s * 0.40f, col);
      c.cx0 = sx0; c.cy0 = sy0; c.cx1 = sx1; c.cy1 = sy1;
      break;
    }
    case I_GAMEPAD:
      c.StrokeRound(cx - s * 0.46f, cy - s * 0.24f, s * 0.92f, s * 0.50f, s * 0.22f, t, col);
      c.Line(cx - s * 0.26f, cy - s * 0.08f, cx - s * 0.26f, cy + s * 0.10f, t, col);
      c.Line(cx - s * 0.35f, cy + s * 0.01f, cx - s * 0.17f, cy + s * 0.01f, t, col);
      c.Disc(cx + s * 0.20f, cy - s * 0.04f, t * 0.8f, col);
      c.Disc(cx + s * 0.30f, cy + s * 0.07f, t * 0.8f, col);
      break;
    case I_REFRESH:
      c.Ring(cx, cy, s * 0.36f, t, col, 0.4f, 0.4f + 5.2f);
      c.Triangle(cx + s * 0.20f, cy - s * 0.10f, cx + s * 0.48f, cy - s * 0.10f, cx + s * 0.34f, cy + s * 0.10f, col);
      break;
  }
}

static Col GlyphColor (Glyph g)
{
  switch (g) {
    case G_CROSS:    return Rgb(0x7aa6f5);
    case G_CIRCLE:   return Rgb(0xf26d78);
    case G_SQUARE:   return Rgb(0xe37fd0);
    case G_TRIANGLE: return Rgb(0x3fcfae);
    default:         return th.text;
  }
}

// The key a hint stands for when the keyboard is in use (see main.cpp for the mapping).
static const char *KeyLabel (Glyph g)
{
  switch (g) {
    case G_CROSS:    return "Enter";
    case G_CIRCLE:   return "Esc";
    case G_SQUARE:   return "Del";
    case G_TRIANGLE: return "Y";
    case G_L1:       return "Q";
    case G_R1:       return "E";
    default:         return nullptr;
  }
}

float GlyphW (Glyph g, float s)
{
  if (keyboardHints && KeyLabel(g)) return std::max(s, TextW(KeyLabel(g), CAPTION) + s * 0.6f);
  return (g == G_L1 || g == G_R1) ? s * 1.45f : s;
}

float PadGlyph (Canvas &c, Glyph g, float x, float cy, float s)
{
  if (keyboardHints && KeyLabel(g)) {           // a key cap: rounded rectangle, the key's name
    const char *t = KeyLabel(g);
    float w = GlyphW(g, s), h = s * 0.92f;
    Col bg = th.dark ? Rgb(0x3a3a3e) : Rgb(0xe2e2e6);
    c.FillRound(x, cy - h / 2, w, h, s * 0.18f, bg);
    c.FillRect(x + s * 0.12f, cy + h / 2 - 2, w - s * 0.24f, 2, th.dark ? Rgb(0x000000, 90) : Rgb(0x000000, 40));
    Text(c, x + (w - TextW(t, CAPTION)) / 2, cy - LineH(CAPTION) / 2, t, CAPTION, th.text);
    return w;
  }
  if (confirmCircle) {
    if (g == G_CROSS) g = G_CIRCLE;
    else if (g == G_CIRCLE) g = G_CROSS;
  }
  Col bg = th.dark ? Rgb(0x3a3a3e) : Rgb(0xe2e2e6);
  if (g == G_L1 || g == G_R1) {
    float w = s * 1.45f;
    c.FillRound(x, cy - s * 0.42f, w, s * 0.84f, s * 0.2f, bg);
    std::string t = g == G_L1 ? "L1" : "R1";
    Text(c, x + (w - TextW(t, CAPTION)) / 2, cy - LineH(CAPTION) / 2, t, CAPTION, th.text);
    return w;
  }
  float r = s / 2, cx = x + r;
  c.Disc(cx, cy, r, bg);
  Col col = GlyphColor(g);
  float k = s * 0.2f, t = s * 0.085f;
  switch (g) {
    case G_CROSS:
      c.Line(cx - k, cy - k, cx + k, cy + k, t, col);
      c.Line(cx + k, cy - k, cx - k, cy + k, t, col);
      break;
    case G_CIRCLE: c.Ring(cx, cy, k * 1.15f, t, col); break;
    case G_SQUARE: c.StrokeRound(cx - k, cy - k, 2 * k, 2 * k, 1, t, col); break;
    case G_TRIANGLE:
      c.Line(cx, cy - k * 1.1f, cx - k * 1.1f, cy + k * 0.8f, t, col);
      c.Line(cx, cy - k * 1.1f, cx + k * 1.1f, cy + k * 0.8f, t, col);
      c.Line(cx - k * 1.1f, cy + k * 0.8f, cx + k * 1.1f, cy + k * 0.8f, t, col);
      break;
    case G_DPAD:
      c.FillRound(cx - k * 0.4f, cy - k * 1.4f, k * 0.8f, k * 2.8f, 2, th.text2);
      c.FillRound(cx - k * 1.4f, cy - k * 0.4f, k * 2.8f, k * 0.8f, 2, th.text2);
      break;
    default: break;
  }
  return s;
}

// ---------------------------------------------------------------- animation

bool Anim::Step (float dt, float rate)
{
  if (v == t) return false;
  float k = 1 - expf(-rate * dt);
  v += (t - v) * k;
  if (fabsf(t - v) < 0.002f) v = t;
  return true;
}

// ---------------------------------------------------------------- shared visuals

void FocusVisual (Canvas &c, const Rect &r, float radius, float a)
{
  if (a <= 0.01f) return;
  float g = 3;
  c.StrokeRound(r.x - g - 3, r.y - g - 3, r.w + 2 * (g + 3), r.h + 2 * (g + 3), radius + g + 3, 3.5f, WithA(th.focus, a));
  c.StrokeRound(r.x - g, r.y - g, r.w + 2 * g, r.h + 2 * g, radius + g, 1.2f, WithA(th.focusInner, a));
}

void ProgressBar (Canvas &c, float x, float y, float w, float v, bool indeterminate, float time)
{
  c.FillRound(x, y + 1, w, 2, 1, th.dark ? Rgb(0xffffff, 70) : Rgb(0x000000, 70));
  if (indeterminate) {
    float p  = fmodf(time * 0.6f, 1.4f) - 0.4f;
    float x0 = x + w * p, x1 = x0 + w * 0.4f;
    if (x0 < x) x0 = x;
    if (x1 > x + w) x1 = x + w;
    if (x1 > x0) c.FillRound(x0, y, x1 - x0, 4, 2, th.accent);
  } else {
    if (v < 0) v = 0;
    if (v > 1) v = 1;
    c.FillRound(x, y, w * v < 4 ? 4 : w * v, 4, 2, th.accent);
  }
}

void ProgressRing (Canvas &c, float cx, float cy, float rad, float time)
{
  float a0  = time * 5.0f;
  float len = 1.2f + 2.4f * (0.5f + 0.5f * sinf(time * 2.3f));
  c.Ring(cx, cy, rad, rad * 0.16f, th.accent, a0, a0 + len);
}

void InfoIcon (Canvas &c, int sev, float cx, float cy, float s)
{
  Col col = sev == 1 ? th.ok : sev == 2 ? th.warn : sev == 3 ? th.err : th.accent;
  c.Disc(cx, cy, s / 2, col);
  Col on = th.dark ? Rgb(0x000000) : Rgb(0xffffff);
  float t = s * 0.11f;
  switch (sev) {
    case 1:
      c.Line(cx - s * 0.22f, cy + s * 0.01f, cx - s * 0.06f, cy + s * 0.17f, t, on);
      c.Line(cx - s * 0.06f, cy + s * 0.17f, cx + s * 0.24f, cy - s * 0.15f, t, on);
      break;
    case 2:
    case 3:
      if (sev == 3) {
        c.Line(cx - s * 0.16f, cy - s * 0.16f, cx + s * 0.16f, cy + s * 0.16f, t, on);
        c.Line(cx + s * 0.16f, cy - s * 0.16f, cx - s * 0.16f, cy + s * 0.16f, t, on);
      } else {
        c.Line(cx, cy - s * 0.22f, cx, cy + s * 0.06f, t, on);
        c.Disc(cx, cy + s * 0.2f, t * 0.6f, on);
      }
      break;
    default:
      c.Disc(cx, cy - s * 0.18f, t * 0.6f, on);
      c.Line(cx, cy - s * 0.04f, cx, cy + s * 0.22f, t, on);
      break;
  }
}

// ---------------------------------------------------------------- widget base

Widget::~Widget () { Clear(); }

Widget *Widget::Add (Widget *w)
{
  w->parent = this;
  kids.push_back(w);
  return w;
}

void Widget::Clear ()
{
  for (Widget *k : kids) delete k;
  kids.clear();
}

void Widget::Place (float ox, float oy)
{
  sr.x = ox + r.x;
  sr.y = oy + r.y;
  sr.w = r.w;
  sr.h = r.h;
  for (Widget *k : kids) k->Place(sr.x, sr.y);
}

void Widget::Draw (Canvas &c)
{
  for (Widget *k : kids) {
    if (!k->visible) continue;
    if (k->sr.y > c.cy1 + 16 || k->sr.y + k->sr.h < c.cy0 - 16) continue;
    k->Draw(c);
  }
}

static Widget *gFocus;   // mirrors Root::focus

bool Widget::Focused () const { return gFocus == this; }

bool Widget::Animate (float dt)
{
  bool busy = false;
  focusA.t = (gFocus == this) ? 1 : 0;
  busy |= focusA.Step(dt, 18);
  busy |= hoverA.Step(dt, 18);
  for (Widget *k : kids) busy |= k->Animate(dt);
  return busy;
}

void Widget::Hints (std::vector<Hint> &h)
{
  if (onClick && !hintOk.empty()) h.push_back({ G_CROSS, hintOk });
  if (onX && !hintX.empty()) h.push_back({ G_SQUARE, hintX });
  if (onY && !hintY.empty()) h.push_back({ G_TRIANGLE, hintY });
}

// ---------------------------------------------------------------- stack / label

float Stack::Measure (float w)
{
  float s = padTop + padBottom;
  int   n = 0;
  if (!horiz) {
    for (Widget *k : kids) if (k->visible) { s += k->Measure(w); n++; }
    return s + (n > 1 ? gap * (n - 1) : 0);
  }
  float fixed = 0, flexSum = 0;
  for (Widget *k : kids) if (k->visible) { n++; if (k->fixedW > 0) fixed += k->fixedW; else flexSum += k->flex; }
  float rest = w - fixed - (n > 1 ? gap * (n - 1) : 0), hmax = 0;
  for (Widget *k : kids) {
    if (!k->visible) continue;
    float kw = k->fixedW > 0 ? k->fixedW : rest * k->flex / (flexSum > 0 ? flexSum : 1);
    hmax = std::max(hmax, k->Measure(kw));
  }
  return hmax + s;
}

void Stack::Arrange (float x, float y, float w, float h)
{
  Widget::Arrange(x, y, w, h);
  if (!horiz) {
    float yy = padTop;
    for (Widget *k : kids) {
      if (!k->visible) continue;
      float kh = k->Measure(w);
      k->Arrange(0, yy, w, kh);
      yy += kh + gap;
    }
    return;
  }
  float fixed = 0, flexSum = 0;
  int   n = 0;
  for (Widget *k : kids) if (k->visible) { n++; if (k->fixedW > 0) fixed += k->fixedW; else flexSum += k->flex; }
  float rest = w - fixed - (n > 1 ? gap * (n - 1) : 0), xx = 0;
  for (Widget *k : kids) {
    if (!k->visible) continue;
    float kw = k->fixedW > 0 ? k->fixedW : rest * k->flex / (flexSum > 0 ? flexSum : 1);
    k->Arrange(xx, padTop, kw, h - padTop - padBottom);
    xx += kw + gap;
  }
}

static Col Tone (int tone)
{
  switch (tone) {
    case 1:  return th.text2;
    case 2:  return th.text3;
    case 3:  return th.accent;
    case 4:  return th.ok;
    case 5:  return th.err;
    default: return th.text;
  }
}

float Label::Measure (float w)
{
  if (wrap) Wrap(text, style, w, lines);
  else lines.assign(1, text);
  return topPad + lines.size() * LineH(style);
}

void Label::Draw (Canvas &c)
{
  float y = sr.y + topPad;
  for (auto &l : lines) {
    Text(c, sr.x, y, l, style, Tone(tone), wrap ? 0 : sr.w);
    y += LineH(style);
  }
}

// ---------------------------------------------------------------- trailing controls

float ValueText::Width () { return TextW(text, BODY) + (icon != I_NONE ? 40 : 0); }

void ValueText::Draw (Canvas &c, float x, float cy, bool, float)
{
  Col col = Tone(tone);
  if (icon != I_NONE) {
    Icon(c, icon, x + 14, cy, 26, col);
    x += 40;
  }
  Text(c, x, cy - LineH(BODY) / 2, text, BODY, col);
}

float Toggle::Width () { return 80 + 16 + std::max(TextW(onText, BODY), TextW(offText, BODY)); }

void Toggle::Draw (Canvas &c, float x, float cy, bool, float)
{
  float k = knob.v;
  Text(c, x, cy - LineH(BODY) / 2, on ? onText : offText, BODY, th.text);
  float tx = x + Width() - 80, w = 80, h = 40;
  Col fill = Mix(th.ctrl, th.accent, k);
  c.FillRound(tx, cy - h / 2, w, h, h / 2, fill);
  if (k < 1) c.StrokeRound(tx, cy - h / 2, w, h, h / 2, 2, WithA(th.text2, 1 - k));
  float kr = 11 + 2 * k;
  c.Disc(tx + 20 + (w - 40) * k, cy, kr, Mix(th.text2, th.onAccent, k));
}

bool Toggle::Key (unsigned k)
{
  if ((k & K_LEFT) && on) { Activate(); return true; }
  if ((k & K_RIGHT) && !on) { Activate(); return true; }
  return (k & (K_LEFT | K_RIGHT)) != 0;
}

bool Toggle::Activate ()
{
  on = !on;
  knob.t = on ? 1 : 0;
  if (cb) cb(on);
  return true;
}

bool Toggle::Animate (float dt) { return knob.Step(dt, 16); }

void Toggle::Hints (std::vector<Hint> &h) { h.push_back({ G_CROSS, toggleHint }); }

float Combo::Width ()
{
  float m = 0;
  for (auto &o : opts) m = std::max(m, TextW(o, BODY));
  return std::max(240.0f, m + 84);
}

void Combo::Draw (Canvas &c, float x, float cy, bool focused, float hot)
{
  float w = Width(), h = 56;
  box = { x, cy - h / 2, w, h };
  c.FillRound(x, cy - h / 2, w, h, 6, Mix(th.ctrl, th.ctrlHover, hot));
  c.StrokeRound(x, cy - h / 2, w, h, 6, 1.5f, th.ctrlStroke);
  if (sel >= 0 && sel < (int)opts.size()) Text(c, x + 20, cy - LineH(BODY) / 2, opts[sel], BODY, th.text);
  Icon(c, I_CHEVRON_D, x + w - 32, cy, 24, th.text2);
}

bool Combo::Key (unsigned k)
{
  (void)k;                       // values change only through the opened list
  return false;
}

bool Combo::Activate ()
{
  root->Push(new Flyout(this));
  return true;
}

void Combo::Hints (std::vector<Hint> &h)
{
  h.push_back({ G_CROSS, openHint });
}

float MiniButton::Width () { return TextW(text, BODY) + 56 + (icon != I_NONE ? 36 : 0); }

void MiniButton::Draw (Canvas &c, float x, float cy, bool focused, float hot)
{
  float w = Width(), h = 56;
  Col bg = accent ? (focused ? th.accentHover : th.accent) : Mix(th.ctrl, th.ctrlHover, hot);
  Col fg = accent ? th.onAccent : th.text;
  if (owner && !owner->enabled) { bg = th.ctrl; fg = th.textDisabled; }
  c.FillRound(x, cy - h / 2, w, h, 6, bg);
  if (!accent) c.StrokeRound(x, cy - h / 2, w, h, 6, 1.5f, th.ctrlStroke);
  float tx = x + 28;
  if (icon != I_NONE) {
    Icon(c, icon, tx + 12, cy, 24, fg);
    tx += 36;
  }
  Text(c, tx, cy - LineH(BODY) / 2, text, BODY, fg);
}

// ---------------------------------------------------------------- card

Card::Card (IconId ic, const std::string &t, const std::string &d, Trailing *tr) : icon(ic), title(t), desc(d), trail(tr)
{
  focusable = tr != nullptr && dynamic_cast<ValueText *>(tr) == nullptr;
  if (tr) tr->owner = this;
}

Card::~Card () { delete trail; }

float Card::Measure (float w)
{
  float tw = w - 32 - (icon != I_NONE ? 64 : 0) - 32 - (trail ? trail->Width() + 40 : 0) - (chevron ? 44 : 0);
  if (desc.empty()) lines.clear();
  else Wrap(desc, CAPTION, std::max(200.0f, tw), lines);
  float h = 44 + LineH(BODY) + lines.size() * LineH(CAPTION);
  return std::max(h, 100.0f);
}

bool Card::Animate (float dt)
{
  bool b = Widget::Animate(dt);
  if (trail) b |= trail->Animate(dt);
  return b;
}

void Card::Draw (Canvas &c)
{
  if (onClick) focusable = true;
  float a = focusA.v, g = 0;   // focused items keep their size
  Rect  q = { sr.x - g, sr.y - g, sr.w + 2 * g, sr.h + 2 * g };
  if (a > 0.01f) c.Shadow(q.x, q.y + 6, q.w, q.h, 8, 22, Rgb(0x000000, (uint8_t)(110 * a * th.shadow)));
  c.FillRound(q.x, q.y, q.w, q.h, 8, Mix(th.card, th.cardHover, a));
  c.StrokeRound(q.x, q.y, q.w, q.h, 8, 1, th.stroke);
  FocusVisual(c, q, 8, a);

  float x = sr.x + 32;
  float cy = sr.y + sr.h / 2;
  if (icon != I_NONE) {
    Icon(c, icon, x + 18, cy, 34, iconTint ? *iconTint : th.text);
    x += 64;
  }
  float th0 = LineH(BODY) + lines.size() * LineH(CAPTION);
  float y = cy - th0 / 2;
  float tright = sr.x + sr.w - 32 - (trail ? trail->Width() + 40 : 0) - (chevron ? 44 : 0);
  Text(c, x, y, title, BODY, enabled ? th.text : th.textDisabled, tright - x);
  y += LineH(BODY);
  for (auto &l : lines) {
    Text(c, x, y, l, CAPTION, th.text2);
    y += LineH(CAPTION);
  }
  float rx = sr.x + sr.w - 32;
  if (chevron) {
    Icon(c, I_CHEVRON_R, rx - 14, cy, 26, th.text2);
    rx -= 44;
  }
  if (trail) trail->Draw(c, rx - trail->Width(), cy, a > 0.5f, a);
}

bool Card::Key (unsigned k) { return trail ? trail->Key(k) : false; }

void Card::Activate ()
{
  if (trail && trail->Activate()) return;
  if (onClick) onClick();
}

void Card::Hints (std::vector<Hint> &h)
{
  if (trail) trail->Hints(h);
  Widget::Hints(h);
}

// ---------------------------------------------------------------- button / tile

float Button::PrefW () { return TextW(text, STRONG) + 72 + (icon != I_NONE ? 40 : 0); }

float Button::Measure (float) { return fixedH > 0 ? fixedH : 64; }

void Button::Draw (Canvas &c)
{
  float a = focusA.v, g = 0;   // focused items keep their size
  Rect  q = { sr.x - g, sr.y - g, sr.w + 2 * g, sr.h + 2 * g };
  Col bg = accent ? Mix(th.accent, th.accentHover, a) : Mix(th.ctrl, th.ctrlHover, a);
  Col fg = accent ? th.onAccent : th.text;
  if (!enabled) { bg = th.ctrl; fg = th.textDisabled; }
  c.FillRound(q.x, q.y, q.w, q.h, 8, bg);
  if (!accent) c.StrokeRound(q.x, q.y, q.w, q.h, 8, 1.5f, th.ctrlStroke);
  FocusVisual(c, q, 8, a);
  float tw = TextW(text, STRONG) + (icon != I_NONE ? 40 : 0);
  float x = sr.x + (sr.w - tw) / 2, cy = sr.y + sr.h / 2;
  if (icon != I_NONE) {
    Icon(c, icon, x + 14, cy, 28, fg);
    x += 40;
  }
  Text(c, x, cy - LineH(STRONG) / 2, text, STRONG, fg);
}

void Tile::Draw (Canvas &c)
{
  float a = focusA.v, g = 0;   // focused items keep their size
  Rect  q = { sr.x - g, sr.y - g, sr.w + 2 * g, sr.h + 2 * g };
  if (a > 0.01f) c.Shadow(q.x, q.y + 6, q.w, q.h, 8, 22, Rgb(0x000000, (uint8_t)(110 * a * th.shadow)));
  c.FillRound(q.x, q.y, q.w, q.h, 8, Mix(th.card, th.cardHover, a));
  c.StrokeRound(q.x, q.y, q.w, q.h, 8, 1, th.stroke);
  FocusVisual(c, q, 8, a);
  const float P = kPad, w = sr.w - 2 * P;
  c.FillRound(sr.x + P, sr.y + P, kIcon, kIcon, 8, enabled ? th.accentSoft : th.ctrl);
  Icon(c, icon, sr.x + P + kIcon / 2, sr.y + P + kIcon / 2, 36, enabled ? th.accent : th.textDisabled);
  float y = sr.y + P + kIcon + kGap;
  Text(c, sr.x + P, y, title, SUBTITLE, enabled ? th.text : th.textDisabled, w);
  y += LineH(SUBTITLE) + kGap2;
  Text(c, sr.x + P, y, desc, CAPTION, enabled ? th.text2 : th.textDisabled, w);     // one line, cut with an ellipsis
}

// ---------------------------------------------------------------- scroll view

void ScrollView::Arrange (float x, float y, float w, float h)
{
  Widget::Arrange(x, y, w, h);
  if (kids.empty()) return;
  contentH = kids[0]->Measure(w);
  kids[0]->Arrange(0, 0, w, contentH);
  float mx = std::max(0.0f, contentH - h);
  if (scroll.t > mx) scroll.t = mx;
  if (scroll.v > mx) scroll.v = mx;
}

void ScrollView::Place (float ox, float oy)
{
  sr = { ox + r.x, oy + r.y, r.w, r.h };
  for (Widget *k : kids) k->Place(sr.x, sr.y - roundf(scroll.v));
}

void ScrollView::Draw (Canvas &c)
{
  int s0 = c.cx0, s1 = c.cy0, s2 = c.cx1, s3 = c.cy1;
  c.Clip(sr.x - 24, sr.y - 4, sr.w + 48, sr.h + 4);
  Widget::Draw(c);
  c.cx0 = s0; c.cy0 = s1; c.cx1 = s2; c.cy1 = s3;
  if (contentH > sr.h + 1) {      // Fluent's collapsed scroll indicator
    float th0 = sr.h * sr.h / contentH;
    float y = sr.y + (sr.h - th0) * (scroll.v / (contentH - sr.h));
    c.FillRound(sr.x + sr.w + 30, y, 4, th0, 2, WithA(th.text3, 0.7f));
  }
}

bool ScrollView::Animate (float dt)
{
  bool b = scroll.Step(dt, 12);
  return Widget::Animate(dt) || b;
}

void ScrollView::EnsureVisible (Widget *w, bool instant)
{
  float top = w->sr.y - sr.y + scroll.v, bot = top + w->sr.h;
  float m = 36;
  float t = scroll.t;
  if (top - m < t) t = top - m;
  if (bot + m > t + sr.h) t = bot + m - sr.h;
  if (top < 140) t = 0;              // near the top: show the page header too
  float mx = std::max(0.0f, contentH - sr.h);
  t = std::min(std::max(t, 0.0f), mx);
  scroll.t = t;
  if (instant) scroll.v = t;
}

void ScrollView::ScrollBy (float d)
{
  float mx = std::max(0.0f, contentH - sr.h);
  scroll.t = std::min(std::max(scroll.t + d, 0.0f), mx);
}

// ---------------------------------------------------------------- dialog

Dialog::Dialog (const std::string &t, const std::string &b) : title(t), body(b) {}

Button *Dialog::AddButton (const std::string &t, bool accent, std::function<void ()> cb)
{
  Button *bt = new Button(t, accent);
  bt->onClick = cb;
  Add(bt);
  return bt;
}

void Dialog::Back ()
{
  if (onBack) onBack();
  else root->Close(this);
}

void Dialog::Layout (float sw, float sh)
{
  float w = 960, pad = 48;
  Wrap(body, BODY, w - 2 * pad, lines);
  float h = pad + LineH(TITLE) + 20 + lines.size() * LineH(BODY);
  if (!detail.empty()) h += 12 + LineH(CAPTION);
  if (progress) h += 56;
  h += pad;
  float fh = kids.empty() ? 0 : 112;
  panel = { (sw - w) / 2, (sh - h - fh) / 2, w, h + fh };
  float bw = (w - 2 * pad - 16 * ((float)kids.size() - 1)) / std::max<size_t>(1, kids.size());
  for (size_t i = 0; i < kids.size(); i++) {
    kids[i]->Arrange(panel.x + pad + i * (bw + 16), panel.y + h + 24, bw, 64);
    kids[i]->Place(0, 0);
  }
}

void Dialog::Draw (Canvas &c)
{
  float a = openA.v;
  float sa = c.alpha;
  c.alpha = sa * a;
  c.FillRect(0, 0, (float)c.w, (float)c.h, th.smoke);
  float dy = (1 - a) * 24;
  Rect p = panel;
  p.y += dy;
  c.Shadow(p.x, p.y + 16, p.w, p.h, 8, 48, Rgb(0x000000, (uint8_t)(140 * th.shadow)));
  c.FillRound(p.x, p.y, p.w, p.h, 8, th.dialog);
  if (!kids.empty()) {
    int s0 = c.cx0, s1 = c.cy0, s2 = c.cx1, s3 = c.cy1;
    c.Clip(p.x, p.y + p.h - 112, p.w, 112);
    c.FillRound(p.x, p.y, p.w, p.h, 8, th.dialogFooter);
    c.cx0 = s0; c.cy0 = s1; c.cx1 = s2; c.cy1 = s3;
    c.FillRect(p.x, p.y + p.h - 112, p.w, 1, th.stroke);
  }
  c.StrokeRound(p.x, p.y, p.w, p.h, 8, 1, th.ctrlStroke);
  float x = p.x + 48, y = p.y + 48;
  if (sev >= 0) {
    InfoIcon(c, sev, x + 18, y + LineH(TITLE) / 2, 36);
    x += 56;
  }
  Text(c, x, y, title, TITLE, th.text, p.w - 96);
  x = p.x + 48;
  y += LineH(TITLE) + 20;
  for (auto &l : lines) {
    Text(c, x, y, l, BODY, th.text2);
    y += LineH(BODY);
  }
  if (progress == 1) {
    y += 24;
    ProgressBar(c, x, y, p.w - 96, value, false, Now());
    y += 32;
  } else if (progress == 2) {
    y += 8;
    ProgressRing(c, x + 22, y + 24, 22, Now());
    y += 56;
  }
  if (!detail.empty()) Text(c, x, y + 12, detail, CAPTION, th.text3, p.w - 96);
  for (Widget *k : kids) {
    k->sr.y = k->r.y + dy;
    k->Draw(c);
  }
  c.alpha = sa;
}

// ---------------------------------------------------------------- flyout (ComboBox list)

class FlyItem : public Widget {
public:
  FlyItem (Flyout *f, int i) : fly(f), idx(i) { focusable = true; }
  void Draw (Canvas &c) override
  {
    float a = focusA.v;
    Rect q = { sr.x + 6, sr.y + 3, sr.w - 12, sr.h - 6 };
    if (a > 0.01f) c.FillRound(q.x, q.y, q.w, q.h, 6, WithA(th.ctrlHover, 1));
    FocusVisual(c, q, 6, a);
    if (idx == fly->combo->sel) c.FillRound(q.x + 2, q.y + q.h / 2 - 12, 5, 24, 2.5f, th.accent);
    Text(c, q.x + 28, q.y + (q.h - LineH(BODY)) / 2, fly->combo->opts[idx], BODY, th.text);
  }
  void Activate () override
  {
    Combo *cb = fly->combo;
    cb->sel = idx;
    root->Close(fly);
    if (cb->cb) cb->cb(idx);
  }
  Flyout *fly;
  int     idx;
};

Flyout::Flyout (Combo *cb) : combo(cb)
{
  for (size_t i = 0; i < cb->opts.size(); i++) {
    FlyItem *it = new FlyItem(this, (int)i);
    it->id = "fly" + std::to_string(i);
    Add(it);
  }
}

void Flyout::Back () { root->Close(this); }

void Flyout::Layout (float sw, float sh)
{
  float ih = 68, w = combo->box.w + 24, h = ih * kids.size() + 12;
  float x = combo->box.x - 12, y = combo->box.y + combo->box.h / 2 - 6 - ih * (combo->sel + 0.5f);
  if (y < 40) y = 40;
  if (y + h > sh - 40) y = sh - 40 - h;
  if (x + w > sw - 40) x = sw - 40 - w;
  panel = { x, y, w, h };
  for (size_t i = 0; i < kids.size(); i++) {
    kids[i]->Arrange(x, y + 6 + i * ih, w, ih);
    kids[i]->Place(0, 0);
  }
}

void Flyout::Draw (Canvas &c)
{
  float sa = c.alpha;
  c.alpha = sa * openA.v;
  c.Shadow(panel.x, panel.y + 10, panel.w, panel.h, 8, 32, Rgb(0x000000, (uint8_t)(120 * th.shadow)));
  c.FillRound(panel.x, panel.y, panel.w, panel.h, 8, th.flyout);
  c.StrokeRound(panel.x, panel.y, panel.w, panel.h, 8, 1, th.ctrlStroke);
  Widget::Draw(c);
  c.alpha = sa;
}

// ---------------------------------------------------------------- root

class Pivot : public Widget {
public:
  Pivot (int i) : idx(i) { focusable = true; }
  void Draw (Canvas &c) override
  {
    bool sel = root->CurrentPage() == idx;
    float a = focusA.v;
    if (a > 0.01f) {
      c.FillRound(sr.x, sr.y, sr.w, sr.h, 8, WithA(th.ctrlHover, a));
      FocusVisual(c, sr, 8, a);
    }
    const Page &p = root->pages[idx];
    Col col = sel ? th.text : th.text2;
    Icon(c, p.icon, sr.x + 34, sr.y + sr.h / 2, 28, col);
    Text(c, sr.x + 64, sr.y + (sr.h - LineH(STRONG)) / 2, p.name, STRONG, col);
  }
  void Activate () override { root->SelectPage(idx, true); }
  int idx;
};

Root::Root ()
{
  root = this;
}

void Root::SetPages (const std::vector<Page> &ps)
{
  pages = ps;
  for (Widget *p : pivots) delete p;
  pivots.clear();
  for (size_t i = 0; i < pages.size(); i++) {
    Pivot *p = new Pivot((int)i);
    p->id = "pivot:" + pages[i].id;
    pivots.push_back(p);
  }
  Layout();
}

Widget *Root::Find (Widget *w, const std::string &id)
{
  if (w == nullptr || id.empty()) return nullptr;
  if (w->id == id) return w;
  for (Widget *k : w->kids) {
    Widget *f = Find(k, id);
    if (f) return f;
  }
  return nullptr;
}

void Root::ReplacePage (int i, ScrollView *v)
{
  ScrollView *old = pages[i].view;
  std::string fid = focus ? focus->id : "";
  bool        had = false;
  if (focus && old) {
    Widget *top = focus;
    while (top->parent) top = top->parent;
    had = top == old;
  }
  if (old) {
    v->scroll = old->scroll;
  }
  pages[i].view = v;
  if (had) focus = nullptr;
  // overlays may point into the old tree (a flyout of a combo): drop them
  if (old) {
    for (Overlay *o : overlays) if (o->restore && Find(old, o->restore->id) == o->restore) o->restore = nullptr;
    delete old;
  }
  Layout();
  if (had) {
    Widget *w = Find(v, fid);
    if (!w || !w->enabled) w = FirstIn(v);
    if (overlays.empty()) Focus(w, false);
    else overlays.front()->restore = w;
  }
  dirty = true;
}

bool Root::InPage (Widget *w)
{
  if (pages.empty()) return false;
  Widget *p = w;
  while (p->parent) p = p->parent;
  return p == pages[cur].view;
}

void Root::SelectPage (int i, bool focusContent)
{
  if (i < 0 || i >= (int)pages.size()) return;
  if (focus && InPage(focus)) pages[cur].lastFocus = focus->id;
  cur = i;
  Layout();
  if (focusContent) {
    Widget *w = Find(pages[cur].view, pages[cur].lastFocus);
    if (w == nullptr || !w->Interactive()) w = FirstIn(pages[cur].view);
    Focus(w ? w : pivots[cur]);
  }
  dirty = true;
}

void Root::Focus (Widget *w, bool scroll)
{
  if (w == focus) return;
  focus = gFocus = w;
  if (w && scroll && InPage(w)) pages[cur].view->EnsureVisible(w);
  if (w && InPage(w)) pages[cur].lastFocus = w->id;
  dirty = true;
}

void Root::FocusId (const std::string &id)
{
  Widget *w = Find(pages[cur].view, id);
  if (w && w->enabled) Focus(w);
}

void Root::Push (Overlay *o)
{
  o->restore = focus;
  overlays.push_back(o);
  o->openA.Snap(0);
  o->openA.t = 1;
  o->Layout((float)sw, (float)sh);
  Widget *f = nullptr;
  if (Flyout *fl = dynamic_cast<Flyout *>(o)) f = fl->kids[fl->combo->sel];
  else if (!o->kids.empty()) {
    for (Widget *k : o->kids) if (Button *b = dynamic_cast<Button *>(k)) if (b->accent) f = k;
    if (!f) f = o->kids.back();
  }
  Focus(f, false);
  dirty = true;
}

void Root::Close (Overlay *o)
{
  auto it = std::find(overlays.begin(), overlays.end(), o);
  if (it == overlays.end()) return;
  overlays.erase(it);
  dead.push_back(o);
  Widget *r = o->restore;
  if (!overlays.empty()) {
    if (!r) r = FirstIn(overlays.back());
  } else if (!r || !(InPage(r) || std::find(pivots.begin(), pivots.end(), r) != pivots.end())) {
    r = FirstIn(pages[cur].view);
  }
  focus = gFocus = nullptr;
  Focus(r, false);
  dirty = true;
}

void Root::Info (int sev, const std::string &t, const std::string &m)
{
  infoSev = sev;
  infoTitle = t;
  infoMsg = m;
  infoA.t = 1;
  dirty = true;
}

void Root::HideInfo () { infoA.t = 0; dirty = true; }

void Root::Collect (Widget *w, std::vector<Widget *> &out)
{
  if (!w->visible || !w->enabled) return;
  if (w->Interactive() || (dynamic_cast<Card *>(w) && w->onClick)) out.push_back(w);
  for (Widget *k : w->kids) Collect(k, out);
}

void Root::Scope (std::vector<Widget *> &out)
{
  out.clear();
  if (!overlays.empty()) {
    for (Widget *k : overlays.back()->kids) Collect(k, out);
    return;
  }
  for (Widget *p : pivots) out.push_back(p);
  if (!pages.empty()) Collect(pages[cur].view, out);
}

Widget *Root::FirstIn (Widget *w)
{
  std::vector<Widget *> v;
  if (w) Collect(w, v);
  Widget *best = nullptr;
  for (Widget *c : v) {
    if (!best || c->sr.y < best->sr.y - 1 || (fabsf(c->sr.y - best->sr.y) <= 1 && c->sr.x < best->sr.x)) best = c;
  }
  return best;
}

// Spatial navigation: nearest candidate in the pressed direction, ranked by the
// gap along the axis plus a heavy penalty for being off to the side.
Widget *Root::Spatial (unsigned dir)
{
  std::vector<Widget *> v;
  Scope(v);
  if (!focus) return v.empty() ? nullptr : v[0];
  const Rect &a = focus->sr;
  float acx = a.x + a.w / 2, acy = a.y + a.h / 2;
  // From inside the page, the nav row is only reached once nothing in the page lies that
  // way: cards scrolled out above the view are farther away on screen than the nav row,
  // so a plain nearest-first search jumped to the nav from mid-page.
  bool inPage = overlays.empty() && !pages.empty() && InPage(focus);
  Widget *best = nullptr, *bestNav = nullptr;
  float   bs = 1e30f, bn = 1e30f;
  for (Widget *w : v) {
    if (w == focus) continue;
    const Rect &b = w->sr;
    float bcx = b.x + b.w / 2, bcy = b.y + b.h / 2;
    float gap, ortho, align;
    if (dir == K_DOWN || dir == K_UP) {
      if (dir == K_DOWN && !(bcy > acy + 2 && b.y > a.y + 2)) continue;
      if (dir == K_UP && !(bcy < acy - 2 && b.y + b.h < a.y + a.h - 2)) continue;
      gap   = dir == K_DOWN ? b.y - (a.y + a.h) : a.y - (b.y + b.h);
      ortho = std::max(0.0f, std::max(b.x - (a.x + a.w), a.x - (b.x + b.w)));
      align = fabsf(b.x - a.x);
    } else {
      if (dir == K_RIGHT && !(bcx > acx + 2 && b.x > a.x + 2)) continue;
      if (dir == K_LEFT && !(bcx < acx - 2 && b.x + b.w < a.x + a.w - 2)) continue;
      gap   = dir == K_RIGHT ? b.x - (a.x + a.w) : a.x - (b.x + b.w);
      ortho = std::max(0.0f, std::max(b.y - (a.y + a.h), a.y - (b.y + b.h)));
      align = fabsf(bcy - acy);
    }
    float s = std::max(0.0f, gap) + ortho * 4 + align * 0.05f;
    if (inPage && !InPage(w)) { if (s < bn) { bn = s; bestNav = w; } }
    else if (s < bs) { bs = s; best = w; }
  }
  return best ? best : bestNav;
}

Widget *Root::Hit (float x, float y)
{
  std::vector<Widget *> v;
  Scope(v);
  for (int i = (int)v.size() - 1; i >= 0; i--) {
    Widget *w = v[i];
    if (!w->sr.Has(x, y)) continue;
    if (overlays.empty() && InPage(w)) {
      Rect vr = pages[cur].view->sr;
      if (!vr.Has(x, y)) continue;
    }
    return w;
  }
  return nullptr;
}

void Root::Layout ()
{
  // header: title row, then the pivot row (NavigationView, top)
  float x = safeX - 12;
  for (Widget *p : pivots) {
    Pivot *pv = (Pivot *)p;
    float w = 64 + TextW(pages[pv->idx].name, STRONG) + 20;   // icon starts 20 in: same margin both sides
    p->Arrange(x, safeY + 70, w, 60);
    p->Place(0, 0);
    x += w + 12;
  }
  float infoH = 0;
  if (infoA.v > 0.001f) {
    Wrap(infoMsg, BODY, sw - 2 * safeX - 140 - TextW(infoTitle, STRONG) - 260, infoLines);
    infoH = (std::max(76.0f, 28 + infoLines.size() * LineH(BODY)) + 20) * infoA.v;
  }
  contentTop    = safeY + 70 + 60 + 28 + infoH;
  contentBottom = sh - safeY - 66;
  if (!pages.empty() && pages[cur].view) {
    ScrollView *v = pages[cur].view;
    v->Arrange(safeX, contentTop, sw - 2 * safeX, contentBottom - contentTop);
    v->Place(0, 0);
  }
  for (Overlay *o : overlays) o->Layout((float)sw, (float)sh);
}

bool Root::Update (const Input &in, float dt)
{
  time += dt;
  Layout();
  if (pages.empty()) return false;
  unsigned keys = in.keys;
  bool     wasFocusPivot = std::find(pivots.begin(), pivots.end(), focus) != pivots.end();

  if (in.mouse) {
    if (!mouseSeen || in.moved) dirty = true;
    mouseSeen = true;
    mouseX = in.mx;
    mouseY = in.my;
    Widget *h = Hit((float)in.mx, (float)in.my);
    if (in.moved && h && h != focus && std::find(pivots.begin(), pivots.end(), h) == pivots.end()) Focus(h, false);
    if (in.wheel && overlays.empty()) pages[cur].view->ScrollBy(-in.wheel * 140.0f), dirty = true;
    if (in.lclick) {
      if (h) {
        Focus(h, false);
        h->Activate();
      } else if (!overlays.empty()) {
        Overlay *o = overlays.back();
        Rect p = dynamic_cast<Dialog *>(o) ? ((Dialog *)o)->panel : ((Flyout *)o)->panel;
        if (!p.Has((float)in.mx, (float)in.my) && dynamic_cast<Flyout *>(o)) o->Back();
      }
    }
    if (in.rclick) keys |= K_BACK;
  } else if (mouseSeen) {          // controller or keyboard took over: hide the cursor
    mouseSeen = false;
    dirty = true;
  }

  if (in.scroll != 0 && overlays.empty()) { pages[cur].view->ScrollBy(in.scroll); dirty = true; }

  if (!focus) {
    Widget *f = overlays.empty() ? FirstIn(pages[cur].view) : FirstIn(overlays.back());
    Focus(f ? f : pivots[cur], false);
  }

  if (keys & (K_LB | K_RB)) {
    if (overlays.empty() && pages.size() > 1) {
      int n = (int)pages.size();
      int i = (cur + ((keys & K_RB) ? 1 : n - 1)) % n;
      bool stay = wasFocusPivot;
      SelectPage(i, !stay);
      if (stay) Focus(pivots[i]);
    }
  }
  for (unsigned d : { K_UP, K_DOWN, K_LEFT, K_RIGHT }) {
    if (!(keys & d)) continue;
    if (focus && focus->Key(d)) { dirty = true; continue; }
    Widget *n = Spatial(d);
    if (!n) continue;
    bool toPivot = std::find(pivots.begin(), pivots.end(), n) != pivots.end();
    if (toPivot && !wasFocusPivot) n = pivots[cur];                    // up into the nav: current section
    if (wasFocusPivot && !toPivot) {                                   // down from the nav: where we were
      Widget *w = Find(pages[cur].view, pages[cur].lastFocus);
      if (w && w->Interactive()) n = w;
    }
    Focus(n);
    if (toPivot) SelectPage(((Pivot *)n)->idx, false);
    wasFocusPivot = toPivot;
  }
  if ((keys & K_OK) && focus && focus->enabled) { focus->Activate(); dirty = true; }
  if ((keys & K_X) && focus && focus->onX) { focus->onX(); dirty = true; }
  if (keys & K_Y) {
    if (focus && focus->onY) focus->onY();
    else if (infoA.t > 0 && overlays.empty()) HideInfo();
    dirty = true;
  }
  if (keys & K_BACK) {
    if (!overlays.empty()) overlays.back()->Back();
    else if (wasFocusPivot) {
      if (cur != 0) { SelectPage(0, false); Focus(pivots[0]); }
      else SelectPage(0, true);
    } else if (cur != 0) Focus(pivots[cur]);
    else if (onBackAtHome) onBackAtHome();
    dirty = true;
  }

  // animation tick
  bool busy = false;
  if (!pivots.empty()) {
    Widget *p = pivots[cur];
    float tw = TextW(pages[cur].name, STRONG);
    pillX.t = p->r.x + p->r.w / 2;            // under the middle of icon + label
    pillW.t = std::min(48.0f, tw);
    if (pillW.v == 0) { pillX.Snap(pillX.t); pillW.Snap(pillW.t); }
    busy |= pillX.Step(dt, 14) | pillW.Step(dt, 14);
  }
  busy |= infoA.Step(dt, 12);
  for (Widget *p : pivots) busy |= p->Animate(dt);
  busy |= pages[cur].view->Animate(dt);
  for (Overlay *o : overlays) {
    busy |= o->openA.Step(dt, 16);
    busy |= o->Animate(dt);
  }
  for (Overlay *o : dead) delete o;
  dead.clear();
  bool d = dirty || busy;
  dirty = false;
  return d;
}

void Root::DrawHeader (Canvas &c)
{
  float x = safeX, y = safeY;
  // the 42EDK II mark (tools/mkicon.py): a frame with solid letters, in the text colour
  {
    int lx = (int)x - 4, ly = (int)y;
    for (int j = 0; j < kLogoMaskSize; j++)
      for (int i = 0; i < kLogoMaskSize; i++) {
        uint8_t a = kLogoMask[j * kLogoMaskSize + i];
        int px = lx + i, py = ly + j;
        if (a && px >= c.cx0 && px < c.cx1 && py >= c.cy0 && py < c.cy1) c.Blend(px, py, th.text, a + (a >> 7));
      }
  }
  Text(c, x + 66, y + 28 - LineH(SUBTITLE) / 2, title, SUBTITLE, th.text);
  float bx = x + 66 + TextW(title, SUBTITLE) + 18;
  if (!badge.empty()) {
    float bw = TextW(badge, CAPTION) + 24;
    c.FillRound(bx, y + 14, bw, 30, 15, th.ctrl);
    c.StrokeRound(bx, y + 14, bw, 30, 15, 1, th.ctrlStroke);
    Text(c, bx + 12, y + 29 - LineH(CAPTION) / 2, badge, CAPTION, th.text2);
  }
  float rx = sw - safeX;
  for (int i = (int)status.size() - 1; i >= 0; i--) {
    float w = TextW(status[i], BODY);
    Text(c, rx - w, y + 28 - LineH(BODY) / 2, status[i], BODY, th.text2);
    rx -= w + 20;
    if (i > 0) {
      c.FillRect(rx, y + 16, 1.5f, 24, th.divider);
      rx -= 20;
    }
  }
  for (Widget *p : pivots) p->Draw(c);
  c.FillRound(pillX.v - pillW.v / 2, safeY + 70 + 60 - 6, pillW.v, 5, 2.5f, th.accent);
}

void Root::DrawInfo (Canvas &c)
{
  if (infoA.v <= 0.001f) return;
  float sa = c.alpha;
  c.alpha = sa * infoA.v;
  float h = std::max(76.0f, 28 + infoLines.size() * LineH(BODY));
  float x = safeX, y = safeY + 70 + 60 + 24, w = sw - 2 * safeX;
  Col bg = infoSev == 1 ? th.okBg : infoSev == 2 ? th.warnBg : infoSev == 3 ? th.errBg : th.infoBg;
  c.FillRound(x, y, w, h, 8, bg);
  c.StrokeRound(x, y, w, h, 8, 1, th.stroke);
  InfoIcon(c, infoSev, x + 40, y + 38, 30);
  float tx = x + 76;
  Text(c, tx, y + 38 - LineH(STRONG) / 2, infoTitle, STRONG, th.text);
  tx += TextW(infoTitle, STRONG) + 24;
  float ly = y + 38 - LineH(BODY) / 2;
  for (auto &l : infoLines) {
    Text(c, tx, ly, l, BODY, th.text2);
    ly += LineH(BODY);
  }
  float gw = GlyphW(G_TRIANGLE, 32);
  float hx = x + w - 28 - TextW(hintClose, CAPTION) - gw - 12;
  PadGlyph(c, G_TRIANGLE, hx, y + 38, 32);
  Text(c, hx + gw + 8, y + 38 - LineH(CAPTION) / 2, hintClose, CAPTION, th.text2);
  c.alpha = sa;
}

void Root::DrawFooter (Canvas &c)
{
  float y = sh - safeY - 26;
  c.FillRect(safeX, y - 38, sw - 2 * safeX, 1, th.divider);
  Text(c, safeX, y - LineH(CAPTION) / 2, footerLeft, CAPTION, th.text3, 700);
  std::vector<Hint> h;
  if (focus) focus->Hints(h);
  if (!overlays.empty() || cur != 0 || (focus && InPage(focus) == false)) h.push_back({ G_CIRCLE, hintBack });
  if (overlays.empty()) h.push_back({ G_L1, "" }), h.push_back({ G_R1, hintSection });
  float x = sw - safeX;
  for (int i = (int)h.size() - 1; i >= 0; i--) {
    float tw = h[i].text.empty() ? 0 : TextW(h[i].text, BODY) + 12;
    float gw = GlyphW(h[i].g);
    x -= tw;
    if (tw > 0) Text(c, x + 12, y - LineH(BODY) / 2, h[i].text, BODY, th.text2);
    x -= gw;
    PadGlyph(c, h[i].g, x, y);
    x -= (h[i].g == G_R1) ? 8 : (tw > 0 ? 32 : 8);
  }
}

static std::vector<uint32_t> gBg;
static bool                  gBgDark = false, gBgOk = false;

static void BuildBackground (int w, int h)
{
  // Mica-like: base colour, a wide soft accent wash from the top left and a
  // cooler one from the bottom right, dithered to avoid banding on the TV.
  gBg.resize((size_t)w * h);
  Col b = th.base, t1 = th.baseTint, t2 = th.dark ? Rgb(0x221a2a) : Rgb(0xf3eaf3);
  uint32_t seed = 1234567;
  for (int y = 0; y < h; y++) {
    for (int x = 0; x < w; x++) {
      float dx = x / (float)w, dy = y / (float)h;
      float a1 = 1 - std::min(1.0f, sqrtf(dx * dx * 0.8f + dy * dy * 1.6f));
      float ex = 1 - dx, ey = 1 - dy;
      float a2 = 1 - std::min(1.0f, sqrtf(ex * ex * 1.2f + ey * ey * 1.4f));
      a1 = a1 * a1 * 0.9f;
      a2 = a2 * a2 * 0.7f;
      seed = seed * 1664525u + 1013904223u;
      float n = ((seed >> 24) / 255.0f - 0.5f) * 1.2f;
      float r = b.r + (t1.r - b.r) * a1 + (t2.r - b.r) * a2 + n;
      float g = b.g + (t1.g - b.g) * a1 + (t2.g - b.g) * a2 + n;
      float bl = b.b + (t1.b - b.b) * a1 + (t2.b - b.b) * a2 + n;
      gBg[(size_t)y * w + x] = 0x80000000u | ((uint32_t)std::min(255.0f, std::max(0.0f, r)) << 16) |
                               ((uint32_t)std::min(255.0f, std::max(0.0f, g)) << 8) | (uint32_t)std::min(255.0f, std::max(0.0f, bl));
    }
  }
  gBgDark = th.dark;
  gBgOk = true;
}

void Root::Render (Canvas &c)
{
  if (!gBgOk || gBgDark != th.dark || gBg.size() != (size_t)c.w * c.h) BuildBackground(c.w, c.h);
  Layout();                         // long jobs render without an Update in between
  memcpy(c.px, gBg.data(), gBg.size() * 4);
  c.ResetClip();
  c.alpha = 1;
  DrawHeader(c);
  DrawInfo(c);
  if (!pages.empty() && pages[cur].view) pages[cur].view->Draw(c);
  DrawFooter(c);
  for (Overlay *o : overlays) o->Draw(c);
  if (mouseSeen) {
    float x = (float)mouseX, y = (float)mouseY;
    c.Triangle(x - 1.5f, y - 2.5f, x - 1.5f, y + 29, x + 22, y + 21, Rgb(0x000000));
    c.Triangle(x + 1, y + 2, x + 1, y + 23, x + 16, y + 18.5f, Rgb(0xffffff));
  }
}

}  // namespace ui

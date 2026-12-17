// 42EDK II UI toolkit - a small retained-mode toolkit in the WinUI 3 / Fluent 2
// visual language, laid out for a TV and a gamepad the way the Xbox shell does
// it (10-foot sizes, safe area, reveal-style focus, spatial D-pad navigation,
// L1/R1 section switching, button hints in a footer).
//
// The toolkit knows nothing about the app: pages are trees of widgets built by
// the app, callbacks are std::function.
#pragma once
#include "gfx.h"
#include <functional>
#include <string>
#include <vector>

namespace ui {

// ---------------------------------------------------------------- input
enum Key : unsigned {
  K_UP = 1u << 0, K_DOWN = 1u << 1, K_LEFT = 1u << 2, K_RIGHT = 1u << 3,
  K_OK = 1u << 4,  K_BACK = 1u << 5, K_X = 1u << 6,     K_Y = 1u << 7,
  K_LB = 1u << 8,  K_RB = 1u << 9,
};
struct Input {
  unsigned keys   = 0;          // edge-triggered (auto-repeat already applied)
  bool     mouse  = false;      // a mouse has been seen
  int      mx     = 0, my = 0;
  bool     moved  = false, lclick = false, rclick = false;
  int      wheel  = 0;
  float    scroll = 0;          // pixels to scroll the page this frame (right stick)
};

// ---------------------------------------------------------------- theme
struct Theme {
  bool dark;
  Col  base, baseTint, layer, card, cardHover, cardPressed, stroke, divider;
  Col  text, text2, text3, textDisabled;
  Col  accent, accentHover, onAccent, accentSoft;
  Col  ctrl, ctrlHover, ctrlStroke, knob;
  Col  focus, focusInner, smoke, dialog, dialogFooter, flyout;
  float shadow = 1;                    // strength of drop shadows (light: soft)
  Col  ok, okBg, warn, warnBg, err, errBg, infoBg;
};
extern Theme th;
void ApplyTheme (bool dark);

// ---------------------------------------------------------------- text
enum Style { CAPTION, BODY, STRONG, SUBTITLE, TITLE, DISPLAY };
void  SetFonts (Font *regular, Font *medium);
int   Px (Style s);
float LineH (Style s);
float TextW (const std::string &t, Style s);
// Draws one line at (x, top).  maxW > 0 cuts it with an ellipsis.
float Text (Canvas &c, float x, float y, const std::string &t, Style s, Col col, float maxW = 0);
void  Wrap (const std::string &t, Style s, float w, std::vector<std::string> &out);

// ---------------------------------------------------------------- icons
enum IconId {
  I_NONE, I_POWER, I_USB, I_CLOUD, I_DISK, I_ADD, I_DELETE, I_GEAR, I_INFO, I_GLOBE,
  I_CHIP, I_LOG, I_CHECK, I_WARN, I_ERROR, I_CHEVRON_R, I_CHEVRON_D, I_HOME, I_FOLDER,
  I_THEME, I_GAMEPAD, I_REFRESH, I_FILE,
};
void Icon (Canvas &c, IconId id, float cx, float cy, float s, Col col);
void SetIconFont (Font *icons);        // Fluent System Icons subset (tools/mkicons.sh); without it the icons are drawn from lines

enum Glyph { G_CROSS, G_CIRCLE, G_SQUARE, G_TRIANGLE, G_L1, G_R1, G_DPAD };
float PadGlyph (Canvas &c, Glyph g, float x, float cy, float s = 34);   // returns width
float GlyphW (Glyph g, float s = 34);           // width PadGlyph will take
extern bool keyboardHints;                      // last input came from a keyboard: hints show keys

struct Hint {
  Glyph       g;
  std::string text;
};

// ---------------------------------------------------------------- animation
struct Anim {
  float v = 0, t = 0;
  void  Snap (float x) { v = t = x; }
  bool  Step (float dt, float rate = 14);   // true while still moving
};

struct Rect {
  float x = 0, y = 0, w = 0, h = 0;
  bool  Has (float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
};

// ---------------------------------------------------------------- widgets
class Widget {
public:
  virtual ~Widget ();
  Widget *Add (Widget *w);
  void    Clear ();

  virtual float Measure (float w) { (void)w; return fixedH; }
  virtual void  Arrange (float x, float y, float w, float h) { r.x = x; r.y = y; r.w = w; r.h = h; }
  virtual void  Place (float ox, float oy);
  virtual void  Draw (Canvas &c);
  virtual bool  Animate (float dt);                       // true while animating
  virtual bool  Key (unsigned k) { (void)k; return false; } // left/right inside a control
  virtual void  Activate () { if (onClick) onClick(); }
  virtual void  Hints (std::vector<Hint> &h);
  virtual bool  Interactive () const { return focusable && enabled; }

  bool Focused () const;

  std::string            id;           // keeps focus across rebuilds
  Rect                   r, sr;        // layout rect (parent space) and screen rect
  Widget                *parent  = nullptr;
  std::vector<Widget *>  kids;
  bool                   focusable = false, visible = true, enabled = true;
  float                  fixedH = 0, fixedW = 0, flex = 1;
  Anim                   focusA, hoverA;
  std::function<void ()> onClick, onX, onY;
  std::string            hintOk, hintX, hintY;
};

class Stack : public Widget {
public:
  Stack (bool horizontal, float gap) : horiz(horizontal), gap(gap) {}
  float Measure (float w) override;
  void  Arrange (float x, float y, float w, float h) override;
  bool  horiz;
  float gap, padTop = 0, padBottom = 0;
};

class Label : public Widget {
public:
  Label (const std::string &t, Style s, int tone = 0, bool wrap = true) : text(t), style(s), tone(tone), wrap(wrap) {}
  float Measure (float w) override;
  void  Draw (Canvas &c) override;
  std::string text;
  Style       style;
  int         tone;               // 0 primary, 1 secondary, 2 tertiary, 3 accent, 4 ok, 5 error
  bool        wrap;
  float       topPad = 0;
  std::vector<std::string> lines;
};

// Right-hand side of a SettingsCard.  Not focusable itself: the whole card is
// the focus target (Xbox style) and forwards keys to it.
class Trailing {
public:
  class Card               *owner = nullptr;
  virtual ~Trailing () {}
  virtual float Width () = 0;
  virtual void  Draw (Canvas &c, float x, float cy, bool focused, float hot) = 0;
  virtual bool  Key (unsigned k) { (void)k; return false; }
  virtual bool  Activate () { return false; }             // true: handled
  virtual void  Hints (std::vector<Hint> &h) { (void)h; }
  virtual bool  Animate (float dt) { (void)dt; return false; }
};

class ValueText : public Trailing {
public:
  ValueText (const std::string &t, int tone = 1, IconId ic = I_NONE) : text(t), tone(tone), icon(ic) {}
  float Width () override;
  void  Draw (Canvas &c, float x, float cy, bool focused, float hot) override;
  std::string text;
  int         tone;
  IconId      icon;
};

class Toggle : public Trailing {
public:
  Toggle (bool on, std::function<void (bool)> cb) : on(on), cb(cb) { knob.Snap(on ? 1 : 0); }
  float Width () override;
  void  Draw (Canvas &c, float x, float cy, bool focused, float hot) override;
  bool  Key (unsigned k) override;
  bool  Activate () override;
  bool  Animate (float dt) override;
  void  Hints (std::vector<Hint> &h) override;
  bool                       on;
  std::function<void (bool)> cb;
  Anim                       knob;
  std::string                onText, offText, toggleHint;
};

class Combo : public Trailing {
public:
  Combo (const std::vector<std::string> &opts, int sel, std::function<void (int)> cb) : opts(opts), sel(sel), cb(cb) {}
  float Width () override;
  void  Draw (Canvas &c, float x, float cy, bool focused, float hot) override;
  bool  Key (unsigned k) override;
  bool  Activate () override;
  void  Hints (std::vector<Hint> &h) override;
  std::vector<std::string>  opts;
  int                       sel;
  std::function<void (int)> cb;
  std::string               openHint, changeHint;
  Rect                      box;           // screen rect of the box (for the flyout)
};

class MiniButton : public Trailing {
public:
  MiniButton (const std::string &t, bool accent, IconId ic = I_NONE) : text(t), accent(accent), icon(ic) {}
  float Width () override;
  void  Draw (Canvas &c, float x, float cy, bool focused, float hot) override;
  std::string text;
  bool        accent;
  IconId      icon;
};

class Card : public Widget {
public:
  Card (IconId ic, const std::string &title, const std::string &desc, Trailing *t = nullptr);
  ~Card () override;
  float Measure (float w) override;
  void  Draw (Canvas &c) override;
  bool  Animate (float dt) override;
  bool  Key (unsigned k) override;
  void  Activate () override;
  void  Hints (std::vector<Hint> &h) override;
  IconId      icon;
  std::string title, desc;
  Trailing   *trail;
  bool        chevron = false;     // navigates somewhere
  bool        grouped = false;     // no gap above (expander-like groups)
  Col        *iconTint = nullptr;
  std::vector<std::string> lines;
};

class Button : public Widget {
public:
  Button (const std::string &t, bool accent, IconId ic = I_NONE) : text(t), accent(accent), icon(ic) { focusable = true; }
  float Measure (float w) override;
  void  Draw (Canvas &c) override;
  float PrefW ();
  std::string text;
  bool        accent;
  IconId      icon;
};

class Tile : public Widget {
public:
  // one padding on every side, the height follows the content (icon, title, one line of description)
  static constexpr float kPad = 32, kIcon = 64, kGap = 20, kGap2 = 6;
  Tile (IconId ic, const std::string &title, const std::string &desc) : icon(ic), title(title), desc(desc)
  {
    focusable = true;
    fixedH = kPad + kIcon + kGap + LineH(SUBTITLE) + kGap2 + LineH(CAPTION) + kPad;
  }
  void  Draw (Canvas &c) override;
  IconId      icon;
  std::string title, desc;
};

class ScrollView : public Widget {
public:
  ScrollView () {}
  void  Arrange (float x, float y, float w, float h) override;
  void  Place (float ox, float oy) override;
  void  Draw (Canvas &c) override;
  bool  Animate (float dt) override;
  void  EnsureVisible (Widget *w, bool instant = false);
  void  ScrollBy (float d);
  Anim  scroll;
  float contentH = 0;
};

// Draw helpers shared with the app (custom widgets)
void FocusVisual (Canvas &c, const Rect &r, float radius, float a);
void ProgressBar (Canvas &c, float x, float y, float w, float v, bool indeterminate, float time);
void ProgressRing (Canvas &c, float cx, float cy, float rad, float time);
void InfoIcon (Canvas &c, int sev, float cx, float cy, float s);   // 0 info 1 ok 2 warn 3 err

// ---------------------------------------------------------------- overlays
class Overlay : public Widget {
public:
  virtual void Back () = 0;
  virtual void Layout (float sw, float sh) = 0;
  Anim         openA;
  Widget      *restore = nullptr;    // focus when closed
};

class Dialog : public Overlay {
public:
  Dialog (const std::string &title, const std::string &body);
  void  Layout (float sw, float sh) override;
  void  Draw (Canvas &c) override;
  void  Back () override;
  Button *AddButton (const std::string &t, bool accent, std::function<void ()> cb);
  std::string            title, body, detail;
  int                    progress = 0;       // 0 none, 1 bar, 2 ring
  float                  value = 0;
  int                    sev = -1;           // icon next to the title
  std::function<void ()> onBack;             // Circle / B; default: close
  std::vector<std::string> lines;
  Rect                     panel;
};

class Flyout : public Overlay {
public:
  Flyout (Combo *combo);
  void  Layout (float sw, float sh) override;
  void  Draw (Canvas &c) override;
  void  Back () override;
  Combo *combo;
  Rect   panel;
};

// ---------------------------------------------------------------- root
struct Page {
  std::string id, name;
  IconId      icon;
  ScrollView *view = nullptr;
  std::string lastFocus;
};

class Root {
public:
  Root ();
  void SetPages (const std::vector<Page> &pages);  // takes ownership of the views
  void ReplacePage (int i, ScrollView *v);         // rebuild, keeps focus by id
  void SelectPage (int i, bool focusContent);
  int  CurrentPage () const { return cur; }

  bool Update (const Input &in, float dt);         // true: needs a redraw
  void Render (Canvas &c);

  void Push (Overlay *o);
  void Close (Overlay *o);
  bool HasOverlay () const { return !overlays.empty(); }
  void Focus (Widget *w, bool scroll = true);
  void FocusId (const std::string &id);
  Widget *Find (Widget *root, const std::string &id);

  void Info (int sev, const std::string &title, const std::string &msg);
  void HideInfo ();

  void Invalidate () { dirty = true; }

  std::string           title, badge;
  std::vector<std::string> status;   // right side of the header
  std::string           footerLeft;
  std::string           hintBack, hintSection, hintClose;
  std::function<void ()> onBackAtHome;
  float                 time = 0;
  int                   sw = 1920, sh = 1080;
  float                 safeX = 96, safeY = 48;
  std::vector<Page>     pages;
  bool                  mouseSeen = false;
  int                   mouseX = 0, mouseY = 0;

private:
  void    Layout ();
  void    Scope (std::vector<Widget *> &out);
  void    Collect (Widget *w, std::vector<Widget *> &out);
  Widget *Spatial (unsigned dir);
  Widget *FirstIn (Widget *w);
  Widget *Hit (float x, float y);
  void    DrawHeader (Canvas &c);
  void    DrawFooter (Canvas &c);
  void    DrawInfo (Canvas &c);
  bool    InPage (Widget *w);

  int                    cur = 0;
  std::vector<Widget *>  pivots;
  std::vector<Overlay *> overlays, dead;
  Widget                *focus = nullptr;
  bool                   dirty = true;
  Anim                   pillX, pillW, infoA;
  int                    infoSev = 0;
  std::string            infoTitle, infoMsg;
  std::vector<std::string> infoLines;
  float                  contentTop = 0, contentBottom = 0;
};

extern Root *root;    // the one window
extern bool  confirmCircle;   // Circle is the confirm button (glyphs swap)
float Now ();         // UI time in seconds (for spinners)

}  // namespace ui

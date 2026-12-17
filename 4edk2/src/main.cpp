// 42EDK II ("to EDK II") - PS4 UEFI manager (Orbis homebrew)
//
//  * boots the UEFI firmware (sends the bundled Linux loader payload to the
//    GoldHEN BinLoader on 127.0.0.1:9090; the ps4-uefi loader starts the embedded phase4 + EDK2)
//  * installs / updates the firmware files in /data/linux/boot from USB or HTTP
//  * creates and manages the .img virtual disks under /data/4edk2/img
//  * sets the GPU carve-out the loader reserves (/data/linux/boot/vram.txt)
//
// This file is the console platform layer: VideoOut double buffering, pad /
// keyboard / mouse input.  The UI is src/ui (toolkit) + src/app (pages), the
// actions are src/app/core_*.cpp.
//
// Controls: D-pad / left stick / arrows move focus, L1 / R1 (Q / E, Tab)
// switch sections, Cross / Enter confirm, Circle / Esc / Backspace go back,
// Square / Delete and Triangle are contextual.  Mouse: hover focuses, left
// click activates, right click goes back, wheel scrolls.

#include <orbis/SystemService.h>
#include "app/manager.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <orbis/libkernel.h>
#include <orbis/VideoOut.h>
#include <orbis/Pad.h>
#include <orbis/Keyboard.h>
#include <orbis/UserService.h>
#include <orbis/Sysmodule.h>

#include "ui/ui.h"
#include <orbis/CommonDialog.h>
#include <orbis/MsgDialog.h>
#include "app/app.h"
#include "app/core.h"

#define W 1920
#define H 1080

static const char *kFontRegular = "/app0/assets/fonts/NotoSansJP-Regular.otf";
static const char *kFontMedium  = "/app0/assets/fonts/NotoSansJP-Medium.otf";
static const char *kFontIcons   = "/app0/assets/fonts/FluentIcons.ttf";

// ---------------------------------------------------------------- video

class Video {
public:
  bool Init ()
  {
    handle = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, 0);
    if (handle < 0) return false;
    if (sceKernelCreateEqueue(&flipQueue, "4edk2 flip") < 0) return false;
    sceVideoOutAddFlipEvent(flipQueue, handle, 0);
    size_t fb = (size_t)W * H * 4, align = 0x200000;
    size_t sz = ((fb * 2) + align - 1) / align * align;
    off_t  off = 0;
    if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), sz, align, 3, &off) < 0) return false;
    void *mem = NULL;
    if (sceKernelMapDirectMemory(&mem, sz, 0x33, 0, off, align) < 0) return false;
    bufs[0] = (uint32_t *)mem;
    bufs[1] = (uint32_t *)((char *)mem + ((fb + 0xffff) & ~(size_t)0xffff));
    memset(mem, 0, sz);
    OrbisVideoOutBufferAttribute attr;
    sceVideoOutSetBufferAttribute(&attr, 0x80000000, 1, 0, W, H, W);
    if (sceVideoOutRegisterBuffers(handle, 0, (void **)bufs, 2, &attr) != 0) return false;
    sceVideoOutSetFlipRate(handle, 0);
    return true;
  }

  // The UI renders into cached memory (display memory is write-combined:
  // reading it back for blending would be very slow), then one copy + flip.
  void Present (const uint32_t *src)
  {
    memcpy(bufs[cur], src, (size_t)W * H * 4);
    sceVideoOutSubmitFlip(handle, cur, ORBIS_VIDEO_OUT_FLIP_VSYNC, ++frame);
    for (;;) {
      OrbisVideoOutFlipStatus st;
      sceVideoOutGetFlipStatus(handle, &st);
      if (st.flipArg == frame) break;
      OrbisKernelEvent ev;
      int n;
      if (sceKernelWaitEqueue(flipQueue, &ev, 1, &n, 0) != 0) break;
    }
    cur ^= 1;
  }

private:
  int               handle = -1, cur = 0;
  int64_t           frame = 0;
  OrbisKernelEqueue flipQueue;
  uint32_t         *bufs[2];
};

// ---------------------------------------------------------------- mouse (libSceMouse has no prototypes)

extern "C" int PadSetProcessPrivilege (int) __asm__("scePadSetProcessPrivilege");

struct MouseData {
  uint64_t timestamp;
  uint8_t  connected, pad[3];
  uint32_t buttons;                 // bit0 left, bit1 right, bit2 middle
  int32_t  x, y, wheel, tilt;
  uint8_t  reserve[8];
};
struct MouseOpenParam { uint8_t behaviorFlag; uint8_t reserve[7]; };
extern "C" int32_t sceMouseInit (void);
extern "C" int32_t sceMouseOpen (int32_t user, int32_t type, int32_t index, MouseOpenParam *param);
extern "C" int32_t sceMouseRead (int32_t handle, MouseData *data, int32_t num);
extern "C" int32_t sceMouseClose (int32_t handle);
enum { MOUSE_OPEN_NORMAL = 0, MOUSE_OPEN_MERGED = 1 };   // behaviorFlag: one port / all mice merged

static int      gUser, gPad = -1, gKbd = -1, gMouse = -1;
static int32_t  gMouseLoad, gMouseInit;
static int      gMouseMode = -1, gMouseIdle;
static bool     gMouseData;
static char     gMouseStatus[160] = "mouse: not opened";
static int      gLastDev;                     // last input used: 0 controller, 1 keyboard, 2 mouse
static int      gCurX = W / 2, gCurY = H / 2;
static uint32_t gPrevMouse;

// The library opens, but which port / mode carries the data is not
// documented in the toolchain: walk through them, 3 s each, until one
// delivers (same as before).
static void MouseTry ()
{
  if ((gMouseInit != 0) || gMouseData || ((gMouse >= 0) && (++gMouseIdle <= 180))) return;
  static const struct { int type, index, flag; } kWays[] = {
    { 0, 0, MOUSE_OPEN_NORMAL }, { 0, 0, MOUSE_OPEN_MERGED }, { 0, 1, MOUSE_OPEN_NORMAL },
    { 1, 0, MOUSE_OPEN_NORMAL }, { 1, 0, MOUSE_OPEN_MERGED }, { 0, 2, MOUSE_OPEN_NORMAL },
  };
  if (gMouse >= 0) sceMouseClose(gMouse);
  gMouseMode = (gMouseMode + 1) % (int)(sizeof(kWays) / sizeof(kWays[0]));
  MouseOpenParam mp;
  memset(&mp, 0, sizeof(mp));
  mp.behaviorFlag = (uint8_t)kWays[gMouseMode].flag;
  gMouse     = sceMouseOpen(gUser, kWays[gMouseMode].type, kWays[gMouseMode].index, &mp);
  gMouseIdle = 0;
  snprintf(gMouseStatus, sizeof(gMouseStatus), "mouse: load %x init %x | way %d (type %d index %d flag %d) open %x | no data yet",
           gMouseLoad, gMouseInit, gMouseMode, kWays[gMouseMode].type, kWays[gMouseMode].index, kWays[gMouseMode].flag, gMouse);
  static unsigned logged;
  if (logged++ < 6) core::FileLog("%s", gMouseStatus);
}

// ---------------------------------------------------------------- input

struct Repeat {                     // D-pad / stick / arrow auto-repeat
  float held[4] = { 0, 0, 0, 0 };
  unsigned Step (unsigned down, float dt)
  {
    static const unsigned k[4] = { ui::K_UP, ui::K_DOWN, ui::K_LEFT, ui::K_RIGHT };
    unsigned out = 0;
    for (int i = 0; i < 4; i++) {
      if (!(down & k[i])) { held[i] = 0; continue; }
      float before = held[i];
      held[i] += dt;
      if (before == 0) out |= k[i];
      else if (held[i] > 0.38f) {
        float a = before - 0.38f, b = held[i] - 0.38f;
        if (a < 0 || (int)(a / 0.075f) != (int)(b / 0.075f)) out |= k[i];
      }
    }
    return out;
  }
};

static unsigned gPrevPad;
static uint16_t gPrevKeys[32];
static int      gPrevNKeys;
static Repeat   gRepeat;

static ui::Input Poll (float dt)
{
  ui::Input in;
  unsigned  dirs = 0, press = 0;
  bool      circle = app::ConfirmIsCircle();

  OrbisPadData pd;
  // the pad: reopened every second while it does not answer, every change of its state logged
  static int   padRet = 1, padConn = -1;
  static float padRetry;
  if (gPad < 0) {
    padRetry += dt;
    if (padRetry > 1.0f) {
      padRetry = 0;
      gPad = scePadOpen(gUser, 0, 0, NULL);
      core::FileLog("pad: reopen -> %x", gPad);
    }
  }
  int pr = (gPad >= 0) ? scePadReadState(gPad, &pd) : -1;
  static unsigned padIcpt;
  unsigned icpt = (pr == 0) ? (pd.buttons & 0x80000000u) : 0;
  if (icpt != padIcpt) { core::FileLog("pad: %s by the system", icpt ? "held" : "released"); padIcpt = icpt; }
  if ((pr != padRet) || ((pr == 0) && ((int)pd.connected != padConn))) {
    core::FileLog("pad: read %x connected %d buttons %x", pr, (pr == 0) ? (int)pd.connected : -1, (pr == 0) ? pd.buttons : 0);
    padRet = pr;
    padConn = (pr == 0) ? (int)pd.connected : -1;
  }
  if ((gPad >= 0) && (pr == 0) && pd.connected) {
    unsigned b = pd.buttons & ~0x80000000u, e = b & ~gPrevPad;   // bit 31: intercepted, not a button
    gPrevPad = b;
    // only a change counts as using the pad: a button going down, or a stick leaving the
    // middle.  A button or stick that stays put (R2 at rest reads as held on this pad) kept
    // taking the pad back from the mouse every frame.
    bool stickOut = pd.leftStick.x < 40 || pd.leftStick.x > 215 || pd.leftStick.y < 40 || pd.leftStick.y > 215 ||
                    pd.rightStick.y < 104 || pd.rightStick.y > 152;
    static bool stickWas;
    bool stickNew = stickOut && !stickWas;
    stickWas = stickOut;
    if (e || stickNew)
    {
      if (gLastDev != 0) core::FileLog("input: controller (buttons %x edge %x lx %d ly %d ry %d)", b, e,
                                       pd.leftStick.x, pd.leftStick.y, pd.rightStick.y);
      gLastDev = 0;
      if (ui::keyboardHints) { ui::keyboardHints = false; if (ui::root) ui::root->Invalidate(); }   // the pad again: pad glyphs
    }
    if (b & ORBIS_PAD_BUTTON_UP) dirs |= ui::K_UP;
    if (b & ORBIS_PAD_BUTTON_DOWN) dirs |= ui::K_DOWN;
    if (b & ORBIS_PAD_BUTTON_LEFT) dirs |= ui::K_LEFT;
    if (b & ORBIS_PAD_BUTTON_RIGHT) dirs |= ui::K_RIGHT;
    if (pd.leftStick.y < 40) dirs |= ui::K_UP;
    if (pd.leftStick.y > 215) dirs |= ui::K_DOWN;
    if (pd.leftStick.x < 40) dirs |= ui::K_LEFT;
    if (pd.leftStick.x > 215) dirs |= ui::K_RIGHT;
    {                                                  // right stick: scroll the page, faster further out
      int ry = (int)pd.rightStick.y - 128;
      if (ry > 24 || ry < -24) {
        float v = (ry > 0 ? ry - 24 : ry + 24) / 103.0f;
        in.scroll = v * fabsf(v) * 2200.0f * dt;
      }
    }
    if (e & ORBIS_PAD_BUTTON_CROSS) press |= circle ? ui::K_BACK : ui::K_OK;
    if (e & ORBIS_PAD_BUTTON_CIRCLE) press |= circle ? ui::K_OK : ui::K_BACK;
    if (e & ORBIS_PAD_BUTTON_SQUARE) press |= ui::K_X;
    if (e & ORBIS_PAD_BUTTON_TRIANGLE) press |= ui::K_Y;
    if (e & ORBIS_PAD_BUTTON_L1) press |= ui::K_LB;
    if (e & ORBIS_PAD_BUTTON_R1) press |= ui::K_RB;
  }

  // keyboard: HID usage codes, edge-triggered (arrows held repeat)
  if (gKbd >= 0) {
    OrbisKeyboardData kd;
    if (sceKeyboardReadState(gKbd, &kd) == 0) {
      int n = kd.nkeys < 32 ? kd.nkeys : 32;
      for (int i = 0; i < n; i++) {
        switch (kd.keycodes[i]) {
          case 82: dirs |= ui::K_UP; break;
          case 81: dirs |= ui::K_DOWN; break;
          case 80: dirs |= ui::K_LEFT; break;
          case 79: dirs |= ui::K_RIGHT; break;
        }
        bool held = false;
        for (int j = 0; j < gPrevNKeys; j++) held |= (gPrevKeys[j] == kd.keycodes[i]);
        if (held) continue;
        switch (kd.keycodes[i]) {
          case 40: case 88: case 44: press |= ui::K_OK; break;     // Enter, keypad Enter, Space
          case 41: case 42: press |= ui::K_BACK; break;            // Esc, Backspace
          case 76: press |= ui::K_X; break;                        // Delete
          case 28: press |= ui::K_Y; break;                        // Y (the Triangle button)
          case 20: case 75: press |= ui::K_LB; break;              // Q, Page Up
          case 8: case 78: case 43: press |= ui::K_RB; break;      // E, Page Down, Tab
        }
      }
      // a real key down (nkeys can be non-zero with only empty slots, which kept the key caps
      // up after switching back to the controller)
      // only a newly pressed key with a real HID usage (4..231) counts: slots left over from
      // earlier reports kept switching back to the keyboard while the pad was in use
      int fresh = 0;
      for (int i = 0; i < n; i++) {
        uint16_t kc = kd.keycodes[i];
        if ((kc < 4) || (kc > 231)) continue;
        bool held = false;
        for (int j = 0; j < gPrevNKeys; j++) held |= (gPrevKeys[j] == kc);
        if (!held) fresh = kc;
      }
      if (fresh) {
        if (gLastDev != 1) core::FileLog("input: keyboard (key %d, nkeys %d)", fresh, n);
        gLastDev = 1;
        if (!ui::keyboardHints) { ui::keyboardHints = true; if (ui::root) ui::root->Invalidate(); }   // hints show keys
      }
      gPrevNKeys = n;
      memcpy(gPrevKeys, kd.keycodes, sizeof(gPrevKeys));
    }
  }

  // mouse: move cursor, hover focuses, left click = activate, right = back
  MouseTry();
  if (gMouse >= 0) {
    MouseData md[8];
    int n = sceMouseRead(gMouse, md, 8);
    if ((n != 0) && !gMouseData) {               // first sign of life (or an error code)
      static int lastN;
      if (n != lastN) {
        lastN = n;
        core::FileLog("mouse way %d: read %x connected %d buttons %x dx %d dy %d", gMouseMode, n,
                      (n > 0) ? md[0].connected : -1, (n > 0) ? md[0].buttons : 0, (n > 0) ? md[0].x : 0, (n > 0) ? md[0].y : 0);
      }
      if ((n > 0) && md[0].connected) {
        gMouseData = true;
        snprintf(gMouseStatus, sizeof(gMouseStatus), "mouse: connected (way %d)", gMouseMode);
        core::FileLog("%s", gMouseStatus);
      }
    }
    for (int i = 0; i < n; i++) {
      if (!md[i].connected) continue;
      in.mouse = true;
      // a new sample that moved, scrolled or changed a button; an old report read again
      // (same timestamp) or a resting mouse does not take over from the pad
      static uint64_t lastTs;
      static uint32_t lastBtn;
      bool fresh = (md[i].timestamp != lastTs) && (md[i].x || md[i].y || md[i].wheel || (md[i].buttons != lastBtn));
      lastTs = md[i].timestamp;
      lastBtn = md[i].buttons;
      if (fresh) {
        if (gLastDev != 2) core::FileLog("input: mouse (dx %d dy %d wheel %d buttons %x)", md[i].x, md[i].y, md[i].wheel, md[i].buttons);
        gLastDev = 2;
        if (md[i].x || md[i].y) in.moved = true;
      }
      gCurX += md[i].x;
      gCurY += md[i].y;
      if (gCurX < 0) gCurX = 0;
      if (gCurY < 0) gCurY = 0;
      if (gCurX > W - 1) gCurX = W - 1;
      if (gCurY > H - 1) gCurY = H - 1;
      in.wheel += md[i].wheel;
      uint32_t down = md[i].buttons & ~gPrevMouse;
      gPrevMouse = md[i].buttons;
      if (down & 1) in.lclick = true;
      if (down & 2) in.rclick = true;
    }
    in.mouse = (gLastDev == 2);                  // the cursor shows only while the mouse is the device in use
    in.mx = gCurX;
    in.my = gCurY;
  }

  // hints follow the device in use: key caps for keyboard and mouse, pad glyphs for the pad
  bool kh = (gLastDev != 0);
  if (kh != ui::keyboardHints) { ui::keyboardHints = kh; if (ui::root) ui::root->Invalidate(); }

  in.keys = press | gRepeat.Step(dirs, dt);
  return in;
}

// Back button pressed since the last call (long jobs poll this).
static bool PollCancel ()
{
  ui::Input in = Poll(0);
  return (in.keys & ui::K_BACK) != 0;
}

// ---------------------------------------------------------------- main

static Video    gVideo;
static uint32_t *gBack;
static Canvas   gCanvas;

static void RenderNow ()
{
  app::Render(gCanvas);
  gVideo.Present(gBack);
}

// Service native dialogs once per frame. Keep parameters and text alive until
// FINISHED and terminate each session before opening another one.
static bool OpenMessage(const std::string &text, bool question, bool progress)
{
  static bool loaded, common;
  static OrbisMsgDialogParam param;
  static OrbisMsgDialogUserMessageParam user;
  static OrbisMsgDialogProgressBarParam bar;
  static std::string body;
  int rc;
  if (!loaded) {
    rc = sceSysmoduleLoadModule(ORBIS_SYSMODULE_MESSAGE_DIALOG);
    if (rc < 0) { core::LogMsg(true, "MsgDialog module: 0x%x", rc); return false; }
    loaded = true;
  }
  if (!common) {
    rc = sceCommonDialogInitialize();
    if (rc < 0) { core::LogMsg(true, "CommonDialog init: 0x%x", rc); return false; }
    common = true;
  }
  rc = sceMsgDialogInitialize();
  if (rc < 0) { core::LogMsg(true, "MsgDialog init: 0x%x", rc); return false; }
  body = text;
  param = {};
  user = {};
  param.baseParam.size = sizeof(param.baseParam);
  param.baseParam.magic = ORBIS_COMMON_DIALOG_MAGIC_NUMBER + (uint32_t)(uintptr_t)&param.baseParam;
  param.size = sizeof(param);
  if (progress) {
    bar = {};
    param.mode = ORBIS_MSG_DIALOG_MODE_PROGRESS_BAR;
    bar.barType = ORBIS_MSG_DIALOG_PROGRESSBAR_TYPE_PERCENTAGE_CANCEL;
    bar.msg = body.c_str();
    param.progBarParam = &bar;
  } else {
    param.mode = ORBIS_MSG_DIALOG_MODE_USER_MSG;
    user.buttonType = question ? ORBIS_MSG_DIALOG_BUTTON_TYPE_YESNO_FOCUS_NO : ORBIS_MSG_DIALOG_BUTTON_TYPE_OK;
    user.msg = body.c_str();
    param.userMsgParam = &user;
  }
  rc = sceMsgDialogOpen(&param);
  if (rc >= 0) return true;
  core::LogMsg(true, "MsgDialog open: 0x%x", rc);
  sceMsgDialogTerminate();
  return false;
}

// The worker owns network and disk operations. Service the system UI once
// per frame, including its asynchronous close before opening a result dialog.
static int PollProgress(int percent, const char *label)
{
  static bool closing;
  static int last = -1;
  static unsigned waiting;
  auto status = sceMsgDialogUpdateStatus();
  if (status == ORBIS_COMMON_DIALOG_STATUS_INITIALIZED && ++waiting < 120) return 1;
  if (status == ORBIS_COMMON_DIALOG_STATUS_RUNNING) {
    if (!closing && percent < 0) {
      sceMsgDialogClose();
      closing = true;
      waiting = 0;
    }
    if (!closing && percent != last) {
      if (label) sceMsgDialogProgressBarSetMsg(0, label);
      sceMsgDialogProgressBarSetValue(0, percent);
      last = percent;
    }
    if (!closing || ++waiting < 120) return 1;
  }
  int result = (closing || percent < 0) ? -1 : 0;
  sceMsgDialogTerminate();
  closing = false;
  waiting = 0;
  last = -1;
  return result;
}

static int PollMessage()
{
  static unsigned starting;
  auto status = sceMsgDialogUpdateStatus();
  if (status == ORBIS_COMMON_DIALOG_STATUS_INITIALIZED && ++starting < 120) return -1;
  starting = 0;
  if (status == ORBIS_COMMON_DIALOG_STATUS_RUNNING) return -1;
  OrbisMsgDialogResult result = {};
  int rc = status == ORBIS_COMMON_DIALOG_STATUS_FINISHED ? sceMsgDialogGetResult(&result) : -1;
  sceMsgDialogClose();
  sceMsgDialogTerminate();
  if (rc < 0) { core::LogMsg(true, "MsgDialog result: 0x%x (status %d)", rc, (int)status); return -2; }
  return result.result == ORBIS_COMMON_DIALOG_RESULT_OK && result.buttonId == ORBIS_MSG_DIALOG_BUTTON_ID_YES;
}

int main (void)
{
#ifndef UPDATED_MANAGER
  core::LaunchManager();
#endif
  setvbuf(stdout, NULL, _IONBF, 0);
  if (!gVideo.Init()) {
    for (;;) {}
  }
  gBack = (uint32_t *)malloc((size_t)W * H * 4);
  gCanvas.Init(gBack, W, H);

  OrbisUserServiceInitializeParams up;
  up.priority = ORBIS_KERNEL_PRIO_FIFO_LOWEST;
  sceUserServiceInitialize(&up);
  sceUserServiceGetInitialUser(&gUser);
  scePadInit();
  int hs = sceSystemServiceHideSplashScreen();      // the system keeps the pad while its splash is up
  // without the process privilege the system keeps the pad (bit 31, "intercepted") for
  // several seconds after start, while keyboard and mouse answer at once
  int pp = PadSetProcessPrivilege(1);
  gPad = scePadOpen(gUser, 0, 0, NULL);
  core::FileLog("pad: init, splash hidden %x, privilege %x, open -> %x (user %x)", hs, pp, gPad, gUser);
  if (sceSysmoduleLoadModule(ORBIS_SYSMODULE_KEYBOARD) == 0 && sceKeyboardInit() == 0) {
    gKbd = sceKeyboardOpen(gUser, 0, 0, NULL);
  }
  gMouseLoad = (int32_t)sceSysmoduleLoadModule(ORBIS_SYSMODULE_MOUSE);
  gMouseInit = (gMouseLoad == 0) ? sceMouseInit() : -1;
  snprintf(gMouseStatus, sizeof(gMouseStatus), "mouse: load %x init %x", gMouseLoad, gMouseInit);
  core::FileLog("%s (user %x)", gMouseStatus, gUser);

  static Font reg, med;
  if (!reg.Load(kFontRegular)) core::FileLog("font: cannot load %s", kFontRegular);
  if (!med.Load(kFontMedium)) core::FileLog("font: cannot load %s", kFontMedium);
  ui::SetFonts(&reg, &med);
  static Font ico;
  if (!ico.Load(kFontIcons)) core::FileLog("font: cannot load %s", kFontIcons);
  ui::SetIconFont(&ico);

  static app::Platform plat;
  plat.message = [](const std::string &msg, bool ask) { return OpenMessage(msg, ask, false); };
  plat.openProgress = [](const std::string &msg) { return OpenMessage(msg, false, true); };
  plat.pollProgress = PollProgress;
  plat.pollMessage = PollMessage;
  plat.renderNow   = RenderNow;
  plat.pollCancel  = PollCancel;
  plat.inputStatus = []() {
    static const char *dev[3] = { "controller", "keyboard", "mouse" };
    return std::string("in use: ") + dev[gLastDev] + "  |  " + gMouseStatus;
  };
  plat.version     = APP_VERSION;
  plat.settingsFile = std::string(core::kAppDir) + "/ui.txt";
  app::Init(&plat);
#ifdef UPDATED_MANAGER
  RenderNow();
  core::ConfirmManager();
  core::FileLog("42EDK II updated manager %s running", APP_VERSION);
#endif

  uint64_t last = sceKernelGetProcessTime();
  for (;;) {
    uint64_t now = sceKernelGetProcessTime();
    float    dt  = (now - last) / 1e6f;
    if (dt > 0.1f) dt = 0.1f;
    last = now;
    ui::Input in = Poll(dt);
    if (app::Frame(in, dt)) {
      RenderNow();                  // waits for the flip: paces at the display rate
    } else {
      sceKernelUsleep(16000);       // idle: nothing changed, keep the last frame up
    }
  }
}

// 42EDK II - the app: pages built from the UI toolkit, wired to core actions.
#pragma once
#include "../ui/ui.h"
#include <functional>
#include <string>

namespace app {

struct Platform {
  std::function<bool (const std::string &, bool)> message;
  std::function<bool (const std::string &)> openProgress;
  std::function<int (int, const char *)> pollProgress; // 1 active, 0 cancelled, -1 closed
  std::function<int ()> pollMessage; // -2 error, -1 waiting, 0 no, 1 yes
  std::function<void ()>        renderNow;     // draw + flip one frame immediately (long jobs)
  std::function<bool ()>        pollCancel;    // Circle / Esc pressed since the last call
  std::function<std::string ()> inputStatus;   // mouse/keyboard state line
  std::string                   version;
  std::string                   settingsFile;  // ui.txt (language, theme, confirm button)
};

void Init (Platform *p);
bool Frame (const ui::Input &in, float dt);   // true: redraw
void Render (Canvas &c);
bool ConfirmIsCircle ();

}  // namespace app

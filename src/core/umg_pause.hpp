#pragma once
// R066: pause menu over a blurred backdrop. The menu paints only the part above its full-screen
// BackgroundBlur, then the windows over it; the backend cache holds the blurred background.
namespace pv::ui {
struct Widget;
namespace pauseui {
void setOverlayTop(Widget* top);   // nullptr: normal rendering
Widget* overlayTop();
void setSkipUntilBlur(bool skip);
bool skipUntilBlur();
}
}

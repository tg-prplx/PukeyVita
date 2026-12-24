// Game settings screen and BCS_Setting*/UserSettings natives (R035, task_settings).
// The settings widget (WB_Setting from DefaultGame.ini BCS_DeveloperSettings_UserSettings),
// its ViewModel and the values persisted in GameUserSettings live here. Values are stored in
// the VM object BCS_GameUserSettings and in a text file next to the save file.
#pragma once
#include <functional>
#include <string>

namespace pv::vm { class Machine; class Marker; }
namespace pv::ui { class Screen; struct Widget; }

namespace pv::settings {
// Registers the settings natives on the VM and installs the UI hooks (called from
// Screen::attach after the UMG natives). defaultGameIni is the text of DefaultGame.ini.
void attach(pv::vm::Machine& m, pv::ui::Screen& s, const std::string& defaultGameIni);
void mark(pv::vm::Machine& m, pv::vm::Marker& marker);      // the windows it holds (collect.cpp)
// Called from Screen::nativePreConstruct (after the Blueprint event) for native widgets.
void nativeConstruct(pv::ui::Screen& s, pv::ui::Widget& w, const std::string& nativeClass);
// Input of the settings screen and the pause menu (R061, R078): each returns true when used.
bool uiOpen(pv::vm::Machine& m);
bool pause(pv::vm::Machine& m);
bool back(pv::vm::Machine& m);
bool tabStep(pv::vm::Machine& m, int delta);
bool gridMove(pv::vm::Machine& m, int dx, int dy);
bool pointer(pv::vm::Machine& m, double x, double y, bool press);
bool adjusting(pv::vm::Machine& m);               // a slider takes left/right
// The pause menu for gamemenu.cpp (R078): its order in the viewport (over WB_Choise 10000), the
// open menu or nullptr, closing it, and its buttons "tricks", "title" and "quit".
constexpr int kMenuOrder = 15000;
pv::ui::Widget* gameMenu(pv::vm::Machine& m);
void closeMenu(pv::vm::Machine& m);
void updateMenu(pv::vm::Machine& m);              // texts and badges again
void onMenuButton(pv::vm::Machine& m, std::function<void(pv::ui::Widget& menu, const std::string& button)> f);
void onMenuShown(pv::vm::Machine& m, std::function<void(pv::ui::Widget& menu)> f);
}

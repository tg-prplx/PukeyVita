#pragma once
#include "core/umg.hpp"
#include "core/vm.hpp"
#include <string>
#include <vector>

// Staff roll (R078): BCS_StaffRollWidget over a BCS_StaffRollDataAsset, for the credits window of
// the title menu (BCS_CreditsDialog) and for the PlayStaffRoll command of the event scripts.
// Only the lines near the screen exist as widgets: the table has more than a thousand rows.
namespace pv::game {
class StaffRoll {
public:
    void attach(pv::vm::Machine& m,pv::ui::Screen& s);
    // PlayStaffRoll: full screen over everything; false when the data asset cannot be read.
    bool play(int dataObject,double fadeSeconds,bool keepOnEnd);
    // A credits window that has just been put on the screen.
    bool open(pv::ui::Widget& dialog);
    void tick(double dt);
    void skip();                                    // the skip button of a script roll
    void scroll(double units);                      // credits window: up/down
    void reset();
    void mark(pv::vm::Marker& m);                   // collect.cpp
    bool playing() const { return overlay!=nullptr && !finished; }   // a script waits for this
    bool dialogOpen() const;
private:
    struct Style { double size=32; pv::io::Value color; };
    struct Cell { std::string text; Style style; int align=0; };     // align: -1 left column, 0 centre, 1 right column
    struct Line { double y=0, height=0; std::vector<Cell> cells; int image=-1; double imageW=0, imageH=0; };
    struct Slot { pv::ui::Widget* widget; int line; bool image; };
    pv::vm::Machine* vm=nullptr;
    pv::ui::Screen* screen=nullptr;
    pv::ui::Widget* overlay=nullptr;                // script roll
    pv::ui::Widget* dialog=nullptr;                 // credits window
    pv::ui::Widget* lines=nullptr;                  // canvas moved by its render transform
    std::vector<Line> content;
    std::vector<Slot> pool;
    pv::io::Value font;
    double total=0, viewWidth=1920, viewHeight=1080, speed=245, position=0, hold=0, fade=0, fadeLength=0, delay=0;
    double columnGap=40;
    bool finished=false, keep=false, skippable=true, button=false, quiet=false;
    double musicFade=1;                             // SkipBGMFadeSeconds
    void fadeMusic();
    bool load(int dataObject);
    void place();
    pv::ui::Widget* take(int line,bool image);
};
}

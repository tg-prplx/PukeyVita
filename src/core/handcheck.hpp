#pragma once
#include "core/umg.hpp"
#include "core/vm.hpp"
#include <vector>

// The "View Hand" window (BCS_HandCheckWidget, R088). Its asset holds a frame and a back button only:
// the cards, the description under them and the pad proxy of its "?" are taken over from the widget
// that shows the hand in a match, so the hand lies in both exactly the same way.
namespace pv::game {
class HandCheck {
public:
    void attach(pv::vm::Machine& m,pv::ui::Screen& s) { vm=&m; screen=&s; }
    void fill(pv::ui::Widget& overlay);             // before the window is shown, x64 0x144E85B70
    void shown();                                   // in the viewport: the first card has the focus
    void reset();
    void mark(pv::vm::Marker& m);                   // collect.cpp
    bool open() const { return window!=nullptr; }
    void tick();                                    // x64 0x144E875C0
    bool steer(int dx,int dy);                      // x64 0x144E87A30, 0x144E859B0
    bool accept();                                  // false: the back button, the window closes
private:
    pv::vm::Machine* vm=nullptr;
    pv::ui::Screen* screen=nullptr;
    pv::ui::Widget* window=nullptr;
    pv::ui::Widget* dialogue=nullptr;
    pv::ui::Widget* help=nullptr;                   // HelpNav_DrunkTrick over the "?" of the description
    pv::ui::Widget* back=nullptr;
    std::vector<pv::ui::Widget*> cards;
    pv::ui::Widget* last=nullptr;                   // the card that had the focus last
    pv::ui::Widget* described=nullptr;
    pv::ui::Widget* enlarged=nullptr;
    enum class From { Other, Card, FirstCard } cameFrom=From::Other;    // how the back button got the focus
    bool fresh=false;
    bool helpShown() const;
    void describe(pv::ui::Widget* card);
};
}
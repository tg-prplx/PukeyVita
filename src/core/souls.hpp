#pragma once
#include "core/umg.hpp"
#include "core/vm.hpp"
#include <vector>

// Souls drunk in this run, as windows show them (R083): the row of BCS_GameMenuSoulButton in the
// pause menu and in the result of a soul, and that result window (BCS_SoulResultWidget) itself.
namespace pv::game {
class MainGame;
class SoulShelf {
public:
    void attach(pv::vm::Machine& m,pv::ui::Screen& s,MainGame& g) { vm=&m; screen=&s; game=&g; }
    void fill(pv::ui::Widget& window);
    void clear();
    void mark(pv::vm::Marker& m);                   // collect.cpp
    void tick(double dt);                           // frames of the icons
    bool holds(const pv::ui::Widget* button) const;
    pv::ui::Widget* shown() const { return described; }
    void describe(pv::ui::Widget* button);          // SoulPopup with the texts of the soul; null hides it
private:
    struct Button { pv::ui::Widget* widget; pv::vm::Instance* soul; int book; int sprite; };
    pv::vm::Machine* vm=nullptr;
    pv::ui::Screen* screen=nullptr;
    MainGame* game=nullptr;
    pv::ui::Widget* window=nullptr;
    pv::ui::Widget* described=nullptr;
    std::vector<Button> buttons;
    double time=0;
    void paint(Button& button);
    void numbers();
};
class SoulResult {
public:
    void attach(pv::vm::Machine& m,pv::ui::Screen& s,MainGame& g) { vm=&m; screen=&s; shelf.attach(m,s,g); }
    void show(pv::ui::Widget& w);                   // already in the viewport
    bool open() const { return window!=nullptr; }
    void reset() { window=nullptr; shelf.clear(); }
    void mark(pv::vm::Marker& m);
    void tick(double dt) { if (window) shelf.tick(dt); }
    void accept();
    void close();
private:
    pv::vm::Machine* vm=nullptr;
    pv::ui::Screen* screen=nullptr;
    pv::ui::Widget* window=nullptr;                 // WB_SoulResult
    SoulShelf shelf;
};
}
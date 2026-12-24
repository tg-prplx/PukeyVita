#pragma once
#include "core/umg.hpp"
#include "core/vm.hpp"
#include <vector>

// The memos collected in the search (R083): BCS_TipsListWidget, opened by ShowTipsList. Pages of
// entries, the text of an acquired one in a window over the list.
namespace pv::game {
class MainGame;
class Tips {
public:
    void attach(pv::vm::Machine& m,pv::ui::Screen& s,MainGame& g) { vm=&m; screen=&s; game=&g; }
    bool show(int widgetClass,int dialogClass);     // the script waits while open()
    bool open() const { return list!=nullptr; }
    void reset();                                   // new world: the viewport is already empty
    void mark(pv::vm::Marker& m);                   // collect.cpp
    bool move(int dx,int dy);
    void accept();
    void back();
private:
    struct Entry { pv::ui::Widget* widget; const pv::io::Value* data; bool acquired; };
    pv::vm::Machine* vm=nullptr;
    pv::ui::Screen* screen=nullptr;
    MainGame* game=nullptr;
    pv::ui::Widget* list=nullptr;                   // WB_TipsList
    pv::ui::Widget* text=nullptr;                   // WB_TutorialDialog over it
    pv::ui::Widget* reading=nullptr;                // entry whose text is shown
    int dialogClass=-1, page=0, pages=1, columns=2;
    std::vector<Entry> entries;                     // of the page shown
    const pv::io::Value* data() const;              // DA_Tips.Entries
    void fill();
    bool turn(int step);
    void read(Entry& entry);
    std::string words(const pv::io::Value& entry,const char* suffix,const char* own) const;
};
}
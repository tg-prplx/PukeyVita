#pragma once
#include "core/souls.hpp"
#include "core/umg.hpp"
#include "core/vm.hpp"
#include <functional>
#include <string>
#include <vector>

// Windows the pause menu opens (R078): the trick list (BCS_TrickListWidget) with the ranks of a
// card, and leaving to the title or out of the game after a confirmation. The menu itself and the
// settings are in settings.cpp.
namespace pv::game {
class Chobi;
class MainGame;
// One WB_TrickList_RankPanel: name, description and needed alcohol of a rank. The labels and the
// formats are texts of the window it stands in.
void fillRankPanel(pv::vm::Machine& vm,pv::ui::Screen& screen,MainGame& game,pv::ui::Widget& panel,
                   const pv::ui::Widget& window,pv::vm::Instance* item,std::int64_t rank);
class GameMenu {
public:
    void attach(pv::vm::Machine& m,pv::ui::Screen& s,MainGame& g,Chobi& c);
    std::function<void(const std::string& map,const std::string& options)> travel;
    std::function<void()> quit;                     // the exit script has ended
    void tick(double dt);
    void reset();                                   // new world: the viewport is already empty
    void mark(pv::vm::Marker& m);                   // collect.cpp
    // BCS_GameMenuWidget: the answer to a confirmation opened with this request.
    void answered(const std::string& request);
    bool leaving() const { return curtain!=nullptr; }   // the exit script runs: no input
    // Input of the trick list: true when used.
    bool accept();
    bool back();
    bool ranksOpen() const { return ranks; }
    // BCS_SoulTrickResultWidget: the same list with an OK button, after a soul that changed tricks.
    void openResult(pv::ui::Widget& window);
    bool resultOpen() const { return forSoul; }
private:
    pv::vm::Machine* vm=nullptr;
    pv::ui::Screen* screen=nullptr;
    MainGame* game=nullptr;
    Chobi* chobi=nullptr;
    pv::ui::Widget* curtain=nullptr;                // black picture over everything on exit
    double curtainTime=0;
    bool gone=false;                                // quit() was called
    pv::ui::Widget* list=nullptr;                   // WB_TrickList
    struct Card { pv::ui::Widget* widget; pv::vm::Instance* item; double scale; };
    std::vector<Card> cards;
    std::vector<pv::ui::Widget*> panels;            // one per rank
    pv::ui::Widget* chosen=nullptr;                 // card whose ranks are shown
    bool ranks=false;
    bool forSoul=false;                             // the list is the result of a soul
    double resultTime=0;
    SoulShelf shelf;                                // of the pause menu
    bool listOpen() const;
    void openTricks(pv::ui::Widget& window);        // the window is already in the viewport
    void paintCard(Card& card);
    void showRanks(Card& card);
    void closeRanks();
    void leaveGame();
    void visible(const char* name,int visibility);
};
}

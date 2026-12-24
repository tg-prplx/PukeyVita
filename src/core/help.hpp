#pragma once
#include "core/umg.hpp"
#include "core/vm.hpp"
#include <string>

// Help windows of the original (R078): the "?" buttons (BCS_HelpOpenButton), the pad proxies of
// the choice screen (HelpNav_*), BCS_HelpDialogLibrary, and the two windows the game opens by
// itself: the rules at the first board choice and the level help at the first growth screen.
namespace pv::game {
class Chobi;
class MainGame;
// PV_TEST_BLIND=1: regressions that replay recorded blind inputs. The windows that open by
// themselves and the single-glass wait stay off, so old recordings remain comparable.
bool blindInput();
// WB_TutorialDialog with its texts; an empty title collapses the title band and an empty button
// text keeps the text of the asset (SetDialogInfo, x64 0x144D9BB50).
pv::ui::Widget* openTutorialDialog(pv::vm::Machine& vm,pv::ui::Screen& screen,int widgetClass,
    const std::string& title,const std::string& body,const std::string& button,int zOrder);
class Help {
public:
    // EBCS_HelpKind (x64 0x144E68000).
    enum HelpKind { DrinkDeck=0, FamTrick=1, Round=2, Coin=3, DrunkTrick=4, ActiveFamTrick=5, NoHelp=6,
                BarDrink=7, Level=8, SoulTrick=9 };
    void attach(pv::vm::Machine& m,pv::ui::Screen& s,MainGame& g,Chobi& c);
    void tick(double dt);
    void reset();                                   // new world: the viewport is already empty
    void mark(pv::vm::Marker& m);                   // collect.cpp
    bool open() const { return dialog!=nullptr; }
    bool canShow(int kind);                         // CanShowHelp, x64 0x144E673A0
    bool show(int kind,int index=0) { return show(kind,index,nullptr); }   // ShowHelp, x64 0x144E684C0
    bool confirm();                                 // OK or back; true when a window was open
    bool acceptProxy();                             // confirm on a HelpNav_* component
    bool onHandButton() const { return handNav && screen->navCurrent==handNav; }
    bool steer(int dx,int dy);                      // the way to the "?" from the hand of a match, x64 0x144E73310
    pv::vm::Instance* bottleAt(double x,double y) const;    // the bottle under the pointer (1920 x 1080)
    void openFrom(pv::ui::Widget& button);          // a pressed BCS_HelpOpenButton
    // The pause menu may be opened (x64 0x144DBE630): no script runs and no window is open; in a match
    // only while the bottles or a glass are chosen. Its button follows 0.3 s later (0x144E5E090).
    bool menuAllowed() const;
private:
    struct Button { pv::ui::Widget* widget; int kind; };
    pv::vm::Machine* vm=nullptr;
    pv::ui::Screen* screen=nullptr;
    MainGame* game=nullptr;
    Chobi* chobi=nullptr;
    pv::ui::Widget* dialog=nullptr;
    pv::ui::Widget* returnTo=nullptr;               // component focused before the window
    pv::ui::Widget* lit=nullptr;                    // "?" button under the focused proxy
    pv::ui::Widget* handCard=nullptr;               // the card of the hand the proxies are reached from
    pv::io::Value litStyle;                         // its own WidgetStyle
    double boardTime=0, growthTime=0;
    double menuTime=0;                              // seconds menuAllowed() has been true
    double dialogTime=0;                            // the rule and the trick window fade in
    bool fades=false;
    unsigned shownKinds=~0u;                        // kinds the "?" buttons were last shown for
    std::size_t shownWindows=0;
    double shownAge=0;
    std::vector<Button> buttons() const;            // visible "?" buttons in drawing order
    bool available(int kind);                       // canShow without the check for an open window
    void updateButtons(double dt);
    pv::ui::Widget* openRule(int index,const pv::ui::Widget* button);
    pv::ui::Widget* openTricks(const pv::ui::Widget* button);
    int windowClass(const char* property,int kind,const pv::ui::Widget* button) const;
    bool show(int kind,int index,const pv::ui::Widget* button);
    pv::vm::Instance* progress() const;
    bool seen(const char* flag) const;
    // The choice screen of a match (help_board.cpp).
    struct Bottle { pv::ui::Widget* nav; pv::vm::Instance* drink; };
    pv::ui::Widget* choice=nullptr;                 // the window the components below belong to
    pv::ui::Widget* handNav=nullptr;                // over "View Hand"
    pv::ui::Widget* handButton=nullptr;
    pv::ui::Widget* soulNav=nullptr;                // over the "?" of an offered soul
    pv::ui::Widget* lastButton=nullptr;             // NavButtonLeft or NavButtonRight
    std::vector<Bottle> bottles;
    pv::vm::Instance* padBottle=nullptr;
    std::size_t lastBottle=0;
    bool bottleSeen=false;
    void forgetBoard();
    bool isBoardProxy(const pv::ui::Widget* w) const;
    pv::ui::Widget* makeProxy(pv::ui::Widget& window);
    void placeProxy(pv::ui::Widget& nav,double x,double y,double w,double h);
    void updateBoard(pv::ui::Widget* top);
    bool steerBoard(pv::ui::Widget& top,int dx,int dy);
    void updateProxies();
    void light(pv::ui::Widget* button);
};
}

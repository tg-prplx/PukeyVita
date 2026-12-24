// The pad on the choice screen of a match (BCS_HandChoiceWidget, R088): besides its two buttons it reaches
// the "?" of the windows below, the bottles on the shelf and "View Hand". The bottle under the focus is
// shown on the back of the scoreboard, as under the mouse cursor. Places 0x144E53790, focus 0x144E53470,
// ways between them 0x144E50610, "View Hand" 0x144E543F0.
#include "core/help.hpp"
#include "core/maingame.hpp"
#include <algorithm>
#include <functional>

namespace pv::game {
using namespace pv::vm;
using pv::io::Instance;
using pv::io::Kind;
using pv::io::Value;
using pv::ui::Widget;
namespace {
const char* const phaseBoard="Bacchus.MainGame.State.PlayDrinkToBoard";
void reveal(pv::ui::Screen& screen,Widget& w,bool on) {
    const Value* v=screen.get(w,"Visibility");
    const int now=v && v->kind!=Kind::unknown ? int(integer(*v)) : 0, want=on ? 0 : 1;
    if (now==want) return;
    Value n=makeInt(want);
    n.name="Visibility";
    w.values["Visibility"]=std::move(n);
    w.touch();
    screen.touchLayout();
}
}
void Help::forgetBoard() {
    choice=handNav=soulNav=handButton=lastButton=nullptr;
    bottles.clear();
    padBottle=nullptr;
    lastBottle=0;
    bottleSeen=false;
}
bool Help::isBoardProxy(const Widget* w) const {
    return w && (w==handNav || w==soulNav || std::any_of(bottles.begin(),bottles.end(),[w](const Bottle& b) { return b.nav==w; }));
}
// Another component of the kind of the "?" proxies. Only the ways between them count, so it lies outside
// of the picture until placeProxy moves it.
Widget* Help::makeProxy(Widget& window) {
    Widget* like=screen->find(window,"HelpNav_DrinkDeck");
    if (!like || !like->parent || like->classObject<0) return nullptr;
    Widget* panel=like->parent;
    Widget* made=screen->createWidget(like->classObject);
    if (!made) return nullptr;
    made=screen->adopt(*panel,*made,"CanvasPanelSlot");
    made->values["@proxy"]=makeBool(true);
    Value clear=makeFloat(0);
    clear.name="RenderOpacity";
    made->values["RenderOpacity"]=std::move(clear);
    placeProxy(*made,-200,-200,64,64);
    reveal(*screen,*made,false);
    return made;
}
void Help::updateBoard(Widget* top) {
    // Windows over it (View Hand, a help) leave it as it is.
    if (choice && top!=choice) {
        if (std::none_of(screen->viewport.begin(),screen->viewport.end(),[this](const auto& v) { return v.second==choice; })) forgetBoard();
        else if (padBottle) { padBottle=nullptr; game->pointBottle(nullptr); }
        if (!choice) game->pointBottle(nullptr);
    }
    if (!top) return;
    if (choice!=top) { forgetBoard(); choice=top; }
    const bool board=game->hasTag(phaseBoard);
    // "View Hand" can be reached while it may be pressed.
    const bool ready=screen->statusButton && screen->statusButton(true)==pv::ui::Screen::ButtonState::Ready;
    if (ready && !handNav) {
        std::function<Widget*(Widget&)> walk=[&](Widget& w)->Widget* {
            if (w.cls=="WB_MainGame_HandCheckButton_C") return &w;
            if (w.tree) if (Widget* found=walk(*w.tree)) return found;
            for (auto& c:w.children) if (c) if (Widget* found=walk(*c)) return found;
            return nullptr;
        };
        for (auto& v:screen->viewport) if (v.second && !handButton) handButton=walk(*v.second);
        if (handButton) handNav=makeProxy(*top);
    }
    if (handNav) reveal(*screen,*handNav,ready);
    // One for every bottle that hangs in the picture, from left to right.
    const auto& spots=game->bottleSpots;
    const std::size_t count=board ? spots.size() : 0;
    while (bottles.size()<count) {
        Widget* nav=makeProxy(*top);
        if (!nav) break;
        bottles.push_back({nav,nullptr});
    }
    Instance* wanted=nullptr;
    for (std::size_t k=0;k<bottles.size();++k) {
        bottles[k].drink=k<count ? spots[k].drink : nullptr;
        reveal(*screen,*bottles[k].nav,k<count);
        if (bottles[k].nav==screen->navCurrent && k<count) { wanted=bottles[k].drink; lastBottle=k; }
    }
    if (wanted!=padBottle) { padBottle=wanted; game->pointBottle(wanted); }
    if (!board && !padBottle) game->pointBottle(nullptr);
    if (Widget* now=screen->navCurrent; now && !isBoardProxy(now) && now->name(vm->objects).rfind("NavButton",0)==0) lastButton=now;
}
Instance* Help::bottleAt(double x,double y) const {
    if (!game || dialog || !game->hasTag(phaseBoard)) return nullptr;
    for (const auto& s:game->bottleSpots) if (x>=s.x && y>=s.y && x<s.x+s.w && y<s.y+s.h) return s.drink;
    return nullptr;
}
bool Help::steerBoard(Widget& top,int dx,int dy) {
    const std::vector<Widget*> usable=screen->navComponents(top);
    auto there=[&](Widget* w) { return w && std::find(usable.begin(),usable.end(),w)!=usable.end() ? w : nullptr; };
    Widget *left=there(screen->find(top,"NavButtonLeft")), *right=there(screen->find(top,"NavButtonRight"));
    Widget* hand=right ? there(handNav) : nullptr;
    std::vector<Widget*> row, chain;
    for (const Bottle& b:bottles) if (there(b.nav)) row.push_back(b.nav);
    for (Widget* w:usable) if (w==soulNav || w->name(vm->objects).rfind("HelpNav",0)==0) chain.push_back(w);
    if (row.empty() && chain.empty() && !hand) return false;
    // The "?" from the lowest up; the row of bottles lies over that of the drink deck.
    std::stable_sort(chain.begin(),chain.end(),[](const Widget* a,const Widget* b) { return a->rect.y>b->rect.y; });
    auto named=[&](const char* name) { return std::find_if(chain.begin(),chain.end(),[&](Widget* w) { return w && w->name(vm->objects)==name; }); };
    if (!row.empty()) {
        const auto deck=named("HelpNav_DrinkDeck");
        chain.insert(deck==chain.end() ? chain.begin() : deck+1,nullptr);
    }
    // It is entered at the bottle that was looked at last, else in the middle.
    Widget* middle=row.empty() ? nullptr : row[bottleSeen && lastBottle<row.size() ? lastBottle : row.size()/2];
    auto at=[&](long long k)->Widget* { return k<0 || k>=(long long)chain.size() ? nullptr : chain[std::size_t(k)] ? chain[std::size_t(k)] : middle; };
    Widget* coin=named("HelpNav_Coin")==chain.end() ? nullptr : *named("HelpNav_Coin");
    Widget* round=named("HelpNav_Round")==chain.end() ? nullptr : *named("HelpNav_Round");
    Widget* now=there(screen->navCurrent);
    if (!now) return false;
    Widget* below=there(lastButton) ? lastButton : left ? left : right;
    if (hand && below==right) below=hand;
    Widget* to=nullptr;
    const auto bottle=std::find(row.begin(),row.end(),now);
    if (now==left || now==right) {
        if (dy<0) to=now==right && hand ? hand : at(0);
        else if (dx>0 && now==left) to=right;
        else if (dx<0 && now==right) to=left;
    } else if (now==hand) {
        if (dy<0) to=round ? round : at(0);
        else if (dy>0) to=right;
        else if (dx<0) to=row.empty() ? nullptr : row.back();
    } else {
        const auto place=std::find(chain.begin(),chain.end(),bottle!=row.end() ? nullptr : now);
        if (place==chain.end()) return false;
        const long long k=place-chain.begin();
        if (dy<0) to=at(k+1);
        else if (dy>0) to=now==round && (hand || right) ? (hand ? hand : right) : k>0 ? at(k-1) : below;
        else if (bottle!=row.end()) {
            if (dx<0) to=bottle==row.begin() ? coin : *(bottle-1);
            else to=bottle+1!=row.end() ? *(bottle+1) : hand ? hand : round;
        }
        else if (dx<0 && now==round && !row.empty()) to=row.back();
        else if (dx>0 && now==coin && !row.empty()) to=row.front();
    }
    if (to && std::find(row.begin(),row.end(),to)!=row.end()) bottleSeen=true;
    if (to) screen->navigateTo(to);
    return true;
}
}
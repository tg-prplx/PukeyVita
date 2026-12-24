#include "core/help.hpp"
#include "core/chobi.hpp"
#include "core/gamemenu.hpp"
#include "core/maingame.hpp"
#include "core/settings.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>

namespace pv::game {
using namespace pv::vm;
using pv::io::Instance;
using pv::io::Kind;
using pv::io::Value;
using pv::ui::Widget;
namespace {
void put(Widget& w,const char* name,Value v) {
    v.name=name;
    w.values[name]=std::move(v);
    w.touch();
}
Value field(const char* name,double number) { Value v=makeFloat(number); v.name=name; return v; }
Value tableText(const char* table,const std::string& key) {
    Value v;
    v.kind=Kind::text;
    v.type=table;
    v.s=key;
    return v;
}
int visibility(const pv::ui::Screen& s,const Widget& w) {
    const Value* v=s.get(w,"Visibility");
    return v && v->kind!=Kind::unknown ? int(integer(*v)) : 0;
}
struct Topic { int kind; const char* key; const char* seen; };
const Topic topics[]={
    {Help::DrinkDeck,"HELP_010","bHasSeenDrinkDeckHelp"},
    {Help::FamTrick,"HELP_040","bHasSeenFamTrickHelp"},
    {Help::Round,"HELP_000","bHasSeenFirstPlayHelp"},
    {Help::Coin,"HELP_030",nullptr},
    {Help::DrunkTrick,"HELP_020",nullptr},
    {Help::BarDrink,"HELP_050",nullptr},
    {Help::Level,"HELP_060","bHasSeenLevelHelp"},
};
struct Proxy { const char* name; int kind; int index; };
const Proxy proxies[]={
    {"HelpNav_DrinkDeck",Help::DrinkDeck,0}, {"HelpNav_FamTrick",Help::FamTrick,0},
    {"HelpNav_FamTrick2",Help::FamTrick,1}, {"HelpNav_ActiveFamTrick",Help::ActiveFamTrick,0},
    {"HelpNav_ActiveFamTrick2",Help::ActiveFamTrick,1}, {"HelpNav_Round",Help::Round,0},
    {"HelpNav_Coin",Help::Coin,0}, {"HelpNav_Level",Help::Level,0},
    {"HelpNav_DrunkTrick",Help::DrunkTrick,0},
    {"HelpNav",Help::Level,0},                          // WB_LevelUpOk, its HelpNavKind
};
bool isProxy(const std::string& name) { return name.rfind("HelpNav",0)==0; }
const char* const phaseBoard="Bacchus.MainGame.State.PlayDrinkToBoard";
const char* const phaseRules="Bacchus.MainGame.State.SuggestChangeRules";
const char* const phaseTrick="Bacchus.MainGame.State.SelectTrickCard";
constexpr double kFade=0.2;                              // FadeInSeconds of the rule and the trick window
constexpr const char* kButton="WB_Guide_Button_C";      // the only BCS_HelpOpenButton of the game
}
bool blindInput() {
    static const bool on=[] { const char* e=std::getenv("PV_TEST_BLIND"); return e && e[0] && e[0]!='0'; }();
    return on;
}
Widget* openTutorialDialog(Machine& vm,pv::ui::Screen& screen,int widgetClass,const std::string& title,
                           const std::string& body,const std::string& button,int zOrder) {
    Widget* w=widgetClass>=0 ? screen.createWidget(widgetClass) : nullptr;
    if (!w) return nullptr;
    if (Widget* t=screen.find(*w,"Text_Title")) put(*t,"Text",makeString(title));
    if (Widget* t=screen.find(*w,"Text_Body")) put(*t,"Text",makeString(body));
    Widget* band=screen.find(*w,"TitlePanel");
    if (!band) band=screen.find(*w,"Text_Title");
    if (band) put(*band,"Visibility",makeInt(title.empty() ? 1 : 0));
    if (!button.empty()) if (Widget* ok=screen.find(*w,"OkButton")) {
        Widget* t=screen.find(*ok,"NavText");
        if (!t) t=screen.find(*ok,"TextBlock");
        if (t) put(*t,"Text",makeString(button));
    }
    screen.addToViewport(*w,zOrder);
    put(*w,"Visibility",makeInt(0));
    (void)vm;
    return w;
}
Instance* Help::progress() const { return vm->wrap(std::string("BCS_PlayerProgressSubsystem")); }
bool Help::seen(const char* flag) const {
    auto it=progress()->values.find(flag);
    return it!=progress()->values.end() && truth(it->second);
}
void Help::attach(Machine& m,pv::ui::Screen& s,MainGame& g,Chobi& c) {
    vm=&m;
    screen=&s;
    game=&g;
    chobi=&c;
    auto number=[](Call& call,std::size_t i,int otherwise) {
        return i<call.args.size() && call.args[i] && call.args[i]->kind!=Kind::unknown ? int(integer(*call.args[i])) : otherwise;
    };
    // ShowHelp(WorldContext, HelpKind, Index), CanShowHelp(WorldContext, HelpKind).
    m.natives["BCS_HelpDialogLibrary.ShowHelp"]=[this,number](Call& call) { show(number(call,1,NoHelp),number(call,2,0)); };
    m.natives["BCS_HelpDialogLibrary.CanShowHelp"]=[this,number](Call& call) { call.result=makeBool(canShow(number(call,1,NoHelp))); };
    auto press=[this](Call& call) {
        if (Widget* w=dynamic_cast<Widget*>(call.self)) openFrom(*w);
    };
    m.natives["BCS_HelpOpenButton.OpenHelp"]=press;
    m.natives["BCS_HelpOpenButton.HandleClicked"]=press;
    g.chobiConditions["BCS_ChobiCondition_SeenFirstPlayHelp"]=[this](int) { return seen("bHasSeenFirstPlayHelp"); };
    c.helpOpen=[this] { return open(); };
    // The status window belongs to PlayerSelectGlass, the hand window to the board (x64
    // 0x144DBE9F0: reasons 8 and 9 outside of them).
    s.menuButton=[this] { return menuTime>=0.3; };
    s.statusButton=[this](bool hand) {
        using State=pv::ui::Screen::ButtonState;
        if (!hand) return game->hasTag("Bacchus.MainGame.State.PlayerSelectGlass") ? State::Ready : State::Hidden;
        if (!game->hasTag(phaseBoard)) return State::Hidden;
        Instance* p=progress();
        const Value* cards=p ? vm->get(p,"CurrentSkillItems") : nullptr;
        return cards && !cards->items.empty() ? State::Ready : State::Disabled;
    };
}
void Help::openFrom(Widget& button) {
    const Value* kind=screen->get(button,"HelpKind");
    const Value* index=screen->get(button,"FamTrickIndex");
    show(kind && kind->kind!=Kind::unknown ? int(integer(*kind)) : int(FamTrick),
         index && index->kind!=Kind::unknown ? int(integer(*index)) : 0,&button);
}
void Help::reset() {
    dialog=returnTo=lit=handCard=nullptr;
    forgetBoard();
    boardTime=growthTime=dialogTime=0;
    fades=false;
    shownKinds=~0u;
    shownWindows=0;
}
std::vector<Help::Button> Help::buttons() const {
    std::vector<Button> out;
    std::function<void(Widget&)> walk=[&](Widget& w) {
        const int v=visibility(*screen,w);
        if (v==1 || v==2) return;
        if (w.native=="UserWidget" && w.classObject>=0) {
            const std::string nc=vm->nativeClass(w.classObject);
            if (nc=="BCS_HelpOpenButton" || vm->objects.isA(nc,"BCS_HelpOpenButton")) {
                const Value* k=screen->get(w,"HelpKind");
                if (w.rect.w>0 && w.rect.h>0) out.push_back({&w,k && k->kind!=Kind::unknown ? int(integer(*k)) : int(FamTrick)});
                return;
            }
        }
        if (w.tree) walk(*w.tree);
        for (auto& c:w.children) if (c) walk(*c);
    };
    for (auto& v:screen->viewport) if (v.second && v.second!=dialog) walk(*v.second);
    return out;
}
bool Help::canShow(int kind) { return !dialog && available(kind); }
bool Help::available(int kind) {
    if (!game) return false;
    switch (kind) {
    case DrinkDeck: case Round: return game->hasTag(phaseBoard);
    case FamTrick: return game->hasTag(phaseRules);
    case Coin: return game->hasTag(phaseBoard) || game->hasTag(phaseRules) || game->coinAsked();
    case DrunkTrick: {
        if (game->hasTag(phaseTrick)) return true;
        for (auto& v:screen->viewport) if (v.second && v.second->classObject>=0 &&      // View Hand is open
            vm->objects.isA(vm->nativeClass(v.second->classObject),"BCS_HandCheckWidget")) return true;
        return false;
    }
    case ActiveFamTrick: {
        const Value* list=vm->get(vm->wrap(std::string("BCS_MainGameSubsystem")),"CurrentFamSkills");
        return list && list->kind==Kind::array && !list->items.empty();
    }
    case BarDrink: return game->fxInSearch();
    case Level: return chobi && chobi->waitingGrowth();
    case SoulTrick: {
        Instance* soul=game->soulOffered();
        return soul && !game->soulTrickChanges(soul,true).empty();
    }
    default: return false;
    }
}
// The window class is stored on the "?" itself; a call without one takes it from another button
// of the same kind.
int Help::windowClass(const char* property,int kind,const Widget* button) const {
    auto classOf=[&](const Widget& w) {
        const Value* path=screen->get(w,property);
        return path && path->kind!=Kind::unknown ? vm->resolve(*path) : -1;
    };
    int cls=button ? classOf(*button) : -1;
    if (cls<0) for (auto& b:buttons()) if (cls<0 && b.kind==kind) cls=classOf(*b.widget);
    return cls;
}
// BCS_FamTrickHelpDialogWidget (x64 0x144E66F70): the card of the rule in force.
Widget* Help::openRule(int index,const Widget* button) {
    const Value* list=vm->get(vm->wrap(std::string("BCS_MainGameSubsystem")),"CurrentFamSkills");
    if (!list || index<0 || std::size_t(index)>=list->items.size()) return nullptr;
    const int cls=windowClass("FamTrickDialogClass",ActiveFamTrick,button);
    Widget* w=cls>=0 ? screen->createWidget(cls) : nullptr;
    Widget* card=w ? screen->find(*w,"SuggestFamRule") : nullptr;
    if (!card) return nullptr;
    put(*card,"Skill Item Data",list->items[std::size_t(index)]);
    return w;
}
// BCS_SoulTrickHelpDialogWidget (x64 0x144E805F0): what the offered soul does to the tricks.
Widget* Help::openTricks(const Widget* button) {
    const auto changes=game->soulTrickChanges(game->soulOffered(),true);
    const int cls=changes.empty() ? -1 : windowClass("SoulTrickDialogClass",SoulTrick,button);
    Widget* w=cls>=0 ? screen->createWidget(cls) : nullptr;
    Widget* box=w ? screen->find(*w,"RankPanelBox") : nullptr;
    const Value* panel=w ? screen->get(*w,"RankPanelClass") : nullptr;
    if (!box || !panel) return nullptr;
    const int panelClass=vm->resolve(*panel);
    for (auto& c:changes) if (Widget* made=screen->createWidget(panelClass)) {
        Widget* row=screen->adopt(*box,*made,"VerticalBoxSlot");
        Value padding;
        padding.kind=Kind::structure;
        padding.type="Margin";
        padding.name="Padding";
        padding.items={field("Left",0),field("Top",0),field("Right",0),field("Bottom",8)};
        row->slotInstance.values["Padding"]=std::move(padding);
        fillRankPanel(*vm,*screen,*game,*row,*w,c.item,c.to);
        if (Widget* badge=screen->find(*row,"NewBadge")) put(*badge,"Visibility",makeInt(1));
    }
    return w;
}
bool Help::show(int kind,int index,const Widget* button) {
    if (!screen || !canShow(kind)) return false;
    if (kind==ActiveFamTrick || kind==SoulTrick) {
        Widget* back=screen->navCurrent;
        Widget* w=kind==SoulTrick ? openTricks(button) : openRule(index,button);
        if (w) {
            light(nullptr);
            returnTo=back;
            put(*w,"RenderOpacity",makeFloat(0));
            screen->addToViewport(*w,20000);
            dialog=w;
            dialogTime=0;
            fades=true;
            screen->navCurrent=nullptr;
            screen->navigateTo(screen->find(*w,"OkButton"));
            if (vm->trace) vm->trace("help window "+std::to_string(kind)+" "+w->cls);
            return true;
        }
        if (kind==SoulTrick) return false;
    }
    std::string title, body;
    const Topic* topic=nullptr;
    for (auto& t:topics) if (t.kind==kind) topic=&t;
    if (topic) {
        // The rounds of the challenge have a text of their own (0x144E68000).
        const bool hell=kind==Round && chobi && chobi->challengeMode && chobi->challengeMode();
        const char* table=hell ? "DA_LocalizeTextData_UI" : "DA_LocalizeTextData_Help";
        const std::string key=hell ? "SYS_DIALOGUE_99inHELL" : topic->key;
        title=screen->text(tableText(table,key+"_TITLE"));
        body=screen->text(tableText(table,key+"_TEXT"));
    } else if (kind==ActiveFamTrick) {
        // Without the class of its window: the name and the main description of the first rank.
        const Value* list=vm->get(vm->wrap(std::string("BCS_MainGameSubsystem")),"CurrentFamSkills");
        if (!list || index<0 || std::size_t(index)>=list->items.size()) return false;
        Instance* skill=vm->instance(list->items[std::size_t(index)]);
        if (!skill) return false;
        if (const Value* n=vm->get(skill,"ItemName")) title=screen->text(*n);
        std::function<const Value*(const Value&)> description=[&](const Value& v)->const Value* {
            if (const Value* d=v.field("SkillDescriptionMain")) return d;
            for (auto& i:v.items) if (const Value* d=description(i)) return d;
            return nullptr;
        };
        if (const Value* data=vm->get(skill,"SkillDataMap")) if (const Value* d=description(*data)) body=screen->text(*d);
    }
    if (body.empty()) return false;
    Value path;
    path.s=chobi->settings.count("TutorialDialogWidgetClass") ? chobi->settings["TutorialDialogWidgetClass"]
        : std::string("/Game/Bacchus/Art/UI/Common/WB_TutorialDialog.WB_TutorialDialog_C");
    returnTo=screen->navCurrent;
    light(nullptr);
    dialog=openTutorialDialog(*vm,*screen,vm->resolve(path),title,body,{},20000);
    if (!dialog) return false;
    if (kind==ActiveFamTrick) {
        // Fam trick look of the window: its own title band, dark title and the small heading.
        Widget* band=screen->find(*dialog,"Image_TitleObi");
        const Value* brush=screen->get(*dialog,"FamTrickTitleBrush");
        if (band && brush && brush->kind==Kind::structure) put(*band,"Brush",*brush);
        if (Widget* sub=screen->find(*dialog,"Text_SubTitle")) {
            if (const Value* t=screen->get(*dialog,"FamTrickSubTitle")) put(*sub,"Text",*t);
            put(*sub,"Visibility",makeInt(3));
        }
    }
    screen->touchLayout();
    if (topic && topic->seen) progress()->values[topic->seen]=[&] { Value v=makeBool(true); v.name=topic->seen; return v; }();
    if (vm->trace) vm->trace("help window "+std::to_string(kind)+" "+title);
    return true;
}
bool Help::confirm() {
    if (!dialog) return false;
    screen->navCurrent=nullptr;
    screen->removeFromViewport(*dialog);
    dialog=nullptr;
    fades=false;
    if (returnTo) screen->navigateTo(returnTo);
    returnTo=nullptr;
    if (vm->trace) vm->trace("help window closed");
    return true;
}
bool Help::acceptProxy() {
    if (!screen || !screen->navCurrent) return false;
    const std::string& name=screen->navCurrent->name(vm->objects);
    for (auto& p:proxies) if (name==p.name) return show(p.kind,p.index), true;
    if (screen->navCurrent==soulNav) return show(SoulTrick), true;
    return isBoardProxy(screen->navCurrent);        // a bottle: it is only looked at
}
// The hand: down from a card lies the "?" of its description, up the others from the lowest on; the
// way back leads to the same card.
bool Help::steer(int dx,int dy) {
    Widget* top=screen ? screen->topWidget() : nullptr;
    Widget* now=screen ? screen->navCurrent : nullptr;
    if (!top || !now || top->classObject<0) return false;
    const std::string nc=vm->nativeClass(top->classObject);
    if (top==choice) return steerBoard(*top,dx,dy);
    if (nc!="BCS_HandCardsWidget" && !vm->objects.isA(nc,"BCS_HandCardsWidget")) return false;
    const bool onProxy=isProxy(now->name(vm->objects));
    if (!onProxy) handCard=now->cls=="WB_MainGame_SkillCard_C" ? now : nullptr;
    if (!onProxy && dx) return pv::ui::navigate2D(*screen,dx,dy,false), true;     // sideways never onto a "?"
    if (!handCard) return false;
    Widget* below=nullptr;
    std::vector<Widget*> above;
    for (Widget* w:screen->navComponents(*top)) {
        const std::string& name=w->name(vm->objects);
        if (!isProxy(name) || visibility(*screen,*w)!=0) continue;
        if (name=="HelpNav_DrunkTrick") below=w;
        else above.push_back(w);
    }
    std::sort(above.begin(),above.end(),[](const Widget* a,const Widget* b) { return a->rect.y>b->rect.y; });
    if (!onProxy) {
        Widget* to=dy>0 ? below : above.empty() ? nullptr : above.front();
        return to && screen->navigateTo(to);
    }
    if (!dy) return true;
    Widget* to=nullptr;
    if (now==below) to=dy<0 ? handCard : nullptr;
    else {
        const auto at=std::find(above.begin(),above.end(),now);
        if (at==above.end() || (dy>0 && at==above.begin())) to=dy>0 ? handCard : nullptr;
        else if (dy>0) to=*(at-1);
        else if (at+1!=above.end()) to=*(at+1);
    }
    if (to) screen->navigateTo(to);
    return true;
}
// The pad proxies sit on the "?" buttons of the screens below and exist only while the help of
// their kind is available (x64 0x144E532D4).
void Help::updateProxies() {
    Widget* top=screen->topWidget();
    if (!top || !top->tree) { updateBoard(nullptr); light(nullptr); return; }
    const std::string nc=top->classObject>=0 ? vm->nativeClass(top->classObject) : std::string();
    auto is=[&](const char* cls) { return nc==cls || vm->objects.isA(nc,cls); };
    const bool board=is("BCS_HandChoiceWidget"), hand=is("BCS_HandCardsWidget");
    updateBoard(board ? top : nullptr);
    if (!board && !hand && !is("BCS_HandCheckWidget") && !is("BCS_TutorialDialogWidget")) { light(nullptr); return; }
    // A card without the focus takes its description away; under a proxy it stays (x64 0x144E734CC).
    if (hand && screen->navCurrent && isProxy(screen->navCurrent->name(vm->objects)))
        if (Widget* text=screen->find(*top,"WB_CommonDialogue"); text && visibility(*screen,*text)!=3) put(*text,"Visibility",makeInt(3));
    const std::vector<Button> all=buttons();
    Widget* focused=board && handNav && screen->navCurrent==handNav ? handButton : nullptr;
    auto cover=[&](Widget* nav,int kind,int index) {
        if (!nav) return;
        Widget* target=nullptr;
        int nth=0;
        for (auto& b:all) if (b.kind==kind && nth++==index) { target=b.widget; break; }
        const int want=target && canShow(kind) ? 0 : 1;
        if (visibility(*screen,*nav)!=want) { put(*nav,"Visibility",makeInt(want)); screen->touchLayout(); }
        if (want) return;
        // On the board 64 units over the middle of the "?", elsewhere exactly its size.
        const double w=board ? 64 : target->rect.w, h=board ? 64 : target->rect.h;
        const double x=std::round(target->rect.x+(target->rect.w-w)*0.5), y=std::round(target->rect.y+(target->rect.h-h)*0.5);
        if (std::fabs(x-nav->rect.x)>1 || std::fabs(y-nav->rect.y)>1) placeProxy(*nav,x,y,w,h);
        if (nav==screen->navCurrent) focused=target;
    };
    for (auto& p:proxies) cover(screen->find(*top,p.name),p.kind,p.index);
    if (board) {
        if (!soulNav && canShow(SoulTrick)) soulNav=makeProxy(*top);
        cover(soulNav,SoulTrick,0);
    }
    light(focused);
}
void Help::placeProxy(Widget& nav,double x,double y,double w,double h) {
    Value layout, offsets;
    offsets.kind=layout.kind=Kind::structure;
    offsets.type="Margin";
    offsets.name="Offsets";
    offsets.items={field("Left",x),field("Top",y),field("Right",w),field("Bottom",h)};
    layout.type="AnchorData";
    layout.name="LayoutData";
    layout.items.push_back(std::move(offsets));
    nav.slotInstance.values["LayoutData"]=std::move(layout);
    nav.touch();
    screen->touchLayout();
}
// The proxy itself is invisible, so the "?" under it takes its Hovered picture while it is focused
// (SetProxyHighlighted, x64 0x144E68BD0).
void Help::light(Widget* button) {
    if (lit==button) return;
    auto target=[&](Widget* w) { return w && w->tree ? screen->find(*w->tree,"OpenButton") : nullptr; };
    if (Widget* old=target(lit)) put(*old,"WidgetStyle",litStyle);
    lit=button;
    Widget* now=target(lit);
    const Value* style=now ? screen->get(*now,"WidgetStyle") : nullptr;
    if (!style) return;
    litStyle=*style;
    Value changed=litStyle;
    const Value* hovered=litStyle.field("Hovered");
    if (Value* normal=member(changed,"Normal"); normal && hovered) { *normal=*hovered; normal->name="Normal"; }
    put(*now,"WidgetStyle",std::move(changed));
}
// A "?" is drawn only while its help can be opened (x64 0x144E697B0); its place stays.
void Help::updateButtons(double dt) {
    unsigned kinds=0;
    if (!dialog) for (int k=DrinkDeck;k<=SoulTrick;++k) if (available(k)) kinds|=1u<<k;
    shownAge+=dt;
    if (kinds==shownKinds && shownWindows==screen->viewport.size() && shownAge<0.2) return;
    shownKinds=kinds;
    shownWindows=screen->viewport.size();
    shownAge=0;
    std::function<void(Widget&)> walk=[&](Widget& w) {
        if (w.cls==kButton) {
            const Value* k=screen->get(w,"HelpKind");
            const int kind=k && k->kind!=Kind::unknown ? int(integer(*k)) : int(FamTrick);
            Widget* icon=w.tree ? screen->find(*w.tree,"OpenButton") : nullptr;
            const int want=kinds>>kind&1u ? 0 : 1;
            if (icon && visibility(*screen,*icon)!=want) { put(*icon,"Visibility",makeInt(want)); screen->touchLayout(); }
            return;
        }
        if (w.tree) walk(*w.tree);
        for (auto& c:w.children) if (c) walk(*c);
    };
    for (auto& v:screen->viewport) if (v.second) walk(*v.second);
}
bool Help::menuAllowed() const {
    // A script that only waits for the player to do something (the walk to the bar) does not count.
    const bool script=chobi->running() && !chobi->blockedOnEvent();
    if (dialog || script || chobi->windowOpen() || pv::settings::uiOpen(*vm)) return false;
    if (game->fxInSearch()) return game->playerControl;
    return game->hasTag(phaseBoard) || game->hasTag("Bacchus.MainGame.State.PlayerSelectGlass");
}
void Help::tick(double dt) {
    if (!screen) return;
    pv::watchdog::Scope scope("update/help");
    const bool shown=menuTime>=0.3;
    menuTime=menuAllowed() ? std::min(1.0,menuTime+dt) : 0;
    if (vm->trace && shown!=(menuTime>=0.3)) vm->trace(std::string("menu button ")+(shown ? "away" : "shown")+" t="+std::to_string(vm->now));
    updateButtons(dt);
    if (dialog) {
        if (fades && dialogTime<kFade) {
            dialogTime+=dt;
            put(*dialog,"RenderOpacity",makeFloat(std::min(1.0,dialogTime/kFade)));
        }
        return;
    }
    updateProxies();
    if (blindInput()) return;
    Widget* top=screen->topWidget();
    const std::string nc=top && top->classObject>=0 ? vm->nativeClass(top->classObject) : std::string();
    // Half a second after the first board choice becomes the current screen: the rules.
    const bool board=(nc=="BCS_HandChoiceWidget" || vm->objects.isA(nc,"BCS_HandChoiceWidget")) && canShow(Round);
    boardTime=board && !seen("bHasSeenFirstPlayHelp") ? boardTime+dt : 0;
    if (boardTime>=0.5) { boardTime=0; if (show(Round)) return; }
    // The same delay on the first growth screen: what a level means (x64 0x144E663D9).
    growthTime=canShow(Level) && !chobi->waitingGrowthDialog() && !seen("bHasSeenLevelHelp") ? growthTime+dt : 0;
    if (growthTime>=0.5) { growthTime=0; show(Level); }
}
}

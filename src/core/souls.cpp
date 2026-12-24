#include "core/souls.hpp"
#include "core/maingame.hpp"
#include <algorithm>

namespace pv::game {
using pv::io::Kind;
using pv::io::Value;
using pv::ui::Widget;
using pv::vm::Instance;
using pv::vm::makeInt;
using pv::vm::makeString;
namespace {
void put(Widget& w,const char* name,Value v) { v.name=name; w.values[name]=std::move(v); w.touch(); }
}
// 0x144E7F7F0 and the end of 0x144E60F70: a bonus of 0 is hidden.
void SoulShelf::numbers() {
    const MainGame::Readout r=game->readout();
    std::string format="(+{0})";
    if (const Value* f=screen->get(*window,"BonusFormat")) { std::string s; if (vm->objects.localize(*f,vm->language,s) && !s.empty()) format=s; }
    auto text=[this](const char* name,std::string s) { if (Widget* w=screen->find(*window,name)) put(*w,"Text",makeString(std::move(s))); };
    auto bonus=[&](const char* name,std::int64_t v) {
        std::string s=format;
        if (const auto at=s.find("{0}"); at!=std::string::npos) s.replace(at,3,std::to_string(v));
        text(name,s);
        if (Widget* w=screen->find(*window,name)) put(*w,"Visibility",makeInt(v!=0 ? 0 : 2));
    };
    text("AlcoholMaxValueText",std::to_string(r.alcohol));
    bonus("AlcoholMaxBonusText",r.alcoholBonus);
    text("LPValueText",std::to_string(r.lives));
    bonus("LPBonusText",0);
    text("InitialHandValueText",std::to_string(r.hand));
    bonus("InitialHandBonusText",r.handBonus);
    text("HandLimitValueText",std::to_string(r.limit));
    bonus("HandLimitBonusText",r.limitBonus);
    if (Widget* turn=screen->find(*window,"TurnText")) put(*turn,"Visibility",makeInt(r.battle ? 0 : 1));
}
void SoulShelf::clear() {
    window=described=nullptr;
    buttons.clear();
    time=0;
}
// 0x144E5F6E0 (pause menu) and 0x144E7E930 (result): one button for each of GetRecentAcquiredSouls.
void SoulShelf::fill(Widget& w) {
    clear();
    window=&w;
    numbers();
    Widget* panel=screen->find(w,"SoulPanel");
    const Value* cls=screen->get(w,"SoulButtonClass");
    auto native=vm->natives.find("BCS_SoulSubsystem.GetRecentAcquiredSouls");
    if (!panel || !cls || native==vm->natives.end()) return;
    const int buttonClass=vm->resolve(*cls);
    if (buttonClass<0) return;
    Value list;
    std::vector<Value*> none;
    pv::vm::Call call{*vm,vm->wrap(std::string("BCS_SoulSubsystem")),none,list,"GetRecentAcquiredSouls",&native->first};
    native->second(call);
    screen->clearChildren(*panel);
    for (const Value& v:list.items) {
        Instance* soul=vm->instance(v);
        Widget* button=soul ? screen->createWidget(buttonClass) : nullptr;
        if (!button) continue;
        button=screen->adopt(*panel,*button,"HorizontalBoxSlot");
        if (!button) continue;
        const Value* book=vm->get(soul,"MenuIconFlipbook");
        buttons.push_back({button,soul,book ? vm->resolve(*book) : -1,-1});
        paint(buttons.back());
    }
    describe(nullptr);
    screen->touchLayout();
}
bool SoulShelf::holds(const Widget* button) const {
    return button && std::any_of(buttons.begin(),buttons.end(),[&](const Button& b) { return b.widget==button; });
}
// 0x144E61C20: the frame of MenuIconFlipbook in SoulIcon; the brush keeps its size.
void SoulShelf::paint(Button& button) {
    const int sprite=game->bookFrame(button.book,time);
    if (sprite<0 || sprite==button.sprite) return;
    Widget* icon=screen->find(*button.widget,"SoulIcon");
    if (!icon) return;
    button.sprite=sprite;
    const Value* now=screen->get(*icon,"Brush");
    Value brush=now ? *now : Value{}, resource;
    brush.kind=Kind::structure;
    resource.kind=Kind::object;
    resource.object=sprite;
    Value* target=pv::vm::member(brush,"ResourceObject");
    *target=std::move(resource);
    target->name="ResourceObject";
    put(*icon,"Brush",std::move(brush));
}
void SoulShelf::tick(double dt) {
    if (!window || buttons.empty()) return;
    time+=dt;
    for (Button& b:buttons) paint(b);
}
void SoulShelf::describe(Widget* button) {
    described=nullptr;
    if (!window) return;
    for (const Button& b:buttons) if (b.widget==button) {
        described=button;
        for (const auto& text:{std::pair{"SoulPopupNameText","SoulName"},std::pair{"SoulPopupDescriptionText","DescriptionSub"}})
            if (Widget* w=screen->find(*window,text.first)) if (const Value* v=vm->get(b.soul,text.second)) put(*w,"Text",*v);
    }
    if (Widget* popup=screen->find(*window,"SoulPopup")) put(*popup,"Visibility",makeInt(described ? 0 : 1));
    screen->touchLayout();
}

void SoulResult::show(Widget& w) {
    window=&w;
    shelf.fill(w);
    screen->navCurrent=nullptr;
    if (Widget* ok=screen->find(w,"OkButton")) screen->navigateTo(ok);
    // 0x144E7F27C: the In animation once.
    if (const Value* in=screen->get(w,"In")) if (const int animation=vm->resolve(*in); animation>=0) screen->play(w,animation,0,1,0,1);
}
// 0x144E7EF80: a soul shows its texts, the same one again hides them. Anything else is OK.
void SoulResult::accept() {
    if (!window) return;
    Widget* now=screen->navCurrent;
    if (shelf.holds(now)) { shelf.describe(shelf.shown()==now ? nullptr : now); return; }
    close();
}
void SoulResult::close() {
    if (!window) return;
    screen->navCurrent=nullptr;
    screen->removeFromViewport(*window);
    reset();
    if (vm->trace) vm->trace("soul result closed");
}
}
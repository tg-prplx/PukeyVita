#include "core/handcheck.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>

namespace pv::game {
using namespace pv::vm;
using pv::io::Instance;
using pv::io::Kind;
using pv::io::Value;
using pv::ui::Widget;
namespace {
// Defaults of the class, x64 0x144D10AC0.
constexpr double kFocusedCardScale=1.12;
constexpr int kCardAreaZOrder=1, kDialogueZOrder=13, kHelpNavZOrder=14;
void put(Widget& w,const char* name,Value v) {
    v.name=name;
    w.values[name]=std::move(v);
    w.touch();
}
Value pair(const char* type,double x,double y) {
    Value v;
    v.kind=Kind::structure;
    v.type=type;
    v.items={makeFloat(x),makeFloat(y)};
    v.items[0].name="X";
    v.items[1].name="Y";
    return v;
}
void order(Widget& w,int z) {
    Value v=makeInt(z);
    v.name="ZOrder";
    w.slotInstance.values["ZOrder"]=std::move(v);
}
}
void HandCheck::reset() {
    window=dialogue=help=back=last=described=enlarged=nullptr;
    cards.clear();
    cameFrom=From::Other;
    fresh=false;
}

void HandCheck::fill(Widget& overlay) {
    pv::watchdog::Scope scope("handcheck/fill");
    reset();
    window=&overlay;
    back=screen->find(overlay,"BackButton");
    Widget* root=overlay.tree.get();
    auto classOf=[&](const char* name) { const Value* v=screen->get(overlay,name); return v ? vm->resolve(*v) : -1; };
    const int battle=classOf("BattleHandClass"), cardClass=classOf("CardClass");
    Widget* hand=battle>=0 ? screen->createWidget(battle) : nullptr;
    if (!hand || !root) return;
    std::vector<Value> items;
    if (Instance* progress=vm->wrap(std::string("BCS_PlayerProgressSubsystem")))
        if (const Value* held=vm->get(progress,"CurrentSkillItems")) for (const Value& v:held->items) if (vm->instance(v)) items.push_back(v);
    Widget* area=screen->find(*hand,"WidgetSwitcher");
    if (area && !area->children.empty()) {
        // One page per number of cards; a hand that has none lies as a fan on the last page.
        const int count=int(items.size()), lastPage=int(area->children.size())-1;
        const int page=std::max(0,std::min(count,lastPage));
        Widget& panel=*area->children[std::size_t(page)];
        const bool exact=count<lastPage && int(panel.children.size())==count;
        area->activeIndex=page;
        screen->transplant(*root,*area,1);
        order(*area,kCardAreaZOrder);
        if (exact) for (int i=0;i<count;++i) {
            Widget& card=*panel.children[std::size_t(i)];
            put(card,"SkillData",items[std::size_t(i)]);
            put(card,"Visibility",makeInt(4));
            cards.push_back(&card);
        } else for (int i=0;i<count;++i) {
            Widget* card=cardClass>=0 ? screen->createWidget(cardClass) : nullptr;
            if (!card) break;
            const double at=count>1 ? 2.0*i/(count-1)-1 : 0, half=(at+1)*0.5;
            put(*card,"SkillData",items[std::size_t(i)]);
            put(*card,"Angle",makeFloat(half*55-25));
            Value move;
            move.kind=Kind::structure;
            move.type="WidgetTransform";
            assign(*member(move,"Translation"),pair("Vector2D",half*1200-600,std::min(1.0,at*at)*115-10));
            assign(*member(move,"Scale"),pair("Vector2D",1,1));
            assign(*member(move,"Shear"),pair("Vector2D",0,0));
            assign(*member(move,"Angle"),makeFloat(0));
            put(*card,"RenderTransform",std::move(move));
            if (Widget* placed=screen->adopt(panel,*card,"OverlaySlot")) {
                for (const char* side:{"HorizontalAlignment","VerticalAlignment"}) {
                    Value v=makeInt(1);
                    v.name=side;
                    placed->slotInstance.values[side]=std::move(v);
                }
                cards.push_back(placed);
            }
        }
        for (Widget* card:cards) put(*card,"RenderTransformPivot",pair("Vector2D",0.5,1));
    }
    if (Widget* text=screen->find(*hand,"WB_CommonDialogue")) {
        dialogue=screen->transplant(*root,*text,2);
        order(*dialogue,kDialogueZOrder);
        put(*dialogue,"Visibility",makeInt(1));
    }
    if (Widget* nav=screen->find(*hand,"HelpNav_DrunkTrick")) {
        help=screen->transplant(*root,*nav,root->children.size());
        order(*help,kHelpNavZOrder);
        put(*help,"Visibility",makeInt(1));
    }
    if (vm->trace) vm->trace("hand check cards "+std::to_string(cards.size())+" of "+std::to_string(items.size()));
}
void HandCheck::shown() {
    if (!window) return;
    // The picture of a card was chosen without the mode of throwing away; with it a press makes no error.
    for (Widget* card:cards) put(*card,"bDiscardMode",makeBool(true));
    screen->navCurrent=nullptr;
    screen->navigateTo(cards.empty() ? back : cards.front());
    fresh=true;
    tick();
}
bool HandCheck::helpShown() const {
    const Value* v=help ? screen->get(*help,"Visibility") : nullptr;
    return v && v->kind!=Kind::unknown && integer(*v)==0;
}
void HandCheck::describe(Widget* card) {
    if (!dialogue || (card==described && !fresh)) return;
    described=card;
    fresh=false;
    const Value* data=card ? vm->get(card,"SkillData") : nullptr;
    Instance* item=data ? vm->instance(*data) : nullptr;
    const Value* down=item ? vm->get(item,"bIsFaceDown") : nullptr;
    if (!item || (down && truth(*down))) { put(*dialogue,"Visibility",makeInt(1)); return; }
    Value value=makeObject(item), reason, usable;
    reason.kind=Kind::byte;
    const std::string key="BCS_MainGameSubsystem.CanUseTrick";
    if (auto it=vm->natives.find(key);it!=vm->natives.end()) {
        std::vector<Value*> args{&value,&reason};
        Call call{*vm,vm->wrap(std::string("BCS_MainGameSubsystem")),args,usable,"CanUseTrick",&key};
        it->second(call);
    }
    vm->event(dialogue,"Change By SkillItem",{value,makeBool(false),makeBool(false),makeBool(false),reason});
    put(*dialogue,"Visibility",makeInt(3));
}
void HandCheck::tick() {
    if (!window) return;
    Widget* now=screen->navCurrent;
    const bool overWindow=screen->topWidget()!=window;      // the help lies over it
    Widget* focused=std::find(cards.begin(),cards.end(),now)!=cards.end() ? now : nullptr;
    if (focused) last=focused;
    describe(focused ? focused : now==help || overWindow ? last : nullptr);
    if (overWindow || focused==enlarged) return;
    auto scale=[&](Widget* card,double k) {
        if (!card) return;
        const Value* set=screen->get(*card,"RenderTransform");
        Value move;
        if (set && set->kind==Kind::structure) move=*set;
        else { move.kind=Kind::structure; move.type="WidgetTransform"; }
        assign(*member(move,"Scale"),pair("Vector2D",k,k));
        put(*card,"RenderTransform",std::move(move));
    };
    scale(enlarged,1);
    scale(focused,kFocusedCardScale);
    enlarged=focused;
}
bool HandCheck::steer(int dx,int dy) {
    if (!window || screen->topWidget()!=window) return false;
    Widget* now=screen->navCurrent;
    Widget* to=nullptr;
    const auto at=std::find(cards.begin(),cards.end(),now);
    Widget* kept=last ? last : cards.empty() ? nullptr : cards.back();
    if (at!=cards.end()) {
        if (dx<0) to=at==cards.begin() ? back : *(at-1);
        else if (dx>0) to=at+1==cards.end() ? back : *(at+1);
        else if (dy>0) to=helpShown() ? help : back;
    } else if (now==help && help) {
        if (dy<0) to=kept;
        else if (dx>0) to=back;
    } else if (now==back && back) {
        if (dy<0) to=kept;
        else if (dx>0) to=cards.empty() ? nullptr : cards.front();
        else if (dx<0) to=cameFrom==From::FirstCard ? cards.back() : cameFrom==From::Other && helpShown() ? help : kept;
    } else to=cards.empty() ? back : cards.front();
    if (to==back) cameFrom=at==cards.end() ? From::Other : dx<0 ? From::FirstCard : From::Card;
    if (to) screen->navigateTo(to);
    return true;
}
bool HandCheck::accept() {
    return window && screen->navCurrent && screen->navCurrent!=back;
}
}
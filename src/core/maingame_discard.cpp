// The hand of trick cards over its limit (BCS_HandCardsWidget): the player gives up the extra cards
// before the match goes on. x64: EnterDiscardMode 0x144E6CCC0, the look after every choice 0x144E6F630,
// the end of the mode 0x144E6D600. The window says what is asked, chosen cards are dimmed and ticked,
// the hand button counts them and answers only when enough are chosen.
#include "core/maingame.hpp"
#include <algorithm>
#include <string>

namespace pv::game {
using namespace pv::vm;
using pv::io::Instance;
using pv::io::Kind;
using pv::io::Value;
using pv::ui::Widget;
namespace {
constexpr int kVisible=4, kShown=3, kHidden=2, kCollapsed=1;   // ESlateVisibility: SelfHitTestInvisible, HitTestInvisible, Hidden, Collapsed
constexpr double kDiscardDisabledOpacity=0.5;           // constructor, 0x144D10897
void put(Widget* w,const char* name,Value v) {
    if (!w) return;
    v.name=name;
    w->values[name]=std::move(v);
    w->touch();
}
}
std::vector<Widget*> MainGame::handCards(Widget& hand) {
    std::vector<Widget*> out;
    Widget* pages=screen->find(hand,"WidgetSwitcher");
    if (!pages || pages->activeIndex<0 || std::size_t(pages->activeIndex)>=pages->children.size()) return out;
    for (auto& c:pages->children[std::size_t(pages->activeIndex)]->children) if (screen->get(*c,"SkillData")) out.push_back(c.get());
    return out;
}
void MainGame::discardOpen(Widget& hand) {
    put(screen->find(hand,"WidgetSwitcher"),"Visibility",makeInt(kVisible));
    Widget* button=screen->find(hand,"WB_ChoiseHandItem_Right");
    put(button,"Visibility",makeInt(kVisible));
    if (Widget* image=button ? screen->find(*button,"WidgetSwitcher_Image_Right") : nullptr)
        hand.values["@discardImage"]=makeInt(image->activeIndex);
    put(screen->find(hand,"DiscardMessageBox"),"Visibility",makeInt(kShown));
    if (const Value* message=screen->get(hand,"DiscardMessage")) put(screen->find(hand,"DiscardMessageText"),"Text",*message);
    // A press on a card chooses it here, whether or not the trick could be played now.
    const auto cards=handCards(hand);
    for (Widget* card:cards) put(card,"bDiscardMode",makeBool(true));
    discardRefresh(hand);
    if (!cards.empty()) screen->navigateTo(cards.front());
}
void MainGame::discardRefresh(Widget& hand) {
    const auto& picked=hand.values["@discardPicked"].items;
    const std::int64_t need=integer(hand.values["@discardNeed"]), have=std::int64_t(picked.size());
    for (Widget* card:handCards(hand)) {
        const Value* data=vm->get(card,"SkillData");
        Instance* item=data ? vm->instance(*data) : nullptr;
        bool chosen=false;
        for (const Value& p:picked) chosen|=item && vm->instance(p)==item;
        for (const char* mark:{"DiscardShade","DiscardCheck"}) put(screen->find(*card,mark),"Visibility",makeInt(chosen ? kShown : kCollapsed));
    }
    Widget* button=screen->find(hand,"WB_ChoiseHandItem_Right");
    if (!button) return;
    const bool ready=need>0 && have==need;
    const Value* label=screen->get(hand,"DiscardButtonLabel");
    std::string text=label ? screen->text(*label) : std::string();
    text+=(text.empty() ? "(" : "\n(")+std::to_string(have)+"/"+std::to_string(need)+")";
    if (Widget* box=screen->find(*button,"TextBox_Right")) {
        put(box,"Text",makeString(text));
        put(box,"Justification",makeInt(1));
    }
    // One picture of the band per number of lines.
    if (Widget* image=screen->find(*button,"WidgetSwitcher_Image_Right"); image && !image->children.empty()) {
        const int lines=int(std::count(text.begin(),text.end()-1,'\n'));
        image->activeIndex=std::min(lines,int(image->children.size())-1);
        image->touch();
    }
    put(screen->find(*button,"NavButton"),"bIsEnabled",makeBool(ready));
    const Value* dim=screen->get(hand,"DiscardDisabledOpacity");
    put(button,"RenderOpacity",makeFloat(ready ? 1 : dim && dim->kind!=Kind::unknown ? number(*dim) : kDiscardDisabledOpacity));
    // The way from the last card to the button is closed until the choice is complete.
    if (ready) button->values.erase("@noNav"); else button->values["@noNav"]=makeBool(true);
}
void MainGame::discardClose(Widget& hand) {
    // The original burns the given up cards; here they leave at once. The rest is only looked at again.
    for (Widget* card:handCards(hand)) {
        const Value* check=nullptr;
        if (Widget* mark=screen->find(*card,"DiscardCheck")) check=screen->get(*mark,"Visibility");
        if (check && integer(*check)==kShown) put(card,"Visibility",makeInt(kHidden));
        card->values["@noNav"]=makeBool(true);
    }
    Widget* button=screen->find(hand,"WB_ChoiseHandItem_Right");
    if (Widget* image=button ? screen->find(*button,"WidgetSwitcher_Image_Right") : nullptr) {
        if (auto it=hand.values.find("@discardImage"); it!=hand.values.end()) image->activeIndex=int(integer(it->second));
        image->touch();
    }
    if (button) put(screen->find(*button,"TextBox_Right"),"Justification",makeInt(0));
    put(screen->find(hand,"DiscardMessageBox"),"Visibility",makeInt(kCollapsed));
    put(button,"Visibility",makeInt(kCollapsed));
}
}
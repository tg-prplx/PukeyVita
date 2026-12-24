#include "core/gamemenu.hpp"
#include "core/audio.hpp"
#include "core/chobi.hpp"
#include "core/maingame.hpp"
#include "core/settings.hpp"
#include <algorithm>
#include <cmath>

namespace pv::game {
using pv::io::Kind;
using pv::io::Value;
using pv::ui::Widget;
using pv::vm::Instance;
using pv::vm::makeFloat;
using pv::vm::makeInt;
using pv::vm::makeString;
using pv::vm::member;
using pv::vm::number;
namespace {
void put(Widget& w,const char* name,Value v) { v.name=name; w.values[name]=std::move(v); w.touch(); }
Value pair(const char* a,double x,const char* b,double y) {
    Value v;
    v.kind=Kind::structure;
    v.items={makeFloat(x),makeFloat(y)};
    v.items[0].name=a;
    v.items[1].name=b;
    return v;
}
std::string format(std::string text,const std::string& argument) {
    if (const auto at=text.find("{0}"); at!=std::string::npos) text.replace(at,3,argument);
    return text;
}
// The skill a card shows: the first entry of its SkillDataMap.
const Value* skillOf(pv::vm::Machine& m,Instance* item) {
    const Value* map=m.get(item,"SkillDataMap");
    return map && !map->items.empty() && map->items.front().items.size()==2 ? &map->items.front().items[1] : nullptr;
}
constexpr int kHitTestInvisible=3, kHidden=2, kCollapsed=1;
constexpr double kExitFade=3;                          // FadeOut of CS_Menu_Exit
constexpr double kResultFade=0.2;                      // FadeInSeconds of BCS_SoulTrickResultWidget
}
void fillRankPanel(pv::vm::Machine& vm,pv::ui::Screen& screen,MainGame& game,Widget& panel,const Widget& window,
                   Instance* item,std::int64_t rank) {
    const Value* skill=skillOf(vm,item);
    if (!skill) return;
    auto own=[&](const char* name) { const Value* v=screen.get(window,name); return v ? screen.text(*v) : std::string(); };
    const Value* skillName=skill->field("SkillName");
    const Value* labels=screen.get(window,"RankLabels");
    std::string name=skillName ? screen.text(*skillName) : std::string();
    if (labels && std::size_t(rank)<labels->items.size()) name+=" "+screen.text(labels->items[std::size_t(rank)]);
    Value description=makeString("");
    if (const Value* data=game.trickRankData(*skill,rank)) if (const Value* d=data->field("SkillDescriptionMain")) description=*d;
    const std::string need=std::to_string(game.trickThreshold(item,game.playerAlcoholMax(),rank)), label=own("RequiredAlcoholLabel");
    if (Widget* w=screen.find(panel,"NameText")) put(*w,"Text",makeString(name));
    if (Widget* w=screen.find(panel,"DescriptionText")) put(*w,"Text",std::move(description));
    if (Widget* w=screen.find(panel,"RequiredAlcoholText"))
        put(*w,"Text",makeString(label.empty() ? format(own("RequiredAlcoholFormat"),need) : label+" : "+need));
}
void GameMenu::attach(pv::vm::Machine& m,pv::ui::Screen& s,MainGame& g,Chobi& c) {
    vm=&m; screen=&s; game=&g; chobi=&c;
    shelf.attach(m,s,g);
    pv::settings::onMenuButton(m,[this](Widget& menu,const std::string& button) {
        if (button=="tricks") {
            const Value* cls=screen->get(menu,"TrickListWidgetClass");
            if (Widget* w=cls ? screen->openDialog(&menu,*cls,pv::settings::kMenuOrder+1) : nullptr) openTricks(*w);
            return;
        }
        const Value* cls=screen->get(menu,"ConfirmDialogClass");
        const Value* message=screen->get(menu,button=="title" ? "ConfirmTitleMessage" : "ConfirmQuitMessage");
        if (cls && message) screen->openConfirm(&menu,*cls,*message,makeString(button),pv::settings::kMenuOrder+1);
    });
    pv::settings::onMenuShown(m,[this](Widget& menu) {
        shelf.fill(menu);
        const auto items=game->trickItems();
        const bool fresh=std::any_of(items.begin(),items.end(),[this](Instance* i) { return game->trickRankNew(i,game->trickRank(i)); });
        if (Widget* badge=screen->find(menu,"TrickNewBadge")) put(*badge,"Visibility",makeInt(fresh ? kHitTestInvisible : kHidden));
    });
}
void GameMenu::reset() {
    curtain=nullptr;
    gone=false;
    list=nullptr;
    chosen=nullptr;
    cards.clear();
    panels.clear();
    ranks=forSoul=false;
}
bool GameMenu::listOpen() const { return list && screen->topWidget()==list; }
void GameMenu::visible(const char* name,int visibility) {
    if (Widget* w=screen->find(*list,name)) put(*w,"Visibility",makeInt(visibility));
}
void GameMenu::answered(const std::string& request) {
    if (request=="title") {
        pv::settings::closeMenu(*vm);
        travel("/Game/Bacchus/Maps/Boot","From=Menu?");
    } else if (request=="quit") leaveGame();
}
// The exit script fades the music and the view out while a random line of Fam is said over black.
void GameMenu::leaveGame() {
    Widget* menu=pv::settings::gameMenu(*vm);
    if (!menu) return;
    const Value* script=screen->get(*menu,"QuitScript");
    const Value* dialogue=screen->get(*menu,"QuitDialogueWidgetClass");
    const int commands=script ? vm->resolve(*script) : -1, cls=dialogue ? vm->resolve(*dialogue) : -1;
    if (commands<0) { quit(); return; }
    chobi->reset();                                     // what ran under the menu ends here
    curtain=screen->createNative("Image");
    curtainTime=0;
    Value black;
    black.kind=Kind::structure;
    for (const char* n:{"R","G","B","A"}) { Value c=makeFloat(*n=='A' ? 1 : 0); c.name=n; black.items.push_back(c); }
    put(*curtain,"ColorAndOpacity",black);
    put(*curtain,"RenderOpacity",makeFloat(0));
    screen->addToViewport(*curtain,pv::settings::kMenuOrder+10);
    if (Widget* text=cls>=0 ? screen->createWidget(cls) : nullptr) screen->addToViewport(*text,pv::settings::kMenuOrder+11);
    chobi->start(commands);
}
void GameMenu::tick(double dt) {
    if (curtain) {
        curtainTime+=dt;
        put(*curtain,"RenderOpacity",makeFloat(std::min(1.0,curtainTime/kExitFade)));
        if (!chobi->running() && !gone) { gone=true; quit(); }
        return;
    }
    if (Widget* menu=pv::settings::gameMenu(*vm)) {
        shelf.tick(dt);
        if (Widget* now=screen->topWidget()==menu && shelf.holds(screen->navCurrent) ? screen->navCurrent : nullptr; now!=shelf.shown()) shelf.describe(now);
    } else shelf.clear();
    if (!list) return;
    if (forSoul && resultTime<kResultFade) {
        resultTime+=dt;
        put(*list,"RenderOpacity",makeFloat(std::min(1.0,resultTime/kResultFade)));
    }
    if (std::none_of(screen->viewport.begin(),screen->viewport.end(),[this](const auto& v) { return v.second==list; })) { reset(); return; }
    // BCS_TrickCardFocusScaleSettings: the card in focus grows to 1.1 in 0.14 s, back in 0.1 s.
    for (Card& card:cards) {
        const double to=card.widget==screen->navCurrent || card.widget==chosen ? 1.1 : 1.0;
        if (card.scale==to) continue;
        card.scale=to>card.scale ? std::min(to,card.scale+0.1*dt/0.14) : std::max(to,card.scale-0.1*dt/0.1);
        Value transform;
        transform.kind=Kind::structure;
        transform.items={pair("X",card.scale,"Y",card.scale)};
        transform.items[0].name="Scale";
        put(*card.widget,"RenderTransform",std::move(transform));
    }
}
void GameMenu::paintCard(Card& card) {
    const Value* skill=skillOf(*vm,card.item);
    const std::int64_t rank=game->trickRank(card.item);
    const bool known=game->trickUnlocked(card.item);
    const Value* picture=screen->get(*list,"CardBackTexture");
    if (known) {
        picture=vm->get(card.item,"Icon");
        if (const Value* icons=skill ? skill->field("Icons") : nullptr; icons && !icons->items.empty())
            picture=&icons->items[std::min(std::size_t(rank),icons->items.size()-1)];
    }
    if (Widget* image=screen->find(*card.widget,"CardImage"); image && picture) {
        const Value* now=screen->get(*image,"Brush");
        Value brush=now ? *now : Value{};
        Value texture;
        texture.kind=Kind::object;
        texture.object=vm->resolve(*picture);
        Value* target=member(brush,"ResourceObject");
        *target=std::move(texture);
        target->name="ResourceObject";
        put(*image,"Brush",std::move(brush));
    }
    if (Widget* badge=screen->find(*card.widget,"NewBadge"))
        put(*badge,"Visibility",makeInt(game->trickRankNew(card.item,rank) ? kHitTestInvisible : kCollapsed));
}
void GameMenu::openTricks(Widget& window) {
    reset();
    Widget* rows[2]={screen->find(window,"TopRow"),screen->find(window,"BottomRow")};
    Widget* popup=screen->find(window,"RankPopupOnRight");
    const Value* cardClass=screen->get(window,"CardClass");
    const Value* panelClass=screen->get(window,"RankPanelClass");
    if (!rows[0] || !rows[1] || !popup || !cardClass || !panelClass) return;
    list=&window;
    const int cls=vm->resolve(*cardClass), panel=vm->resolve(*panelClass);
    // TopRowCount 3 of the widget: three cards above, the other seven below.
    for (Instance* item:game->trickItems()) if (Widget* w=screen->createWidget(cls)) {
        cards.push_back({screen->adopt(*rows[cards.size()<3 ? 0 : 1],*w,"HorizontalBoxSlot"),item,1});
        paintCard(cards.back());
    }
    for (int i=0;i<4;++i) if (Widget* w=screen->createWidget(panel)) panels.push_back(screen->adopt(*popup,*w,"VerticalBoxSlot"));
    for (const char* n:{"RankPopupOnRight","TrickImageOnRight","RankDialogDim"}) visible(n,kCollapsed);
    if (!cards.empty()) { screen->navCurrent=nullptr; screen->navigateTo(cards.front().widget); }
    if (vm->trace) vm->trace("trick list "+std::to_string(cards.size())+" cards");
}
void GameMenu::openResult(Widget& window) {
    openTricks(window);
    list=&window;
    forSoul=true;
    resultTime=0;
    put(window,"RenderOpacity",makeFloat(0));
    visible("OkButton",0);
    visible("BackButton",kCollapsed);
    screen->touchLayout();
    if (cards.empty()) screen->navigateTo(screen->find(window,"OkButton"));
}
void GameMenu::showRanks(Card& card) {
    if (!skillOf(*vm,card.item)) return;
    const std::int64_t rank=game->trickRank(card.item);
    for (std::size_t i=0;i<panels.size();++i) {
        const std::int64_t at=std::int64_t(i);
        if (at<=rank) fillRankPanel(*vm,*screen,*game,*panels[i],*list,card.item,at);
        else {
            const Value* unknown=screen->get(*list,"UnknownText");
            if (Widget* w=screen->find(*panels[i],"NameText")) put(*w,"Text",unknown ? *unknown : makeString(""));
            for (const char* n:{"DescriptionText","RequiredAlcoholText"})
                if (Widget* w=screen->find(*panels[i],n)) put(*w,"Text",makeString(""));
        }
        if (Widget* w=screen->find(*panels[i],"NewBadge"))
            put(*w,"Visibility",makeInt(at<=rank && game->trickRankNew(card.item,at) ? kHitTestInvisible : kCollapsed));
    }
    // The bottle of the trick, fitted into 720 x (720 x DescriptionImageScale).
    const Value* picture=vm->get(card.item,"DescriptionImage");
    const int texture=picture ? vm->resolve(*picture) : -1;
    Widget* image=screen->find(*list,"TrickImageOnRight");
    auto native=vm->natives.find("Image.SetBrushFromTexture");
    if (image && texture>=0 && native!=vm->natives.end()) {
        Value source, match=pv::vm::makeBool(true), result;
        source.kind=Kind::object;
        source.object=texture;
        std::vector<Value*> args{&source,&match};
        pv::vm::Call call{*vm,image,args,result,"SetBrushFromTexture",&native->first};
        native->second(call);
        Value brush=*screen->get(*image,"Brush");
        const Value* size=brush.field("ImageSize");
        const double w=size && size->field("X") ? number(*size->field("X")) : 0, h=size && size->field("Y") ? number(*size->field("Y")) : 0;
        const Value* scale=vm->get(card.item,"DescriptionImageScale");
        const double height=720*(scale && scale->kind!=Kind::unknown && number(*scale)>0 ? number(*scale) : 1.0);
        if (w>0 && h>0) {
            const double fit=std::min(720/w,height/h);
            Value* target=member(brush,"ImageSize");
            *target=pair("X",w*fit,"Y",h*fit);
            target->name="ImageSize";
            put(*image,"Brush",std::move(brush));
        }
    }
    visible("TrickImageOnRight",texture>=0 ? kHitTestInvisible : kCollapsed);
    for (const char* n:{"RankPopupOnRight","RankDialogDim"}) visible(n,kHitTestInvisible);
    ranks=true;
    chosen=card.widget;
    if (forSoul) { visible("OkButton",kCollapsed); visible("BackButton",0); screen->touchLayout(); }
    screen->navigateTo(screen->find(*list,"BackButton"));
    game->trickSeen(card.item);
    paintCard(card);
    if (vm->trace) vm->trace("trick ranks of "+std::to_string(game->trickId(card.item))+", rank "+std::to_string(rank));
}
void GameMenu::closeRanks() {
    for (const char* n:{"RankPopupOnRight","TrickImageOnRight","RankDialogDim"}) visible(n,kCollapsed);
    ranks=false;
    if (forSoul) { visible("OkButton",0); visible("BackButton",kCollapsed); screen->touchLayout(); }
    if (chosen) screen->navigateTo(chosen);
    chosen=nullptr;
}
bool GameMenu::accept() {
    if (!listOpen()) return false;
    if (ranks) { closeRanks(); return true; }
    for (Card& card:cards) if (card.widget==screen->navCurrent) {
        if (game->trickUnlocked(card.item)) showRanks(card);
        return true;
    }
    return back();
}
bool GameMenu::back() {
    if (!listOpen()) return false;
    pv::audio::uiSound(*vm,screen->get(*list,"ReturnSound"));
    if (ranks) closeRanks();
    else if (forSoul) {
        screen->navCurrent=nullptr;
        screen->removeFromViewport(*list);
        reset();
        if (vm->trace) vm->trace("soul result closed");
    } else { screen->closeDialog(false); reset(); pv::settings::updateMenu(*vm); }
    return true;
}
}

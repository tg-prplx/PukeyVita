// Messages of the search that appear when the player comes near (R088): the words of a thing under the
// gaze (FocusingText) and of a door. Read from the x64 code of the original:
//   BCS_ApproachMessageWidget  NativeConstruct 0x144E76490, NativeTick 0x144E766E0, the message
//                              0x144E763E0, the start of a fade 0x144E76790
//   BCS_ApproachMessageActor   BeginPlay 0x144DC74F0, overlap 0x144DC7B10 / 0x144DC7BF0, Tick
//                              0x144DC7C60, facing 0x144DC78A0, shown 0x144DC7D00, cleared 0x144DC77E0
//   BCS_DialogueSubsystem      SetApproachMessage 0x144DE38D0, ClearApproachMessage 0x144DE3010
#include "core/audio.hpp"
#include "core/maingame.hpp"
#include "core/umg.hpp"
#include <algorithm>
#include <cmath>
#include <string>

namespace pv::game {
using namespace pv::vm;
using pv::io::Kind;
using pv::io::Value;
using pv::ui::Widget;
namespace {
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }
void put(Widget& w,const char* n,Value v) { v.name=n; w.values[n]=std::move(v); w.touch(); }
bool kept(const Instance* i,const char* n) { auto it=i->values.find(n); return it!=i->values.end() && truth(it->second); }
}

// The owner and the words; OnApproachMessageChanged(text) when the words change. Only the owner clears.
void MainGame::approachMessage(Instance* owner,const Value* text) {
    Instance* d=vm->wrap(std::string("BCS_DialogueSubsystem"));
    if (!d) return;
    Value& who=d->values["@approachOwner"];
    Value& text0=d->values["@approachText"];
    if (!text && vm->instance(who)!=owner) return;
    const std::string before=text0.type+":"+text0.s;
    if (text) { who=makeObject(owner); text0=*text; } else { who=Value{}; text0=Value{}; text0.kind=Kind::text; }
    if (text0.type+":"+text0.s==before) return;
    if (vm->trace) vm->trace("approach message "+(text0.s.empty() ? std::string("none") : text0.s));
    Value words=text0;
    const Value delegate=*vm->get(d,"OnApproachMessageChanged");
    vm->broadcast(delegate,{&words});
}

// WB_ApproachMessage of WB_SharedDialogue: the words come in FadeDuration (0.2 s) and go the same way; the old words stay
// until they are gone.
void MainGame::tickApproachWidget(double dt) {
    Widget* owner=nullptr;
    if (screen) for (auto& v:screen->viewport) if (v.second && v.second->cls=="WB_SharedDialogue_C") owner=v.second;
    if (owner!=nearText.owner) {
        nearText=Approach{};
        nearText.owner=owner;
        nearText.widget=owner ? screen->find(*owner,"WB_ApproachMessage") : nullptr;
        nearText.text=nearText.widget ? screen->find(*nearText.widget,"TextBlock_Message") : nullptr;
        if (nearText.widget) {                              // NativeConstruct
            put(*nearText.widget,"RenderOpacity",makeFloat(0));
            put(*nearText.widget,"Visibility",makeInt(1));
            screen->touchLayout();
        }
    }
    if (!nearText.widget || !nearText.text) return;
    Instance* d=vm->wrap(std::string("BCS_DialogueSubsystem"));
    const auto kept=d->values.find("@approachText");
    const Value words=kept!=d->values.end() ? kept->second : Value{};
    const std::string key=words.s.empty() ? std::string() : words.type+":"+words.s;
    const Value* length=screen->get(*nearText.widget,"FadeDuration");
    if (key!=nearText.shown) {
        nearText.shown=key;
        if (!key.empty()) {
            put(*nearText.text,"Text",words);
            put(*nearText.widget,"Visibility",makeInt(3));
            screen->touchLayout();
        }
        if (vm->trace) vm->trace("approach text "+(key.empty() ? std::string("goes") : key));
        nearText.from=nearText.now;
        nearText.to=key.empty() ? 0 : 1;
        nearText.at=0;
        nearText.length=std::max(0.0,length && length->kind!=Kind::unknown ? number(*length) : 0.2);
        if (nearText.length<=0) nearText.length=1e-6;
    }
    if (nearText.length<=0) return;
    nearText.at=std::min(nearText.length,nearText.at+std::max(0.0,dt));
    nearText.now=nearText.from+(nearText.to-nearText.from)*(nearText.at/nearText.length);
    put(*nearText.widget,"RenderOpacity",makeFloat(nearText.now));
    if (nearText.at<nearText.length) return;
    nearText.length=0;
    if (nearText.to<=0) { put(*nearText.widget,"Visibility",makeInt(1)); screen->touchLayout(); }
}

// The camera looks at the thing: the angle on the floor is at most MaxFacingAngle.
bool MainGame::approachFacing(Instance* a) {
    double at[3];
    if (!actorLocation(a,at)) return false;
    const double dx=at[0]-walkX, dy=at[1]-walkY, far=std::hypot(dx,dy);
    if (far*far<1) return true;
    const Value* widest=vm->get(a,"MaxFacingAngle");
    const double angle=widest && widest->kind!=Kind::unknown ? std::max(0.0,std::min(180.0,number(*widest))) : 60.0;
    const double deg=3.14159265358979323846/180;
    return (dx*std::cos(walkYaw*deg)+dy*std::sin(walkYaw*deg))/far>=std::cos(angle*deg);
}

void MainGame::approachGone(Instance* a) {
    approachMessage(a,nullptr);
    auto id=a->values.find("@lineId");
    if (id!=a->values.end() && integer(id->second)>0) {
        if (chobi && integer(id->second)==chobi->dialogueId) chobi->dialogue(nullptr);
        set(a,"@lineId",makeInt(0));
    }
    set(a,"@shown",makeBool(false));
}

void MainGame::approachShow(Instance* a) {
    if (kept(a,"@shown")) return;
    Instance* progress=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
    Value words=*vm->get(a,"ApproachMessage");
    const Value away=*vm->get(a,"MessageWhileFamUnavailable");
    Value voice;
    if (!away.s.empty() && (kept(progress,"@famInRoom") || challengeMode())) {
        words=away;                                         // Fam is in her room, or it is the last level
    } else {
        // The first variant whose key is owned from its level on.
        const Value variants=*vm->get(a,"KeyVariants");
        const std::int64_t level=integer(*vm->get(progress,"CurrentGameLevel"));
        for (const Value& v:variants.items) {
            const Value* least=v.field("MinGameLevel");
            const Value* key=v.field("KeyItem");
            if (!key || (least && level<integer(*least))) continue;
            const int item=vm->resolve(*key);
            const Value* id=item>=0 ? vm->objects.property(item,"KeyItemID") : nullptr;
            if (!id || id->s.empty() || !soulHasKeyItem(std::string(id->s))) continue;
            if (const Value* t=v.field("Message")) words=*t;
            if (const Value* sound=v.field("Voice")) voice=*sound;
            const Value* spoken=v.field("bShowAsDialogue");
            if (!spoken || !truth(*spoken) || !chobi) break;
            // Spoken: a line of the dialogue, when no other line is there and nothing waits for a key.
            Instance* d=vm->wrap(std::string("BCS_DialogueSubsystem"));
            auto line=d->values.find("CurrentDialogueText");
            const bool busy=(line!=d->values.end() && !line->second.s.empty()) || chobi->waitsForNext();
            approachMessage(a,nullptr);
            if (busy) return;                               // tried again in the next frame
            words.name="CurrentDialogueText";
            chobi->dialogue(&words);
            set(a,"@lineId",makeInt(chobi->dialogueId));
            if (vm->trace) vm->trace("approach line "+words.s);
            pv::audio::approachVoice(*vm,voice);
            set(a,"@shown",makeBool(true));
            return;
        }
    }
    approachMessage(a,&words);
    pv::audio::approachVoice(*vm,voice);
    set(a,"@shown",makeBool(true));
}

// The player in the Trigger of each door; near=false: there is no player to come near.
void MainGame::tickApproach(bool near) {
    for (std::size_t k=0;k<actors.size();++k) {
        Instance* a=actors[k];
        if (a->destroyed || a->object<0 || !vm->isA(a,"BCS_ApproachMessageActor")) continue;
        const bool hidden=subLevels.count(vm->objects.all[std::size_t(a->object)].package) && !levelShown(a);
        const bool in=near && !hidden && playerInside(a);
        if (in!=kept(a,"@inside")) {
            set(a,"@inside",makeBool(in));
            if (vm->trace) vm->trace(std::string(in ? "player at " : "player leaves ")+a->cls);
            if (!in) approachGone(a);
        }
        if (!in) continue;
        const Value* facing=vm->get(a,"bRequireFacing");
        if (facing && facing->kind!=Kind::unknown && !truth(*facing)) { approachShow(a); continue; }
        if (approachFacing(a)) approachShow(a);
        else if (kept(a,"@shown")) approachGone(a);
    }
}
}
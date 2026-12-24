// Rabbits of the search mode (R035): rabbit assignment per search (MainGameRule.RabbitRules,
// RabbitAppearChance, CoinRabbitSpots, CoinRabbitChance), the active rabbit's point, its script
// (CS_Search_Rabbit: +50 coins, memo) and the found marks. Spec: build/code/r035_soul.md 7.6,
// findings: build/code/r035_rabbit.md.
//
// Native parts reproduced from the x64 code (build/code/agent_soulcode/dis_prepare_rabbits.txt,
// dis_rabbit_assign.txt, build/code/agent_soul/dis_1b080.txt, dis_cb580.txt, dis_cb787.txt):
// PrepareRabbitAndActivePoints 0x144E16B50, GenerateRabbitAssignments 0x144E1E500 and the found
// mark 0x144E1B080. No save data: the "resumed" branch is not reproduced, so assignments are
// rebuilt on every activation and bFound only lives for the current search.
// Diagnostic: PV_RABBIT=20[,21,...] forces those rabbit spots to appear in the current search
// (PV_RABBIT_MEMO=NAME assigns a memo to the forced rabbits) for testing.
#include "core/maingame.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <set>
#include <string>
#include <vector>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::io::Kind;
namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }
Value nameValue(const std::string& s) { Value v; v.kind=Kind::name; v.s=s; return v; }
bool given(const Value* v) { return v && v->kind!=Kind::unknown; }
const Value* prop(Machine& m,Instance* i,const char* n) {
    if (!i) return nullptr;
    auto it=i->values.find(n);
    if (it!=i->values.end()) return &it->second;
    return i->object>=0 ? m.objects.property(i->object,n) : nullptr;
}
bool flag(Machine& m,Instance* i,const char* n,bool otherwise=false) {
    const Value* v=prop(m,i,n);
    return given(v) ? truth(*v) : otherwise;
}
std::int64_t intProp(Machine& m,Instance* i,const char* n,std::int64_t otherwise=0) {
    const Value* v=prop(m,i,n);
    return given(v) ? integer(*v) : otherwise;
}
std::string nameProp(Machine& m,Instance* i,const char* n) {
    const Value* v=prop(m,i,n);
    if (!given(v) || v->kind==Kind::boolean || v->kind==Kind::int32) return std::string();
    return v->s;
}
std::string localized(Machine& m,const Value* v) {
    if (!given(v)) return std::string();
    std::string out;
    if (m.objects.localize(*v,m.language,out) && !out.empty()) return out;
    return v->s;
}
void invoke(Machine& m,Instance* self,const std::string& key,std::vector<Value> values) {
    auto it=m.natives.find(key);
    if (it==m.natives.end()) return;
    std::vector<Value*> refs;
    for (auto& v:values) refs.push_back(&v);
    Value result;
    const std::string name=key.substr(key.find('.')+1);
    const std::string k=key;
    Call c{m,self,refs,result,name,&k};
    it->second(c);
}
const char* const ruleFor="/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule";
const char* const rabbitClass="BCS_InteractObject_Rabbit";

// ---- Acquired rabbit memos / tips (BCS_PlayerProgressSubsystem, R035) ----------------------------
// The save data keeps AcquiredTipIDs (+0x180) and bHasAcquiredRabbitMemo (+0x17D); here the set lives
// on the progress object as @acquiredTipIDs and @hasAcquiredRabbitMemo.
bool hasTip(Machine& m,const std::string& id) {
    if (id.empty()) return false;
    Instance* p=m.wrap(std::string("BCS_PlayerProgressSubsystem"));
    if (!p) return false;
    auto check=[&](const Value* v) {
        if (!v || v->kind!=Kind::array) return false;
        for (auto& e:v->items) if (e.s==id) return true;
        return false;
    };
    auto it=p->values.find("@acquiredTipIDs");
    if (it!=p->values.end() && check(&it->second)) return true;
    return check(prop(m,p,"AcquiredTipIDs"));
}
void addTip(Machine& m,const std::string& id) {
    if (id.empty()) return;
    Instance* p=m.wrap(std::string("BCS_PlayerProgressSubsystem"));
    if (!p) return;
    auto& arr=p->values["@acquiredTipIDs"];
    if (arr.kind!=Kind::array) { arr=Value{}; arr.kind=Kind::array; arr.name="@acquiredTipIDs"; }
    for (auto& e:arr.items) if (e.s==id) return;
    Value e=nameValue(id);
    e.name.clear();
    arr.items.push_back(std::move(e));
}
// HasAcquiredTip (0x144E0BDB0): the first memo has two names, and old saves have a flag for it.
bool tipOwned(Machine& m,const std::string& id) {
    if (id!="RabbitMemo" && id!="Memo000") return hasTip(m,id);
    Instance* p=m.wrap(std::string("BCS_PlayerProgressSubsystem"));
    return hasTip(m,"RabbitMemo") || hasTip(m,"Memo000") || flag(m,p,"@hasAcquiredRabbitMemo",false) || flag(m,p,"bHasAcquiredRabbitMemo",false);
}
// 0x144E0DC30: true when the tip is new.
bool acquireTip(Machine& m,const std::string& id) {
    if (id=="RabbitMemo") return acquireTip(m,"Memo000");
    if (id.empty() || id=="None" || tipOwned(m,id)) return false;
    addTip(m,id);
    if (m.trace) m.trace("tip acquired "+id);
    return true;
}bool hasKey(Machine& m,const std::string& id) {
    if (id.empty() || id=="None") return true;
    Instance* soul=m.wrap(std::string("BCS_SoulSubsystem"));
    const Value* owned=prop(m,soul,"OwnedKeyItemIDs");
    if (owned && owned->kind==Kind::array) for (auto& e:owned->items) if (e.s==id) return true;
    return false;
}
// The memos rabbits carry (0x144E36C30).
const char* const rabbitMemos[]={"Memo000","Memo010","Memo020","Memo030","Memo040","Memo050","Memo060",
    "Memo070","Memo080","Memo090","Memo100","Memo110","Memo120","Memo140"};
bool allRabbitMemosAcquired(Machine& m) {                    // 0x144E36790
    for (const char* id:rabbitMemos) if (!tipOwned(m,id)) return false;
    return true;
}
}

bool MainGame::tipAcquired(const std::string& id) { return tipOwned(*vm,id); }
bool MainGame::tipRead(const std::string& id) {              // 0x144E0BF10
    const Value* read=prop(*vm,vm->wrap(std::string("BCS_PlayerProgressSubsystem")),"ReadTipIDs");
    return read && read->kind==Kind::array && std::any_of(read->items.begin(),read->items.end(),[&](const Value& v) { return v.s==id; });
}
void MainGame::markTipRead(const std::string& id) {          // 0x144E0DD60
    if (id.empty() || tipRead(id)) return;
    Value& read=vm->wrap(std::string("BCS_PlayerProgressSubsystem"))->values["ReadTipIDs"];
    if (read.kind!=Kind::array) { read=Value{}; read.kind=Kind::array; read.name="ReadTipIDs"; }
    Value e=nameValue(id);
    e.name.clear();
    read.items.push_back(std::move(e));
    autosave(false);
}
void MainGame::attachRabbits() {
    Machine& m=*vm;
    auto currentRabbit=[this]()->Instance* {
        Instance* s=searchSubsystem();
        if (!s) return nullptr;
        auto it=s->values.find("@rabbitCurrent");
        return it!=s->values.end() ? vm->instance(it->second) : nullptr;
    };
    auto currentMemo=[this,currentRabbit]()->std::string {
        Instance* r=currentRabbit();
        if (!r) return std::string();
        const Value* v=prop(*vm,r,"@rabbitMemo");
        return given(v) ? v->s : std::string();
    };
    // A found rabbit (0x144E1B080): bFound = 1, the rabbit is switched off and hidden, the active
    // rabbit becomes the first still unfound entry (in assignment order); RABBIT_FOUND is the
    // achievement (logged), then the game is saved.
    auto markFound=[this,currentRabbit](Instance* r) {
        if (!r) return;
        if (flag(*vm,r,"@rabbitFound",false)) {
            r->values.erase("@rabbitScriptRunning");
            return;
        }
        const int spot=int(intProp(*vm,r,"InteractPointID",0));
        r->values.erase("@rabbitScriptRunning");
        set(r,"@rabbitFound",makeBool(true));
        r->values["@enabled"]=makeBool(false);
        r->values.erase("@pointActive");
        set(r,"bHidden",makeBool(true));
        if (r->object>=0) hiddenActors.insert(r->object);
        Instance* s=searchSubsystem();
        if (s) {
            auto cur=s->values.find("@rabbitCurrent");
            if (cur!=s->values.end() && vm->instance(cur->second)==r) s->values.erase(cur);
            auto interacting=s->values.find("CurrentInteractingObject");
            if (interacting!=s->values.end() && vm->instance(interacting->second)==r) s->values.erase(interacting);
        }
        // Recompute ActiveRabbitObject (+0x1F4), ActiveRabbitSpot (+0x1F3), bRabbitFoundInSearch (+0x1FC).
        Instance* active=nullptr;
        std::int64_t activeSpot=0, activeOrder=std::numeric_limits<std::int64_t>::max();
        bool anyFound=false;
        for (Instance* a:actors) {
            if (!a || a->destroyed || !vm->isA(a,rabbitClass)) continue;
            if (!flag(*vm,a,"@rabbitAssigned",false)) continue;
            if (flag(*vm,a,"@rabbitFound",false)) { anyFound=true; continue; }
            const std::int64_t order=intProp(*vm,a,"@rabbitOrder",0);
            if (active && order>=activeOrder) continue;
            active=a;
            activeOrder=order;
            activeSpot=intProp(*vm,a,"InteractPointID",0);
        }
        if (s) {
            set(s,"ActiveRabbitObject",makeObject(active));
            set(s,"ActiveRabbitSpot",makeInt(activeSpot));
            set(s,"bRabbitFoundInSearch",makeBool(anyFound));
        }
        if (vm->trace) vm->trace("rabbit found "+std::to_string(spot));
        autosave();                                     // 0x144E1B22F
    };

    // Progress natives used by rabbit memos (HasAcquiredRabbitMemo / HasAcquiredTip / Mark*).
    m.natives["BCS_PlayerProgressSubsystem.HasAcquiredTip"]=[this](Call& call) {
        call.result=makeBool(tipOwned(*vm,arg(call,0).s));
    };
    m.natives["BCS_PlayerProgressSubsystem.HasAcquiredRabbitMemo"]=[this](Call& call) {
        call.result=makeBool(tipOwned(*vm,"Memo000"));
    };
    m.natives["BCS_PlayerProgressSubsystem.MarkTipAcquired"]=[this](Call& call) {
        call.result=makeBool(acquireTip(*vm,arg(call,0).s));
    };
    m.natives["BCS_PlayerProgressSubsystem.MarkRabbitMemoAcquired"]=[this](Call& call) {
        call.result=makeBool(acquireTip(*vm,"Memo000"));
    };

    // Interaction with a rabbit (BCS_InteractObject_Rabbit::Interacted, 0x144DCB787): the base
    // BCS_InteractObject.Interacted runs first, then the rabbit's Script (CS_Search_Rabbit) starts.
    // The script commands act on the current rabbit; its completion marks the rabbit found.
    m.natives["BCS_InteractObject_Rabbit.Interacted"]=[this,currentRabbit,markFound](Call& call) {
        Instance* r=call.self;
        if (!r || r->destroyed) return;
        if (!flag(*vm,r,"@enabled",false)) return;
        if (!flag(*vm,r,"@pointActive",false)) return;
        if (flag(*vm,r,"@rabbitFound",false)) return;
        if (chobi->running()) return;                       // CanAcceptInteractInput is false during a script
        const int spot=int(intProp(*vm,r,"InteractPointID",0));
        const std::string required=nameProp(*vm,r,"RequiredKeyItemID");
        if (!required.empty() && required!="None" && !hasKey(*vm,required)) {
            if (vm->trace) vm->trace("rabbit "+std::to_string(spot)+" requires key "+required);
            return;
        }
        // Base BCS_InteractObject.Interacted (clears the approach message, broadcasts OnInteracted).
        invoke(*vm,r,"BCS_InteractObject.Interacted",{});
        Instance* s=searchSubsystem();
        if (s) {
            s->values["@rabbitCurrent"]=makeObject(r);
            s->values["CurrentInteractingObject"]=makeObject(r);
        }
        int script=-1;
        const Value* sv=prop(*vm,r,"Script");
        if (given(sv)) script=vm->resolve(*sv);
        if (script<0) { markFound(r); return; }
        r->values["@rabbitScriptRunning"]=makeBool(true);
        if (vm->trace) vm->trace("rabbit "+std::to_string(spot)+" script start");
        chobi->start(script);
    };

    // Script completion of a rabbit: polled after Chobi ticks. When no script runs any more, mark
    // the rabbit found (0x144E1B080) and clear the current rabbit.
    m.tickers.push_back([this,markFound](double) {
        for (Instance* a:actors) {
            if (!a || a->destroyed) continue;
            auto it=a->values.find("@rabbitScriptRunning");
            if (it==a->values.end() || !truth(it->second)) continue;
            if (chobi->running()) continue;
            markFound(a);
        }
    });

    // Active rabbit queries of BCS_SearchModeSubsystem.
    m.natives["BCS_SearchModeSubsystem.GetActiveRabbitSpot"]=[this](Call& call) {
        Instance* s=searchSubsystem();
        call.result=makeInt(intProp(*vm,s,"ActiveRabbitSpot",0));
    };
    m.natives["BCS_SearchModeSubsystem.IsRabbitFoundInSearch"]=[this](Call& call) {
        Instance* s=searchSubsystem();
        call.result=makeBool(flag(*vm,s,"bRabbitFoundInSearch",false));
    };

    // ---- ChobiScript commands and conditions of CS_Search_Rabbit ------------------------------
    chobiCommands["BCS_ChobiCommand_AddCoin"]=[this](int object) {
        const Value* amount=vm->objects.property(object,"Amount");
        const std::int64_t n=given(amount) ? integer(*amount) : 0;
        if (vm->trace) vm->trace("add coin "+std::to_string(n));
        if (n) invoke(*vm,nullptr,"BCS_PlayerProgressSubsystem.AddCoin",{makeInt(n)});
    };
    chobiCommands["BCS_ChobiCommand_Achievement"]=[this](int object) {
        const Value* id=vm->objects.property(object,"AchievementId");
        if (vm->trace) vm->trace("achievement "+(given(id) ? id->s : std::string()));
    };
    // ShowBlackBelt (0x144D84450): BlackBeltWidgetClass gets ChobiSetText(Text) and goes on the
    // viewport at order 0; it plays its Start animation and takes itself off. The script goes on.
    chobiCommands["BCS_ChobiCommand_ShowBlackBelt"]=[this](int object) {
        const Value* text=vm->objects.property(object,"Text");
        if (vm->trace) vm->trace("black belt "+localized(*vm,text));
        Value path;
        const auto chosen=chobi->settings.find("BlackBeltWidgetClass");
        path.s=chosen!=chobi->settings.end() && !chosen->second.empty() ? chosen->second
            : std::string("/Game/Bacchus/Art/UI/Common/WB_MessageBlackBelt.WB_MessageBlackBelt_C");
        const int cls=vm->resolve(path);
        pv::ui::Widget* belt=cls>=0 && screen ? screen->createWidget(cls) : nullptr;
        if (!belt) return;
        Value shown=text ? *text : Value{};
        vm->event(belt,"ChobiSetText",{shown});
        screen->addToViewport(*belt,0);
    };
    // Only the fourteen memos of rabbits have a text (0x144E36E10).
    chobi->rabbitMemo=[currentMemo] {
        const std::string memo=currentMemo();
        for (const char* id:rabbitMemos) if (memo==id) return memo;
        return std::string();
    };
    chobi->rabbitMemoRead=[this](const std::string& memo) { acquireTip(*vm,memo); };
    chobiCommands["BCS_ChobiCommand_MarkRabbitMemoAcquired"]=[this](int) {
        acquireTip(*vm,"Memo000");
    };
    // Keep the handler installed before this file (maingame_soul.cpp: CallFunction for soul
    // scripts) and fall back to it for non-rabbit scripts and for ShowCoinPanel/HideCoinPanel
    // (BP functions of BP_InteractObject_Rabbit_C, called by that handler through vm->event).
    std::function<void(int)> priorCall;
    if (auto it=chobiCommands.find("CBS_Command_CallFunction"); it!=chobiCommands.end()) priorCall=it->second;
    chobiCommands["CBS_Command_CallFunction"]=[this,currentRabbit,priorCall](int object) {
        Instance* r=currentRabbit();
        if (!r) { if (priorCall) priorCall(object); return; }
        const Value* fn=vm->objects.property(object,"FunctionName");
        const std::string name=given(fn) ? fn->s : std::string();
        if (vm->trace) vm->trace("rabbit call "+name);
        if (name=="PlayVanish") {
            // PlayVanish (0x144DCB8E0): hides RabbitSprite, shows the smoke and plays it once;
            // HandleSmokeFinished (0x144DCB330) hides it.
            rabbitPart(r,"RabbitSprite",false);
            rabbitPart(r,"SmokeFlipbook",true);
            if (const Value* part=vm->get(r,"SmokeFlipbook")) if (Instance* smoke=vm->instance(*part)) {
                set(smoke,"@hideAtEnd",makeBool(true));
                set(smoke,"bLooping",makeBool(false));
                auto play=vm->natives.find("PaperFlipbookComponent.PlayFromStart");
                if (play!=vm->natives.end()) {
                    std::vector<Value*> none;
                    Value result;
                    Call call{*vm,smoke,none,result,"PlayFromStart",&play->first};
                    play->second(call);
                }
            }
            r->values["@rabbitVanished"]=makeBool(true);
            return;
        }
        if (name=="ShowMemo" || name=="HideMemo") {         // 0x144DCBA50 / 0x144DCB350
            rabbitPart(r,"MemoSprite",name=="ShowMemo");
            return;
        }
        if (name=="ShowCoinPanel" || name=="HideCoinPanel") {
            if (priorCall) priorCall(object);            // BP ShowCoinPanel / HideCoinPanel -> WB_Coin
            return;
        }
        if (priorCall) priorCall(object);
    };
    chobiConditions["BCS_ChobiCondition_RabbitHasMemo"]=[this,currentRabbit](int) {
        Instance* r=currentRabbit();
        if (!r) return false;
        const Value* memo=prop(*vm,r,"@rabbitMemo");
        return given(memo) && !memo->s.empty() && memo->s!="None";
    };
    chobiConditions["BCS_ChobiCondition_RabbitMemoAcquired"]=[this](int) {
        return tipOwned(*vm,"Memo000");
    };
}

// The sprites of a rabbit: itself, the note it leaves and the smoke it goes away in.
void MainGame::rabbitPart(Instance* rabbit,const char* name,bool on) {
    const Value* part=rabbit ? vm->get(rabbit,name) : nullptr;
    if (Instance* c=part ? vm->instance(*part) : nullptr) set(c,"bVisible",makeBool(on));
}
// Called at the end of activatePoints after activateSouls (maingame_search.cpp).
// PrepareRabbitAndActivePoints (0x144E16B50): hide every rabbit, then build this search's
// assignments with GenerateRabbitAssignments (0x144E1E500): RabbitRules first, then (on a win)
// one coin rabbit from CoinRabbitSpots with CoinRabbitChance. The rule gates RabbitAppearChance
// and bIsEventScene apply before assignment. PV_RABBIT overrides the result for diagnostics.
void MainGame::activateRabbits(bool win) {
    Instance* s=searchSubsystem();
    if (!s) return;
    s->values.erase("@rabbitCurrent");
    s->values.erase("CurrentInteractingObject");
    set(s,"ActiveRabbitObject",makeObject(nullptr));
    set(s,"ActiveRabbitSpot",makeInt(0));
    set(s,"bRabbitFoundInSearch",makeBool(false));

    auto hide=[this](Instance* a,bool hidden) {
        if (!a) return;
        set(a,"bHidden",makeBool(hidden));
        if (a->object>=0) { if (hidden) hiddenActors.insert(a->object); else hiddenActors.erase(a->object); }
    };
    auto findRabbit=[this](int spot)->Instance* {
        for (Instance* a:actors)
            if (a && !a->destroyed && vm->isA(a,rabbitClass) && int(intProp(*vm,a,"InteractPointID",0))==spot) return a;
        return nullptr;
    };

    // Diagnostics: PV_TIPS=Memo010,PaintingMemo01 gives those memos when a search starts.
    if (const char* env=std::getenv("PV_TIPS")) {
        const std::string all=env;
        for (std::size_t at=0;at<all.size();) {
            const std::size_t end=std::min(all.find(',',at),all.size());
            acquireTip(*vm,all.substr(at,end-at));
            at=end+1;
        }
    }

    // 0x144E16B50 step 1: disable and hide all rabbit objects; clear the assignment marks.
    std::set<int> presentSpots;
    for (Instance* a:actors) {
        if (!a || a->destroyed || !vm->isA(a,rabbitClass)) continue;
        hide(a,true);
        a->values["@enabled"]=makeBool(false);
        a->values.erase("@pointActive");
        a->values.erase("@rabbitAssigned");
        a->values.erase("@rabbitOrder");
        a->values.erase("@rabbitScriptRunning");
        a->values.erase("@rabbitVanished");
        rabbitPart(a,"RabbitSprite",true);
        rabbitPart(a,"MemoSprite",false);
        rabbitPart(a,"SmokeFlipbook",false);
        set(a,"@rabbitFound",makeBool(false));
        set(a,"@rabbitMemo",makeString(""));
        set(a,"@rabbitRuleName",nameValue(""));
        presentSpots.insert(int(intProp(*vm,a,"InteractPointID",0)));
    }
    // Event scene: no rabbits (PrepareRabbitAndActivePoints checks bIsEventScene +0xC8).
    if (flag(*vm,s,"bIsEventScene",false)) { if (vm->trace) vm->trace("rabbits skipped: event scene"); return; }

    // polish: ResumeFromSave / PrepareRabbitAndActivePoints (0x144E16B50): on resume take the
    // rabbit layout (SearchState.RabbitAssignments with bFound, RabbitSpotName) from the snapshot
    // instead of rolling RabbitRules/CoinRabbitSpots again.
    struct Entry { int spot=0; std::string memo; std::string ruleName; bool found=false; };
    std::vector<Entry> assigned;
    Instance* progress=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
    const bool resumed=s->values.count("@resumingSearch") && truth(s->values["@resumingSearch"]);
    const bool fromSnapshot=resumed && progress && progress->values.count("@rsRabbitAssignments");
    if (!fromSnapshot) {
    vm->require(ruleFor);
    Instance* rule=vm->wrap(vm->objects.find(ruleFor,"DA_MainGameRule"));
    double appearChance=0.3;                                // constructor 0x144DE829E (0x3E99999A)
    double coinChance=0.5;                                  // constructor 0x144DE82BD (0x3F000000)
    std::vector<int> coinSpots{20,21,22,23,25};             // constructor 0x144DE83A9: 14 15 16 17 19
    if (rule) {
        const Value* v=prop(*vm,rule,"RabbitAppearChance");
        if (given(v)) appearChance=number(*v);
        v=prop(*vm,rule,"CoinRabbitChance");
        if (given(v)) coinChance=number(*v);
        v=prop(*vm,rule,"CoinRabbitSpots");
        if (given(v) && v->kind==Kind::array && !v->items.empty()) {
            coinSpots.clear();
            for (auto& e:v->items) coinSpots.push_back(int(integer(e)));
        }
    }

    struct Rule { std::string name,memoRule; std::vector<int> spots; std::vector<std::string> memos,required,forbidden; double chance=0; int appear=0; std::int64_t minLevel=0; bool requiresFamWin=false; };
    std::vector<Rule> rules;
    const Value* givenRules=prop(*vm,rule,"RabbitRules");
    if (!given(givenRules) || givenRules->kind!=Kind::array || givenRules->items.empty()) {
        // Values of the constructor of the rule asset (0x144DE83D3..0x144DE9269), which it omits: the first
        // memo waits in the room of Fam after a win over her, the others follow it.
        rules={{"First","",{30},{"Memo000"},{},{"Memo000"},1.0,0,0,true},
               {"Bar","",{20,21,22,23,25},{"Memo010","Memo020","Memo030","Memo040","Memo050","Memo060","Memo070",
                   "Memo080","Memo090","Memo110"},{"Memo000"},{},0.5,0,0,false},
               {"Toilet","",{24},{"Memo100"},{"Memo000"},{},1.0,1,0,false},
               {"Counter","",{21},{"Memo120"},{},{},1.0,0,3,false},
               {"FamRoom","",{28},{"Memo140"},{},{},1.0,0,0,false}};
    }
    if (given(prop(*vm,rule,"RabbitRules"))) {
        const Value* rv=prop(*vm,rule,"RabbitRules");
        if (rv->kind==Kind::array) for (auto& item:rv->items) {
            Rule r;
            if (const Value* f=item.field("Name")) r.name=f->s;
            if (const Value* f=item.field("Spots")) if (f->kind==Kind::array) for (auto& e:f->items) r.spots.push_back(int(integer(e)));
            if (const Value* f=item.field("MemoIDs")) if (f->kind==Kind::array) for (auto& e:f->items) if (!e.s.empty()) r.memos.push_back(e.s);
            if (const Value* f=item.field("Chance")) r.chance=number(*f);
            if (const Value* f=item.field("AppearOn")) r.appear=int(integer(*f));
            if (const Value* f=item.field("RequiredIDs")) if (f->kind==Kind::array) for (auto& e:f->items) if (!e.s.empty()) r.required.push_back(e.s);
            if (const Value* f=item.field("ForbiddenIDs")) if (f->kind==Kind::array) for (auto& e:f->items) if (!e.s.empty()) r.forbidden.push_back(e.s);
            if (const Value* f=item.field("MinLevel")) r.minLevel=integer(*f);
            if (const Value* f=item.field("bRequiresFamWin")) r.requiresFamWin=truth(*f);
            rules.push_back(std::move(r));
        }
    }
    const std::int64_t level=intProp(*vm,progress,"CurrentGameLevel",1);
    const bool famWon=flag(*vm,progress,"@famWon",false);
    auto isAcquired=[&](const std::string& id) { return tipOwned(*vm,id); };
    auto rollChance=[this](double p) {
        if (!(p>0)) return false;
        if (p>=1) return true;
        return double(random(1000000u))/1000000.0 < p;
    };
    auto constraints=[&](const Rule& r) {
        if (r.appear==0 && !win) return false;
        if (r.appear==1 && win) return false;
        // appear >= 2 (Both) is allowed on either result (default is Win = 0).
        if (r.minLevel>level) return false;
        if (r.requiresFamWin && !famWon) return false;
        for (auto& id:r.required) if (!isAcquired(id)) return false;
        for (auto& id:r.forbidden) if (isAcquired(id)) return false;
        return true;
    };
    auto availableMemos=[&](const Rule& r,const std::set<std::string>& used) {
        std::vector<std::string> out;
        for (auto& id:r.memos) {
            if (id.empty() || isAcquired(id) || used.count(id)) continue;
            if (std::find(out.begin(),out.end(),id)==out.end()) out.push_back(id);
        }
        return out;
    };

    std::set<int> usedSpots;
    if (rule && appearChance>0) {
        // On the last game level (IsAtLastGameLevel 0x144E0C5B0) PrepareRabbitAndActivePoints
        // (0x144E170C3..144E17356) skips 0x144E1E500 and adds at most one "Challenge" rabbit:
        // {20,21,23} on a win, {24 RabbitToilet} on a loss, rolled with RabbitAppearChance.
        bool lastLevel=false;
        if (const Value* levels=prop(*vm,rule,"GameLevelDatas")) {
            const std::int64_t n=levels->kind==Kind::array ? std::int64_t(levels->items.size()) : 0;
            lastLevel=n>1 && level==n;
        }
        if (lastLevel) {
            std::vector<int> candidates;
            const int base[3]={20,21,23};
            if (win) { for (int spot:base) if (presentSpots.count(spot)) candidates.push_back(spot); }
            else if (presentSpots.count(24)) candidates.push_back(24);
            if (!candidates.empty() && rollChance(appearChance)) {
                const int spot=candidates[random(std::uint32_t(candidates.size()))];
                assigned.push_back({spot,std::string(),"Challenge",false});
                usedSpots.insert(spot);
            }
        } else {
        // 0x144E1E500 first pass: single-spot rules reserve their spot in a TSet (second-pass
        // multi-spot rules do not pick a reserved spot).
        std::set<int> reserved;
        {
            std::set<std::string> none;
            for (auto& r:rules) {
                if (r.spots.size()!=1 || r.spots[0]==0) continue;
                if (constraints(r) && !availableMemos(r,none).empty()) reserved.insert(r.spots[0]);
            }
        }
        // 0x144E1E500 second pass: rule rabbits, in order of RabbitRules.
        std::set<std::string> usedMemos;
        for (auto& r:rules) {
            if (!constraints(r)) continue;
            auto memos=availableMemos(r,usedMemos);
            if (memos.empty()) continue;
            std::vector<int> candidates;
            for (int spot:r.spots) {
                if (spot==0) continue;
                if (!presentSpots.count(spot)) continue;
                if (usedSpots.count(spot)) continue;
                if (r.spots.size()!=1 && reserved.count(spot)) continue;
                if (std::find(candidates.begin(),candidates.end(),spot)==candidates.end()) candidates.push_back(spot);
            }
            if (candidates.empty()) continue;
            if (!rollChance(r.chance)) continue;
            const int spot=candidates[random(std::uint32_t(candidates.size()))];
            const std::string memo=memos[random(std::uint32_t(memos.size()))];
            assigned.push_back({spot,memo,r.name,false});
            usedSpots.insert(spot);
            usedMemos.insert(memo);
        }
        // 0x144E1E500 coin rabbit pass: only on a win, one random spot of CoinRabbitSpots with
        // CoinRabbitChance, once every rabbit memo is acquired (0x144E1F0B2).
        if (win && allRabbitMemosAcquired(*vm)) {
            std::vector<int> candidates;
            for (int spot:coinSpots) {
                if (spot==0 || !presentSpots.count(spot) || usedSpots.count(spot)) continue;
                if (std::find(candidates.begin(),candidates.end(),spot)==candidates.end()) candidates.push_back(spot);
            }
            if (!candidates.empty() && rollChance(coinChance)) {
                const int spot=candidates[random(std::uint32_t(candidates.size()))];
                assigned.push_back({spot,std::string(),"Coin",false});
                usedSpots.insert(spot);
            }
        }
        }
    }

    // Diagnostics: PV_RABBIT=20,22 forces those spots; PV_RABBIT_MEMO=ID gives them a memo.
    if (const char* env=std::getenv("PV_RABBIT")) {
        std::string memoEnv;
        if (const char* me=std::getenv("PV_RABBIT_MEMO")) memoEnv=me;
        const std::string all=env;
        for (std::size_t at=0; at<all.size();) {
            while (at<all.size() && (all[at]==',' || all[at]==' ' || all[at]==';')) ++at;
            if (at>=all.size()) break;
            std::size_t end=at;
            while (end<all.size() && all[end]!=',' && all[end]!=' ' && all[end]!=';') ++end;
            const int spot=std::atoi(all.substr(at,end-at).c_str());
            at=end;
            if (spot<=0 || !presentSpots.count(spot)) continue;
            bool foundEntry=false;
            for (auto& e:assigned) if (e.spot==spot) { foundEntry=true; if (!memoEnv.empty()) e.memo=memoEnv; }
            if (!foundEntry) assigned.push_back({spot,memoEnv,"Debug",false});
            if (vm->trace) vm->trace("rabbit debug force "+std::to_string(spot));
        }
    }

    } else {
        const Value* arr=prop(*vm,progress,"@rsRabbitAssignments");
        if (arr && arr->kind==Kind::array) for (auto& e:arr->items) {
            const Value* id=e.field("SpotID");
            const int spot=id && id->kind!=Kind::unknown ? int(integer(*id)) : 0;
            if (spot<=0 || !presentSpots.count(spot)) continue;
            Entry en;
            en.spot=spot;
            if (const Value* memo=e.field("MemoID")) en.memo=memo->s;
            if (const Value* rule=e.field("RuleName")) en.ruleName=rule->s;
            if (const Value* found=e.field("bFound")) en.found=truth(*found);
            assigned.push_back(std::move(en));
        }
        if (vm->trace) vm->trace("rabbits restored from snapshot "+std::to_string(assigned.size()));
    }

    // Enable the assigned rabbits (0x144E16B50 step 4): only entries with bFound == 0 are
    // switched on and shown; the first one becomes ActiveRabbitObject/Spot. On a loss only
    // objects with bCanInteractWhenLose (RabbitToilet, point 24) may be used.
    std::int64_t order=0, activeOrder=std::numeric_limits<std::int64_t>::max();
    Instance* active=nullptr;
    std::int64_t activeSpot=0;
    bool anyFound=false;
    for (auto& e:assigned) {
        Instance* r=findRabbit(e.spot);
        if (!r) continue;
        const std::string required=nameProp(*vm,r,"RequiredKeyItemID");
        if (!required.empty() && required!="None" && !hasKey(*vm,required)) {
            if (vm->trace) vm->trace("rabbit "+std::to_string(e.spot)+" requires key "+required);
            continue;
        }
        if (!win && !flag(*vm,r,"bCanInteractWhenLose",false)) {
            if (vm->trace) vm->trace("rabbit "+std::to_string(e.spot)+" skipped: cannot interact when lose");
            continue;
        }
        r->values["@rabbitAssigned"]=makeBool(true);
        r->values["@rabbitOrder"]=makeInt(order++);
        set(r,"@rabbitMemo",makeString(e.memo));
        set(r,"@rabbitRuleName",nameValue(e.ruleName));
        set(r,"@rabbitFound",makeBool(e.found));
        if (e.found) { anyFound=true; continue; }
        hide(r,false);
        r->values["@enabled"]=makeBool(true);
        r->values["@pointActive"]=makeBool(true);
        if (vm->trace) vm->trace("rabbit "+std::to_string(e.spot)+" appears");
        const std::int64_t ord=intProp(*vm,r,"@rabbitOrder",0);
        if (!active || ord<activeOrder) { active=r; activeOrder=ord; activeSpot=e.spot; }
    }
    set(s,"ActiveRabbitObject",makeObject(active));
    set(s,"ActiveRabbitSpot",makeInt(activeSpot));
    set(s,"bRabbitFoundInSearch",makeBool(anyFound));
    if (vm->trace) vm->trace("rabbits assigned "+std::to_string(assigned.size())+(assigned.empty() ? std::string() : ""));
}
}

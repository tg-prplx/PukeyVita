// The scoreboard over the counter (BP_Board, BCS_Board) and the script commands that move it or put
// numbers on it for a moment (R083). Executes from the x64 binary:
//   ShowBoard 0x144D74790 / HideBoard 0x144D72F90 -> events ChobiShowBoard / ChobiHideBoard(Speed);
//   BoardFaceToCamera 0x144D72B40 / BoardEndFaceToCamera 0x144D72B10 -> the event of that name;
//   TiltBoard 0x144D74C60 -> BCS_Board.PlayTilt 0x144E428B0 / ResetTilt 0x144E42F40;
//   PrepareBoardDrinkPreview 0x144E1B770, ShowBoardDrinkPreview 0x144E17740,
//   EndBoardDrinkPreview 0x144E189A0, ShowBoardPlayerAlcoholMaxPreview 0x144D717A0.
// The Blueprint of the board does the moves itself with its timelines; drawActors reads the places of
// its components (maingame_draw.cpp).
#include "core/maingame.hpp"
#include "core/audio.hpp"
#include "core/umg.hpp"
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace pv::game {
using namespace pv::vm;
using pv::io::Kind;
using pv::io::Value;

namespace {
constexpr double kPi=3.14159265358979323846;
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }
void invoke(Machine& m,Instance* self,const std::string& key,std::vector<Value> values) {
    auto it=m.natives.find(key);
    if (it==m.natives.end()) return;
    std::vector<Value*> refs;
    for (auto& v:values) refs.push_back(&v);
    Value result;
    const std::string name=key.substr(key.find('.')+1);
    Call c{m,self,refs,result,name,&key};
    it->second(c);
}
double part(const Value* v,const char* n) {
    const Value* f=v ? v->field(n) : nullptr;
    return f && f->kind!=Kind::unknown ? number(*f) : 0;
}
Value rotator(double pitch,double yaw,double roll) {
    Value v;
    v.kind=Kind::structure;
    v.type="Rotator";
    const char* names[]={"Pitch","Yaw","Roll"};
    const double angles[]={pitch,yaw,roll};
    for (int k=0;k<3;++k) { Value a=makeFloat(angles[k]); a.name=names[k]; v.items.push_back(std::move(a)); }
    return v;
}
}

pv::vm::Instance* MainGame::scoreboard() {
    if (!vm) return nullptr;
    const Value* v=vm->get(vm->wrap(std::string("BCS_MainGameSubsystem")),"Board");
    if (Instance* b=v ? vm->instance(*v) : nullptr;b && !b->destroyed) return b;
    for (Instance* a:actors) if (a && !a->destroyed && a->cls=="BP_Board_C") return a;
    return nullptr;
}
// The status component of a drinker of the main game ("Player" or "Bartender").
pv::vm::Instance* MainGame::drinkerStatus(const char* who) {
    Instance* game=vm->wrap(std::string("BCS_MainGameSubsystem"));
    Instance* d=game ? vm->instance(*vm->get(game,who)) : nullptr;
    return d ? vm->instance(*vm->get(d,"DrinkerStatus")) : nullptr;
}
void MainGame::setDrinkerAlcohol(const char* who,std::int64_t value,bool animated) {
    if (Instance* s=drinkerStatus(who))
        invoke(*vm,s,"BCS_DrinkerStatusComponent.SetCurrentAlcohol",{makeInt(value),makeBool(animated)});
}
// Prepare: the numbers of the last match are put away and the board starts from nothing.
bool MainGame::preparePreview() {
    if (boardPreview.on) return true;
    Instance* player=drinkerStatus("Player");
    Instance* fam=drinkerStatus("Bartender");
    Instance* game=vm->wrap(std::string("BCS_MainGameSubsystem"));
    if (!player || !fam || !game) return false;
    // 0x144E1B784: only in the search and not in an event scene of it.
    if (!fxInSearch() || truth(*vm->get(vm->wrap(std::string("BCS_SearchModeSubsystem")),"bIsEventScene"))) return false;
    auto n=[&](Instance* i,const char* key) { const Value* v=vm->get(i,key); return v && v->kind!=Kind::unknown ? integer(*v) : 0; };
    boardPreview=BoardPreview{};
    boardPreview.on=true;
    boardPreview.player=n(player,"AlcoholCurrent");
    boardPreview.fam=n(fam,"AlcoholCurrent");
    boardPreview.gauge=n(game,"FamRuleGauge");
    boardPreview.extra=n(game,"@famRuleGaugeExtra");
    setDrinkerAlcohol("Player",0,false);
    setDrinkerAlcohol("Bartender",0,false);
    return true;
}
void MainGame::attachScoreboard() {
    Machine& m=*vm;
    auto trace=[this](const std::string& s) { if (vm->trace) vm->trace(s); };
    auto numOf=[this](int object,const char* n) { const Value* v=vm->objects.property(object,n); return v && v->kind!=Kind::unknown ? number(*v) : 0.0; };
    auto call=[this,trace](const char* event,std::vector<Value> args) {
        Instance* b=scoreboard();
        const bool done=b && vm->event(b,event,std::move(args));
        trace(std::string("board ")+event+(done ? "" : " (no board)"));
        return done;
    };
    chobiCommands["BCS_ChobiCommand_ShowBoard"]=[=](int object) {
        boardHidden=false;
        call("ChobiShowBoard",{makeFloat(numOf(object,"Speed"))});
    };
    chobiCommands["BCS_ChobiCommand_HideBoard"]=[=](int object) {
        boardHidden=true;
        call("ChobiHideBoard",{makeFloat(numOf(object,"Speed"))});
    };
    chobiCommands["BCS_ChobiCommand_BoardFaceToCamera"]=[=](int) { call("Start Face To Camera",{}); };
    chobiCommands["BCS_ChobiCommand_BoardEndFaceToCamera"]=[=](int) { call("End Face To Camera",{}); };

    // PlayTilt: TiltPivot turns by TiltRotation in TiltDuration, a little too far on the way
    // (TiltOvershoot) and with TiltSound; ResetTilt puts it back at once.
    auto tilt=[this](bool on) {
        Instance* b=scoreboard();
        Instance* pivot=b ? vm->instance(*vm->get(b,"TiltPivot")) : nullptr;
        if (vm->trace) vm->trace(std::string("board tilt ")+(on ? "on" : "off")+(pivot ? "" : " (no pivot)"));
        if (!pivot || on==boardTilt.on) return;
        if (on) {
            const Value* r=vm->get(pivot,"RelativeRotation");
            boardTilt=BoardTilt{};
            boardTilt.on=boardTilt.moving=true;
            const char* names[]={"Pitch","Yaw","Roll"};
            for (int k=0;k<3;++k) boardTilt.base[k]=part(r,names[k]);
            if (const Value* sound=vm->get(b,"TiltSound")) pv::audio::uiSound(*vm,sound);
        } else {
            boardTilt.on=boardTilt.moving=false;
            invoke(*vm,pivot,"SceneComponent.K2_SetRelativeRotation",{rotator(boardTilt.base[0],boardTilt.base[1],boardTilt.base[2])});
        }
    };
    chobiCommands["BCS_ChobiCommand_TiltBoard"]=[=](int object) {
        const Value* reset=vm->objects.property(object,"Reset");
        tilt(!(reset && truth(*reset)));
    };
    m.natives["BCS_Board.PlayTilt"]=[tilt](Call&) { tilt(true); };
    m.natives["BCS_Board.ResetTilt"]=[tilt](Call&) { tilt(false); };
    m.natives["BCS_Board.SloshLiquids"]=[this](Call& c) { sloshLiquids(c.args.empty() ? 1 : number(arg(c,0))); };
    // The native parents of the board's own events: BP_Board does the work after them.
    m.natives["BCS_Board.Rotate"]=m.natives["BCS_Board.UpdateFamSkillDisplay"]=[](Call&) {};
    // IsEyeShown (0x144E418D0): the visibility of the eye, false while its hide timer runs. The eyes
    // over the board count the rule gauge of Fam: a wrong "shown" kept them dark for ever.
    m.natives["BCS_Board.IsEyeShown"]=[this](Call& c) {
        Instance* eye=vm->instance(arg(c,0));
        const Value* v=eye ? vm->get(eye,"bVisible") : nullptr;
        c.result=makeBool(eye && (!v || v->kind==Kind::unknown || truth(*v)));
    };

    chobiCommands["BCS_ChobiCommand_PrepareBoardDrinkPreview"]=[=](int) {
        trace(preparePreview() ? "board preview prepared" : "board preview not possible");
    };
    // A drink for both at the bar: one point each and one more for the rule gauge.
    chobiCommands["BCS_ChobiCommand_ShowBoardDrinkPreview"]=[=](int) {
        if (boardPreview.shown || !preparePreview()) return;
        boardPreview.shown=true;
        setDrinkerAlcohol("Player",1,true);
        setDrinkerAlcohol("Bartender",1,true);
        invoke(*vm,vm->wrap(std::string("BCS_MainGameSubsystem")),"BCS_MainGameSubsystem.AddFamRuleGauge",{makeInt(1)});
        trace("board preview of the drink");
    };
    chobiCommands["BCS_ChobiCommand_EndBoardDrinkPreview"]=[=](int) {
        if (!boardPreview.on) return;
        const BoardPreview was=boardPreview;
        boardPreview=BoardPreview{};
        playerCount=PlayerCount{};
        setDrinkerAlcohol("Player",was.player,false);
        setDrinkerAlcohol("Bartender",was.fam,false);
        if (was.shown) if (Instance* game=vm->wrap(std::string("BCS_MainGameSubsystem"))) {
            set(game,"@famRuleGaugeExtra",makeInt(was.extra));
            set(game,"FamRuleGauge",makeInt(was.gauge));
            Value now=makeInt(was.gauge), most=makeInt(0);
            const std::string key="BCS_MainGameSubsystem.GetFamRuleGaugeMax";
            if (auto it=vm->natives.find(key);it!=vm->natives.end()) {
                std::vector<Value*> none;
                Call c{*vm,game,none,most,"GetFamRuleGaugeMax",&key};
                it->second(c);
            }
            const Value d=*vm->get(game,"OnChangedFamRuleGauge");
            vm->broadcast(d,{&now,&most});
        }
        trace("board preview ends");
    };
    // The glass of the player fills up to the limit in Duration, StepSound at the steps but not more
    // often than MaxStepSounds.
    chobiCommands["BCS_ChobiCommand_ShowBoardPlayerAlcoholMaxPreview"]=[=](int object) {
        if (!preparePreview()) return;
        Instance* s=drinkerStatus("Player");
        const std::int64_t from=integer(*vm->get(s,"AlcoholCurrent")), to=integer(*vm->get(s,"AlcoholMax"));
        if (from>=to) return;
        playerCount=PlayerCount{};
        playerCount.length=numOf(object,"Duration");
        playerCount.from=playerCount.shown=from;
        playerCount.to=to;
        playerCount.maxSounds=int(numOf(object,"MaxStepSounds"));
        if (const Value* step=vm->objects.property(object,"StepSound")) {
            const Value* path=step->field("Path");
            const int sound=vm->resolve(path ? *path : *step);
            if (sound>=0) { playerCount.sound.kind=Kind::object; playerCount.sound.object=sound; }
        }
        if (playerCount.length<=0) { setDrinkerAlcohol("Player",to,true); return; }
        playerCount.active=true;
        chobi->commandWait=playerCount.length;
        trace("board preview of the limit "+std::to_string(from)+" -> "+std::to_string(to));
    };
}
void MainGame::tickScoreboard(double dt) {
    // HandleFamRuleGaugeChanged (0x144CCC480) raises the event of the board at every change of the gauge
    // and once at the start (0x144E40610): BP_Board lights an eye of the skull for each point.
    if (Instance* b=scoreboard()) {
        Instance* game=vm->wrap(std::string("BCS_MainGameSubsystem"));
        const Value* v=game ? vm->get(game,"FamRuleGauge") : nullptr;
        const std::int64_t gauge=v && v->kind!=Kind::unknown ? integer(*v) : 0;
        if (b!=eyesBoard || gauge!=eyesGauge) {
            eyesBoard=b; eyesGauge=gauge;
            Value most=makeInt(0);
            const std::string key="BCS_MainGameSubsystem.GetFamRuleGaugeMax";
            if (auto it=vm->natives.find(key);it!=vm->natives.end()) {
                std::vector<Value*> none;
                Call c{*vm,game,none,most,"GetFamRuleGaugeMax",&key};
                it->second(c);
            }
            if (vm->trace) vm->trace("board eyes "+std::to_string(gauge));
            vm->event(b,"OnFamRuleGaugeChanged",{makeInt(gauge),most});
        }
    }
    if (boardTilt.moving) {
        Instance* b=scoreboard();
        Instance* pivot=b ? vm->instance(*vm->get(b,"TiltPivot")) : nullptr;
        if (!pivot) { boardTilt.moving=false; return; }
        boardTilt.time+=dt;
        auto value=[&](const char* n) { const Value* v=vm->get(b,n); return v && v->kind!=Kind::unknown ? number(*v) : 0.0; };
        const double length=value("TiltDuration");
        const double t=length>0 ? std::min(1.0,boardTilt.time/length) : 1;
        // 0x144E44C24: 1-(1-t)^3 and a swing that is gone at the end.
        const double at=t>=1 ? 1 : 1-(1-t)*(1-t)*(1-t)+std::sin(kPi*t)*std::max(0.0,value("TiltOvershoot"))*t;
        const Value* turn=vm->get(b,"TiltRotation");
        invoke(*vm,pivot,"SceneComponent.K2_SetRelativeRotation",{rotator(boardTilt.base[0]+at*part(turn,"Pitch"),
            boardTilt.base[1]+at*part(turn,"Yaw"),boardTilt.base[2]+at*part(turn,"Roll"))});
        if (t>=1) boardTilt.moving=false;
    }
    if (playerCount.active) {
        playerCount.time+=dt;
        const double at=std::min(1.0,playerCount.time/playerCount.length);
        const std::int64_t steps=playerCount.to-playerCount.from;
        const std::int64_t value=playerCount.from+std::int64_t(double(steps)*at);
        if (value!=playerCount.shown) {
            playerCount.shown=value;
            setDrinkerAlcohol("Player",value,true);
            const int due=int(std::ceil(double(value-playerCount.from)/double(steps)*std::min<double>(playerCount.maxSounds,double(steps))));
            if (due>playerCount.sounds) {
                playerCount.sounds=due;
                if (playerCount.sound.object>=0) pv::audio::uiSound(*vm,&playerCount.sound);
            }
        }
        if (at>=1) playerCount.active=false;
    }
}
}

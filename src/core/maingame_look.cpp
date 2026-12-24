// The look of game levels 2, 3 and 4 (R083): BCS_LevelLookSubsystem and its post process material
// M_PP_LevelLook. x64: Refresh 0x144E01CE0 (the level is the one of the presentation override or
// GetFamTableGameLevel; the main game and the search only; off with the option "special screen
// effects"), SetPresentationLevelOverride 0x144E02510, fades FadeInDuration / FadeOutDuration.
// The colour tables T_LevelLook_LUT_L* (64^3) were measured: every one of them is a straight line in
// each channel, so the look is two blended quads instead of a table. The table of Fam at level 4 is
// grey. What is not reproduced: the mosaic of level 4, the marble edges, the film grain (DECISIONS 150).
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>

namespace pv::game {
using pv::vm::Instance;
using pv::vm::Call;
using pv::vm::integer;
using pv::vm::makeBool;
using pv::vm::truth;
using pv::io::Value;

namespace {
struct Table {
    double slope[3], drop[3];           // out = slope * c - drop, the picture without Fam
    double fam[3], famGrey;             // the slope of Fam before the picture is changed as above
    double searchMix;                   // LutMix of the material of the search
    double smoke[3], searchSmoke[3];    // intensity * tint of the drifting smoke
    double screen[3];                   // ScreenPink * its alpha
};
// L2: contrast 1.32 round the middle grey, 15 % of a pink saturated copy (SatCopy).
// L3: contrast 1.19 and darker; Fam is darkened more. L4: brighter shadows, a grey Fam.
const Table kTables[3] = {
    {{1.347,1.226,1.267}, {0.142,0.170,0.169}, {1,1,1}, 0, 0.6, {0.392,0.022,0.093}, {0.392,0.022,0.093}, {0,0,0}},
    {{1.19,1.19,1.19}, {0.165,0.165,0.165}, {0.777,0.798,0.872}, 0, 0.6, {0,0,0}, {0.339,0.041,0.225}, {0.303,0.045,0.103}},
    {{1.25,1.23,1.23}, {0,0,0}, {0.90,0.90,0.90}, 1, 1, {0,0,0}, {0.620,0.099,0.536}, {0,0,0}},
};
} // namespace

int MainGame::levelLookOf(std::int64_t level) {
    auto known=lookOfLevel.find(level);
    if (known!=lookOfLevel.end()) return known->second;
    int found=0;
    const std::string rulePkg="/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule";
    vm->require(rulePkg);
    const int rule=vm->objects.find(rulePkg,"DA_MainGameRule");
    const Value* levels=rule>=0 ? vm->objects.property(rule,"GameLevelDatas") : nullptr;
    if (levels && level>=1 && level<=std::int64_t(levels->items.size())) {
        const Value v=levels->items[std::size_t(level-1)];
        Instance* data=vm->instance(v);
        const int object=data ? data->object : v.object;
        if (const Value* path=object>=0 ? vm->objects.property(object,"LevelLook") : nullptr) {
            const auto at=path->s.rfind("DA_LevelLook_L");
            if (at!=std::string::npos && at+14<path->s.size()) found=path->s[at+14]-'0';
        }
    }
    if (found<2 || found>4) found=0;
    return lookOfLevel[level]=found;
}
void MainGame::tickLook(double dt) {
    int want=0;
    const bool search=fxInSearch();
    bool main=false;
    if (!search) if (Instance* s=vm->wrap(std::string("BCS_MainGameSubsystem")))
        if (const Value* v=vm->get(s,"bIsGamePhase")) main=truth(*v);
    if (search || main) {
        want=levelLookOf(look.level>0 ? look.level : famTableLevel());
        if (const char* e=std::getenv("PV_LOOK")) want=levelLookOf(std::atoi(e));     // diagnostics only
        auto option=vm->natives.find("BCS_GameUserSettings.IsSpecialScreenEffectEnabled");
        if (want && option!=vm->natives.end()) {
            std::vector<Value*> none;
            Value on=makeBool(true);
            const std::string key=option->first;
            Call ask{*vm,nullptr,none,on,"IsSpecialScreenEffectEnabled",&key};
            option->second(ask);
            if (!truth(on)) want=0;
        }
    }
    if (want && (want!=look.kind || search!=look.search)) {
        if (want!=look.kind) look.fade=0;
        look.kind=want; look.search=search;
        if (vm->trace) vm->trace("level look L"+std::to_string(want)+(search ? " of the search" : ""));
    }
    const double before=look.fade;
    if (want) look.fade=std::min(1.0,look.fade+dt/2.0);         // FadeInDuration 2, FadeOutDuration 0.5
    else look.fade=std::max(0.0,look.fade-dt/0.5);
    if (!want && look.fade<=0) look.kind=0;
    look.time+=dt;
    if (look.fade!=before) bookChanged=true;
}
LookGrade MainGame::lookGrade() const {
    LookGrade g;
    if (look.kind<2 || look.kind>4 || look.fade<=0.001) return g;
    const Table& t=kTables[look.kind-2];
    const double m=look.fade*(look.search ? t.searchMix : 1.0);
    g.on=true;
    g.kind=look.kind;
    g.time=look.time;
    for (int k=0;k<3;++k) {
        const double slope=1+m*(t.slope[k]-1);
        g.gain[k]=slope-1;
        g.drop[k]=m*t.drop[k]/slope;
        g.fam[k]=(1+m*(t.fam[k]*(look.kind==2 ? t.slope[k] : 1)-1))/slope;
        g.smoke[k]=look.fade*(look.search ? t.searchSmoke[k] : t.smoke[k]);
        g.screen[k]=look.search ? 0 : look.fade*t.screen[k];
    }
    g.famGrey=m*t.famGrey;
    if (look.kind==3) {
        g.tintScale=1+look.fade*(0.1-1);                    // SrsTintScale
        if (!look.search) g.darkAdd=0.55;                   // ScreenDarkAdd, of the main game
    }
    return g;
}
} // namespace pv::game
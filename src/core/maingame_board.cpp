// Native match logic of the Bacchus module reproduced from the x64 code (R023, docs/LOG.md):
// the drink deck of BCS_MainGameSubsystem, coins of BCS_PlayerProgressSubsystem, glasses
// (BCS_Glass, BCS_GlassPlacementHandler) and drinking (BCS_DrinkerStatusComponent). Values the
// native code keeps in C++ members live as variables of the runtime objects, under their
// UPROPERTY names where they have one. Assumptions are marked; see DECISIONS 47.
#include "core/maingame.hpp"
#include <cstdio>
#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::io::Kind;
namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
Value& out(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }
Value list(std::vector<Value> items) { Value v; v.kind=Kind::array; for (auto& e:items) e.name.clear(); v.items=std::move(items); return v; }
const char* const ruleFor="/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule";
}

void MainGame::setupMatch() {
    Machine& m=*vm;
    Instance* sub=m.wrap(std::string("BCS_MainGameSubsystem"));
    Instance* asc=directorAsc();
    Instance* director=m.wrap(std::string("BCS_MainGameDirector"));
    set(director,"AbilitySystem",makeObject(asc));
    set(sub,"MainGameDirector",makeObject(director));
    if (m.require(ruleFor)) set(sub,"MainGameRule",makeObject(m.wrap(m.objects.find(ruleFor,"DA_MainGameRule"))));
    // The level actors register themselves with the subsystem in the original (BeginPlay of the
    // native classes); here by their native class.
    for (Instance* a:actors) {
        const char* slot=m.isA(a,"BCS_Drinker_Player") ? "Player" : m.isA(a,"BCS_Drinker_Bartender") ? "Bartender" :
                         m.isA(a,"BCS_Board") ? "Board" : m.isA(a,"BCS_GlassPlacementHandler") ? "GlassPlacementHandler" :
                         m.isA(a,"BCS_DrinkPlacementHandler") ? "DrinkPlacementHandler" : nullptr;
        if (!slot) continue;
        set(sub,slot,makeObject(a));
        if (m.trace) m.trace(std::string("main game: ")+slot+" = "+a->cls);
    }
}

void MainGame::attachBoard() {
    Machine& m=*vm;
    auto sub=[this] { return vm->wrap(std::string("BCS_MainGameSubsystem")); };
    auto progress=[this] { return vm->wrap(std::string("BCS_PlayerProgressSubsystem")); };
    auto get=[this](Instance* i,const char* n)->Value& { static Value none; none=Value{}; Value* v=i ? vm->get(i,n) : nullptr; return v ? *v : none; };
    auto num=[get](Instance* i,const char* n) { return integer(get(i,n)); };
    auto ref=[this,get](Instance* i,const char* n) { return vm->instance(get(i,n)); };
    auto rule=[this] { vm->require(ruleFor); return vm->wrap(vm->objects.find(ruleFor,"DA_MainGameRule")); };
    auto statusOf=[ref](Instance* drinker) { return ref(drinker,"DrinkerStatus"); };
    auto handler=[sub,ref] { return ref(sub(),"GlassPlacementHandler"); };

    // ---- Progress: coins (BCS_PlayerProgressSubsystem) ----------------------------------------
    // A new game starts with InitialCoins of the rule: not in DA_MainGameRule, so the default of
    // the C++ constructor (x64 0x144DE8105: +0xBC = 100, MaxCoins +0xC4 = 999).
    auto coins=[this,progress,get]()->Value& {
        Instance* p=progress();
        if (!p->values.count("@coins")) { p->values["@coins"]=makeBool(true); set(p,"CurrentCoins",makeInt(100)); }
        return get(p,"CurrentCoins");
    };
    m.natives["BCS_PlayerProgressSubsystem.GetCoin"]=[coins](Call& call) { call.result=makeInt(integer(coins())); };
    m.natives["BCS_PlayerProgressSubsystem.AddCoin"]=[this,coins,progress](Call& call) {
        const std::int64_t before=integer(coins());
        const std::int64_t now=std::max<std::int64_t>(0,std::min<std::int64_t>(999,before+integer(arg(call,0))));
        set(progress(),"CurrentCoins",makeInt(now));
        if (vm->trace) vm->trace("coins "+std::to_string(before)+" -> "+std::to_string(now));
        // OnCoinChanged(OldCoin, NewCoin), silent when nothing changed (x64 0x144E12820). WB_Coin
        // counts from the first to the second: with one value it always ran down to 0 (R082).
        if (now==before) return;
        auto it=progress()->values.find("OnCoinChanged");
        if (it!=progress()->values.end()) { Value a=makeInt(before), b=makeInt(now); const Value d=it->second; vm->broadcast(d,{&a,&b}); }
    };
    // UnlockedDrinks of a new game: InitialUnlockedDrinks of the rule (0010, 0020).
    m.natives["BCS_PlayerProgressSubsystem.GetUnlockedDrinks"]=[this,rule,progress](Call& call) {
        Instance* p=progress();
        if (!p->values.count("@drinks")) {
            p->values["@drinks"]=makeBool(true);
            std::vector<Value> items;
            if (const Value* init=vm->get(rule(),"InitialUnlockedDrinks")) for (auto& d:init->items) if (Instance* i=vm->instance(d)) items.push_back(makeObject(i));
            set(p,"UnlockedDrinks",list(items));
        }
        call.result=*vm->get(p,"UnlockedDrinks");
        call.result.name.clear();
    };
    // ---- Player level and LP (R025) ----------------------------------------------------------------
    // Row of DT_PlayerLevelStatus (PlayerLevelDataTable of the rule, BCS_PlayerLevelTableRow) for
    // a player level; the rows are named 1, 2, 3... in table order (measured), level n = row n.
    auto levelRow=[this,rule,get](std::int64_t level)->const Value* {
        Instance* table=vm->instance(get(rule(),"PlayerLevelDataTable"));
        const Value* rows=table ? vm->get(table,"@Rows") : nullptr;
        if (!rows || rows->items.empty()) return nullptr;
        const std::int64_t k=std::max<std::int64_t>(0,std::min<std::int64_t>(level-1,std::int64_t(rows->items.size())-1));
        return &rows->items[std::size_t(k)];
    };
    // A new game: ResetProgressForNewGame (x64 0x144E10760) applies the level row (0x144E05EC0):
    // CurrentAlcoholMax = min(AlcoholMax, MaxAlcoholMax of the rule), CurrentMaxLP = CurrentLP =
    // LP, InitialActiveTrickCount = min(TrickCount, 5), BaseHandLimit = max(0, HandLimit). The
    // player level of a new save is 1 (constructor 0x144D119B4). Applied here once, on first use.
    // Applies a level row (0x144E05EC0): AlcoholMax limited by MaxAlcoholMax, LP to CurrentLP and
    // CurrentMaxLP, TrickCount 0..5, HandLimit >= 0, SoulCapacity, SoulVariety.
    auto applyRow=[this,levelRow,rule,num](Instance* p,std::int64_t level) {
        const Value* row=levelRow(level);
        auto field=[row](const char* n,std::int64_t def) { const Value* v=row ? row->field(n) : nullptr; return v ? integer(*v) : def; };
        const Value* maxAlcohol=vm->get(rule(),"MaxAlcoholMax");
        const std::int64_t cap=maxAlcohol && maxAlcohol->kind!=Kind::unknown ? integer(*maxAlcohol) : 99;
        set(p,"CurrentAlcoholMax",makeInt(std::max<std::int64_t>(0,std::min(field("AlcoholMax",num(rule(),"InitialAlcoholMax")),cap))));
        std::int64_t lives=field("LP",0);
        if (const char* e=std::getenv("PV_LP")) lives=std::max(0,std::atoi(e));     // diagnostics only
        set(p,"CurrentLP",makeInt(lives));
        set(p,"CurrentMaxLP",makeInt(lives));
        set(p,"InitialActiveTrickCount",makeInt(std::max<std::int64_t>(0,std::min<std::int64_t>(field("TrickCount",0),5))));
        set(p,"BaseHandLimit",makeInt(std::max<std::int64_t>(0,field("HandLimit",5))));
        set(p,"CurrentSoulCapacity",makeInt(field("SoulCapacity",0)));
        set(p,"CurrentSoulVariety",makeInt(field("SoulVariety",0)));
        if (vm->trace) vm->trace("level "+std::to_string(level)+(row ? " row "+vm->objects.format(*row,1).substr(0,200) : std::string(" (no level table)")));
    };
    auto newGame=[this,progress,applyRow](const char* which)->Value& {
        Instance* p=progress();
        if (!p->values.count("@levelApplied")) {
            p->values["@levelApplied"]=makeBool(true);
            set(p,"CurrentPlayerLevel",makeInt(1));
            if (vm->trace) vm->trace("new game (first use of the progress)");
            applyRow(p,1);
        }
        Value* v=vm->get(p,which);
        return *v;
    };
    auto lp=newGame;
    // GetAlcoholMax (x64 0x144E07EF0): CurrentAlcoholMax + PersistentAlcoholMaxBonus + the soul
    // bonuses (ActiveRoundTotals + CachedPassiveTotals of BCS_SoulSubsystem, maingame_soul.cpp),
    // limited to 0..MaxAlcoholMax.
    auto effectiveAlcoholMax=[this,newGame,progress,rule,num]() {
        const std::int64_t base=integer(newGame("CurrentAlcoholMax"))+num(progress(),"PersistentAlcoholMaxBonus")+soulAlcoholMaxBonus();
        const Value* maxAlcohol=vm->get(rule(),"MaxAlcoholMax");
        const std::int64_t cap=maxAlcohol && maxAlcohol->kind!=Kind::unknown ? integer(*maxAlcohol) : 99;
        return std::max<std::int64_t>(0,std::min(base,std::max<std::int64_t>(0,cap)));
    };
    m.natives["BCS_PlayerProgressSubsystem.GetAlcoholMax"]=[effectiveAlcoholMax](Call& call) { call.result=makeInt(effectiveAlcoholMax()); };
    m.natives["BCS_PlayerProgressSubsystem.GetBaseAlcoholMax"]=[newGame,progress,num](Call& call) {
        call.result=makeInt(integer(newGame("CurrentAlcoholMax"))+num(progress(),"PersistentAlcoholMaxBonus"));
    };
    m.natives["BCS_PlayerProgressSubsystem.GetLP"]=[lp](Call& call) { call.result=makeInt(integer(lp("CurrentLP"))); };
    m.natives["BCS_PlayerProgressSubsystem.GetMaxLP"]=[lp](Call& call) { call.result=makeInt(integer(lp("CurrentMaxLP"))); };
    // Growth screen after a game over (WB_GameOver, R025/R033). Getters read the fields directly
    // (thunks: GetPlayerLevel +0x24C, GetRunAlcoholConsumed +0x258, GetRawTotalXP +0x250);
    // GetMaxPlayerLevel (0x144E0B6E0) = rows of the level table (20 without one), at least 1,
    // limited by MaxPlayerLevelOverride when >= 1.
    //
    // Difficulty (0x144E0AB40): 1 on the last game level (GameLevelDatas of the rule > 1 and
    // CurrentGameLevel equal to it), else the Difficulty of the progress (hidden byte +0x254, 0
    // Normal / 1 Hard in a new game). It may be a numeric field/enum or the @Difficulty stored by
    // the StartNewGameWithDifficulty fallback; an enum name like EBCS_Difficulty::Hard is Hard.
    auto parseDifficulty=[](const Value& v)->std::int64_t {
        if (v.kind==Kind::unknown) return 0;
        if (v.kind==Kind::str || v.kind==Kind::name || v.kind==Kind::text || v.kind==Kind::enumeration) {
            if (!v.s.empty()) {
                if (v.s.find("Hard")!=std::string::npos) return 1;
                if (v.s.find("Normal")!=std::string::npos) return 0;
                char* end=nullptr;
                const long n=std::strtol(v.s.c_str(),&end,10);
                if (end!=v.s.c_str() && *end=='\0') return n==1 ? 1 : 0;
                return 0;
            }
        }
        return integer(v)==1 ? 1 : 0;
    };
    auto difficultyValue=[this,rule,progress,get,num,parseDifficulty]() -> std::int64_t {
        const Value& levels=get(rule(),"GameLevelDatas");
        const std::int64_t n=std::int64_t(levels.items.size());
        if (n>1 && num(progress(),"CurrentGameLevel")==n) return 1;
        auto it=progress()->values.find("Difficulty");
        if (it!=progress()->values.end() && it->second.kind!=Kind::unknown) return parseDifficulty(it->second);
        it=progress()->values.find("@Difficulty");
        return it!=progress()->values.end() ? parseDifficulty(it->second) : 0;
    };
    // XPMultiplier (0x144E07F70): HardModifiers.XPMultiplier of the rule on Hard (the default
    // modifiers are 1.0); a missing, non-numeric, non-finite or negative multiplier is 1.0.
    auto isNumeric=[](const Value* v) {
        if (!v) return false;
        switch (v->kind) {
        case Kind::int8: case Kind::byte: case Kind::int16: case Kind::uint16:
        case Kind::int32: case Kind::uint32: case Kind::int64: case Kind::uint64:
        case Kind::float32: case Kind::float64: return true;
        default: return false;
        }
    };
    auto xpMultiplier=[this,rule,get,difficultyValue,isNumeric]() -> double {
        if (difficultyValue()!=1) return 1.0;
        const Value& mods=get(rule(),"HardModifiers");
        if (mods.kind!=Kind::structure) return 1.0;
        const Value* m=mods.field("XPMultiplier");
        if (!isNumeric(m)) return 1.0;
        const double x=number(*m);
        return std::isfinite(x) && x>=0 ? x : 1.0;
    };
    // GetEffectiveTotalXP / GetTotalXP (0x144E0ADE0): floor(max(0, CurrentTotalXP) * XPMultiplier),
    // clamped to 0..INT32_MAX. GetRawTotalXP (+0x250) returns CurrentTotalXP as is.
    auto effectiveXP=[this,progress,num,xpMultiplier]() -> std::int64_t {
        const std::int64_t raw=std::max<std::int64_t>(0,num(progress(),"CurrentTotalXP"));
        const double v=std::max(0.0,std::min(2147483647.0,std::floor(double(raw)*xpMultiplier())));
        return std::int64_t(v);
    };
    // GetLevelRow (0x144E0B1A0): the DataTable row named by the decimal level ("1", "2"...);
    // rows of @Rows carry the row name in Value::name (objects.cpp). Without row names (a table
    // built in memory) level n is item n-1; outside the rows or without a matching name: null.
    auto strictRow=[this,rule,get](std::int64_t level)->const Value* {
        Instance* table=vm->instance(get(rule(),"PlayerLevelDataTable"));
        const Value* rows=table ? vm->get(table,"@Rows") : nullptr;
        if (!rows || rows->items.empty()) return nullptr;
        bool named=false;
        for (auto& row:rows->items) if (!row.name.empty()) { named=true; break; }
        if (named) {
            const std::string want=std::to_string(level);
            for (auto& row:rows->items) if (row.name==want) return &row;
            return nullptr;
        }
        if (level<1 || level>std::int64_t(rows->items.size())) return nullptr;
        return &rows->items[std::size_t(level-1)];
    };
    auto maxPlayerLevel=[this,rule,get]() -> std::int64_t {
        Instance* table=vm->instance(get(rule(),"PlayerLevelDataTable"));
        const Value* rows=table ? vm->get(table,"@Rows") : nullptr;
        std::int64_t n=std::max<std::int64_t>(1,rows ? std::int64_t(rows->items.size()) : 20);
        const Value& o=get(rule(),"MaxPlayerLevelOverride");
        if (o.kind!=Kind::unknown && integer(o)>=1) n=std::min(n,integer(o));
        return n;
    };
    // Player level for an amount of effective XP and difficulty (0x144E08020): XPToThisLevel
    // (XPToThisLevelHard when >= 0 on Hard) of rows 1..GetMaxPlayerLevel summed, the level before
    // the row the XP does not reach; 1 without a level table; a missing row returns maxLevel.
    auto levelForXP=[this,rule,get,strictRow,maxPlayerLevel](std::int64_t xp,std::int64_t useHard) {
        if (!vm->instance(get(rule(),"PlayerLevelDataTable"))) return std::int64_t(1);
        const std::int64_t max=maxPlayerLevel();
        if (max<1) return max;
        std::int64_t sum=0;
        for (std::int64_t i=1;i<=max;++i) {
            const Value* row=strictRow(i);
            if (!row) return max;
            std::int64_t add=0;
            if (const Value* v=row->field("XPToThisLevel")) add=integer(*v);
            if (useHard==1) if (const Value* h=row->field("XPToThisLevelHard")) if (integer(*h)>=0) add=integer(*h);
            sum+=add;
            if (xp<sum) return std::max<std::int64_t>(1,i-1);
        }
        return max;
    };
    // BCS_LevelUpParamDiff (0x144E03C80): 4 entries in the order of the static table 0x14793DC00
    // (AlcoholMax, TrickCount, HandLimit, LP) with their Japanese names and localization keys;
    // skipEqual is 1 for GetLevelUpParamDiff/AddBattleXP and 0 for GetLevelParams.
    auto fieldInt=[](const Value* row,const char* n)->std::int64_t {
        const Value* v=row ? row->field(n) : nullptr;
        return v ? integer(*v) : 0;
    };
    auto makeDiff=[fieldInt](const Value* oldRow,const Value* newRow,bool skipEqual) {
        struct Param { const char* field; const char* name; const char* key; };
        static const Param params[4]={
            {"AlcoholMax","酔い度上限","SYS_05BTN_MNU_020"},
            {"TrickCount","初期トリック使用可能数","SYS_05BTN_MNU_022"},
            {"HandLimit","手札上限","SYS_05BTN_MNU_023"},
            {"LP","残機（ロウソクの数）","SYS_05BTN_MNU_021"},
        };
        std::vector<Value> out;
        for (const Param& p:params) {
            const std::int64_t a=fieldInt(oldRow,p.field), b=fieldInt(newRow,p.field);
            if (skipEqual && a==b) continue;
            Value d;
            d.kind=Kind::structure;
            d.type="BCS_LevelUpParamDiff";
            Value pn=makeString(p.name); pn.name="ParameterName"; d.items.push_back(std::move(pn));
            Value dn; dn.kind=Kind::text; dn.type="DA_LocalizeTextData_UI"; dn.s=p.key; dn.name="DisplayName"; d.items.push_back(std::move(dn));
            Value ov=makeInt(a); ov.name="OldValue"; d.items.push_back(std::move(ov));
            Value nv=makeInt(b); nv.name="NewValue"; d.items.push_back(std::move(nv));
            out.push_back(std::move(d));
        }
        return list(std::move(out));
    };
    m.natives["BCS_PlayerProgressSubsystem.GetPlayerLevel"]=[newGame](Call& call) { call.result=makeInt(integer(newGame("CurrentPlayerLevel"))); };
    m.natives["BCS_PlayerProgressSubsystem.GetRunAlcoholConsumed"]=[progress,num](Call& call) { call.result=makeInt(num(progress(),"CurrentRunAlcoholConsumed")); };
    m.natives["BCS_PlayerProgressSubsystem.GetTotalXP"]=[effectiveXP](Call& call) { call.result=makeInt(effectiveXP()); };
    m.natives["BCS_PlayerProgressSubsystem.GetEffectiveTotalXP"]=[effectiveXP](Call& call) { call.result=makeInt(effectiveXP()); };
    m.natives["BCS_PlayerProgressSubsystem.GetRawTotalXP"]=[progress,num](Call& call) { call.result=makeInt(num(progress(),"CurrentTotalXP")); };
    m.natives["BCS_PlayerProgressSubsystem.GetDifficulty"]=[difficultyValue](Call& call) { call.result=makeInt(difficultyValue()); };
    m.natives["BCS_PlayerProgressSubsystem.GetMaxPlayerLevel"]=[maxPlayerLevel](Call& call) { call.result=makeInt(maxPlayerLevel()); };
    m.natives["BCS_PlayerProgressSubsystem.GetLevelParams"]=[strictRow,makeDiff](Call& call) {
        const Value* row=strictRow(integer(arg(call,0)));
        call.result=row ? makeDiff(row,row,false) : list({});
    };
    m.natives["BCS_PlayerProgressSubsystem.GetLevelUpParamDiff"]=[strictRow,makeDiff](Call& call) {
        const Value* oldRow=strictRow(integer(arg(call,0)));
        const Value* newRow=strictRow(integer(arg(call,1)));
        call.result=oldRow && newRow ? makeDiff(oldRow,newRow,true) : list({});
    };
    // AddBattleXP (0x144E055E0, R033 1.2): CurrentRunAlcoholConsumed is always cleared; the raw
    // XP is added to CurrentTotalXP up to INT32_MAX; the effective XP is broadcast (OnXPChanged);
    // on a level-up the new row is applied (applyRow), CurrentLP grows by the row's LP increase
    // (OnLPChanged), the changed parameters are returned (skipEqual) and OnLevelUp(old,new) is
    // broadcast. OnDirtyStateChanged (+0x41A) is not reproduced: there is no save data here.
    m.natives["BCS_PlayerProgressSubsystem.AddBattleXP"]=[this,progress,rule,get,num,newGame,applyRow,strictRow,levelForXP,difficultyValue,effectiveXP,makeDiff,effectiveAlcoholMax](Call& call) {
        Instance* p=progress();
        set(p,"CurrentRunAlcoholConsumed",makeInt(0));
        std::int64_t xp=integer(arg(call,0));
        if (xp<0) xp=0;
        Instance* table=vm->instance(get(rule(),"PlayerLevelDataTable"));
        if (xp<=0 || !table) {
            if (vm->trace) vm->trace("battle xp +"+std::to_string(xp)+": total "+std::to_string(num(p,"CurrentTotalXP"))+" (effective "+std::to_string(effectiveXP())+"), level "+std::to_string(integer(newGame("CurrentPlayerLevel")))+" -> "+std::to_string(integer(newGame("CurrentPlayerLevel")))+", diff 0");
            call.result=list({});
            return;
        }
        const std::int64_t sum=num(p,"CurrentTotalXP")+xp;
        const std::int64_t newRaw=sum<2147483647 ? sum : 2147483647;
        set(p,"CurrentTotalXP",makeInt(newRaw));
        const std::int64_t effXP=effectiveXP();
        auto it=p->values.find("OnXPChanged");
        if (it!=p->values.end()) { Value v=makeInt(effXP); const Value d=it->second; vm->broadcast(d,{&v}); }
        const std::int64_t oldLevel=integer(newGame("CurrentPlayerLevel"));
        const std::int64_t newLevel=levelForXP(effXP,difficultyValue());
        Value result=list({});
        if (newLevel>oldLevel) {
            const Value* oldRow=strictRow(oldLevel);
            set(p,"CurrentPlayerLevel",makeInt(newLevel));
            const Value* newRow=strictRow(newLevel);
            if (newRow) {
                const std::int64_t oldLP=integer(newGame("CurrentLP"));
                const std::int64_t oldMaxLP=integer(newGame("CurrentMaxLP"));
                const std::int64_t oldAlcMax=effectiveAlcoholMax();
                applyRow(p,newLevel);
                const std::int64_t newAlcMax=effectiveAlcoholMax();
                if (oldAlcMax!=newAlcMax) {
                    auto alcIt=p->values.find("OnAlcoholMaxChanged");
                    if (alcIt!=p->values.end()) { Value a=makeInt(oldAlcMax), b=makeInt(newAlcMax); vm->broadcast(alcIt->second,{&a,&b}); }
                }
                const std::int64_t newMaxLP=integer(newGame("CurrentMaxLP"));
                std::int64_t gain=newMaxLP-oldMaxLP;
                if (gain<0) gain=0;
                std::int64_t newLP=oldLP+gain;
                if (newLP>newMaxLP) newLP=newMaxLP;
                if (newLP<0) newLP=0;
                set(p,"CurrentLP",makeInt(newLP));
                if (oldLP!=newLP) {
                    auto lpIt=p->values.find("OnLPChanged");
                    if (lpIt!=p->values.end()) { Value a=makeInt(oldLP), b=makeInt(newLP); vm->broadcast(lpIt->second,{&a,&b}); }
                }
                if (oldRow) result=makeDiff(oldRow,newRow,true);
            }
            auto lvlIt=p->values.find("OnLevelUp");
            if (lvlIt!=p->values.end()) { Value a=makeInt(oldLevel), b=makeInt(newLevel); vm->broadcast(lvlIt->second,{&a,&b}); }
        }
        if (vm->trace) vm->trace("battle xp +"+std::to_string(xp)+": total "+std::to_string(newRaw)+" (effective "+std::to_string(effXP)+"), level "+std::to_string(oldLevel)+" -> "+std::to_string(newLevel)+", diff "+std::to_string(result.items.size()));
        call.result=result;
    };
    // GetCumulativeXPTable (0x144E0A820): cumulative XPToThisLevel (XPToThisLevelHard when >= 0
    // on Hard) of rows 1..GetMaxPlayerLevel; an absent row ends the table; without the table empty.
    m.natives["BCS_PlayerProgressSubsystem.GetCumulativeXPTable"]=[this,rule,get,strictRow,maxPlayerLevel](Call& call) {
        if (!vm->instance(get(rule(),"PlayerLevelDataTable"))) { call.result=list({}); return; }
        const bool hard=truth(arg(call,0));
        const std::int64_t max=maxPlayerLevel();
        std::int64_t sum=0;
        std::vector<Value> out;
        for (std::int64_t i=1;i<=max;++i) {
            const Value* row=strictRow(i);
            if (!row) break;
            std::int64_t add=0;
            if (const Value* v=row->field("XPToThisLevel")) add=integer(*v);
            if (hard) if (const Value* h=row->field("XPToThisLevelHard")) if (integer(*h)>=0) add=integer(*h);
            sum+=add;
            out.push_back(makeInt(sum));
        }
        call.result=list(std::move(out));
    };
    // GetXPToNextLevel (0x144E0BC00): remaining effective XP to the next level, 0 without the
    // table, at the max level or without the next row.
    m.natives["BCS_PlayerProgressSubsystem.GetXPToNextLevel"]=[this,rule,get,progress,num,strictRow,maxPlayerLevel,difficultyValue,effectiveXP](Call& call) {
        if (!vm->instance(get(rule(),"PlayerLevelDataTable"))) { call.result=makeInt(0); return; }
        const std::int64_t max=maxPlayerLevel();
        const std::int64_t flag=difficultyValue();
        const std::int64_t cur=num(progress(),"CurrentPlayerLevel");
        if (cur>=max) { call.result=makeInt(0); return; }
        auto addOf=[&](const Value* row) -> std::int64_t {
            if (!row) return 0;
            std::int64_t add=0;
            if (const Value* v=row->field("XPToThisLevel")) add=integer(*v);
            if (flag==1) if (const Value* h=row->field("XPToThisLevelHard")) if (integer(*h)>=0) add=integer(*h);
            return add;
        };
        std::int64_t sum=0;
        for (std::int64_t i=1;i<=cur;++i) sum+=addOf(strictRow(i));
        const Value* nextRow=strictRow(cur+1);
        if (!nextRow) { call.result=makeInt(0); return; }
        const std::int64_t nextAdd=addOf(nextRow);
        const std::int64_t eff=effectiveXP();
        const std::int32_t rem=std::int32_t(std::uint32_t(nextAdd)+std::uint32_t(sum)-std::uint32_t(eff));
        call.result=makeInt(rem>0 ? rem : 0);
    };
    // GetXPProgressInCurrentLevel (0x144E0BA20): out1 = progress in the current level, out2 = the
    // XP needed for the next level (on the max level both are the last row's threshold, min 1).
    m.natives["BCS_PlayerProgressSubsystem.GetXPProgressInCurrentLevel"]=[this,rule,get,progress,num,strictRow,maxPlayerLevel,difficultyValue,effectiveXP](Call& call) {
        auto addOf=[&](const Value* row,std::int64_t flag) -> std::int64_t {
            if (!row) return 0;
            std::int64_t add=0;
            if (const Value* v=row->field("XPToThisLevel")) add=integer(*v);
            if (flag==1) if (const Value* h=row->field("XPToThisLevelHard")) if (integer(*h)>=0) add=integer(*h);
            return add;
        };
        const std::int64_t max=maxPlayerLevel();
        const std::int64_t cur=num(progress(),"CurrentPlayerLevel");
        if (cur>=max) {
            const Value* row=strictRow(max);
            const std::int64_t val=addOf(row,difficultyValue());
            const std::int64_t both=val>0 ? val : 1;
            assign(out(call,0),makeInt(both));
            assign(out(call,1),makeInt(both));
            return;
        }
        const Value* nextRow=strictRow(cur+1);
        if (!nextRow) {
            assign(out(call,0),makeInt(1));
            assign(out(call,1),makeInt(1));
            return;
        }
        const std::int64_t nextThreshold=addOf(nextRow,difficultyValue());
        assign(out(call,1),makeInt(nextThreshold));
        Instance* table=vm->instance(get(rule(),"PlayerLevelDataTable"));
        if (!table) {
            assign(out(call,0),makeInt(nextThreshold>0 ? nextThreshold : 0));
            return;
        }
        const std::int64_t flag=difficultyValue();
        const std::int64_t max2=maxPlayerLevel();
        const std::int64_t cur2=num(progress(),"CurrentPlayerLevel");
        std::int64_t remaining=0;
        if (cur2<max2) {
            std::int64_t sum=0;
            for (std::int64_t i=1;i<=cur2;++i) sum+=addOf(strictRow(i),flag);
            const Value* rn=strictRow(cur2+1);
            if (rn) {
                const std::int64_t nextAdd=addOf(rn,flag);
                const std::int64_t eff=effectiveXP();
                const std::int32_t rem=std::int32_t(std::uint32_t(nextAdd)+std::uint32_t(sum)-std::uint32_t(eff));
                remaining=rem>0 ? rem : 0;
            }
        }
        std::int64_t v=nextThreshold-remaining;
        if (v>nextThreshold) v=nextThreshold;
        if (v<0) v=0;
        assign(out(call,0),makeInt(v));
    };
    // ResetProgressForNewGame (x64 0x144E10760, read in full, build/code/r031_reset.md,
    // checked). Branches before the plain new game: challenge mode (+0x3F0), a requested
    // game level (+0x1B0), retry from the search snapshot (+0x1B6, RetryFromSearchSnapshot) and
    // the last battle snapshot (+0x1B4). There is no save system and no snapshot here, so the plain
    // new game runs: 0x144E08B50 resets the run (drinks, tricks, ranks, rounds, wins, bonuses; game
    // level and round 1), then the coins, the total XP, the difficulty and +0x260 of before are
    // kept, the player level follows the effective XP and the difficulty (0x144E08020) and its row
    // is applied; OnXPChanged(effective XP).
    m.natives["BCS_PlayerProgressSubsystem.ResetProgressForNewGame"]=[this,progress,coins,num,levelForXP,applyRow,effectiveXP,difficultyValue](Call& call) {
        Instance* p=progress();
        // pg: retry from the search snapshot (+0x1B6): keep the run and return to the search
        if (progressRetryFromSearchReset()) { call.result=makeBool(true); return; }
        const std::int64_t oldCoins=integer(coins());
        const std::int64_t xp=std::max<std::int64_t>(0,num(p,"CurrentTotalXP"));
        for (const char* k:{"@drinks","UnlockedDrinks","UnlockedSkillItems","CurrentSkillItems","RetiredSkillItems",
                            "LastRemovedTrick","LastRemovedTrickRetiredEvicted","CurrentEachRoundWinCounts","SkillItemRanks",
                            "SeenSkillRanks","LastBattleSnapshot","RetryFromSearchSnapshot","@retryFromSearch","@battleRestored","@levelChanged",
                            "EndingIDsReachedThisRun","@retrySnapshotValid","@rsWin","@rsCanSearch","@rsMaxSearch",
                            "@rsPlayerAlcohol","@rsFamAlcohol","@rsBarDrink"}) // pg: a new run clears the endings reached this run
            p->values.erase(k);
        for (const char* k:{"PersistentAlcoholMaxBonus","CurrentRunAlcoholConsumed","ClearedRound","CurrentLevelWinCount","InitialActiveTrickCountBonus"})
            set(p,k,makeInt(0));
        set(p,"CurrentGameLevel",makeInt(1));
        set(p,"CurrentRound",makeInt(1));
        set(p,"bIsMultipleOfTenRound",makeBool(false));
        set(p,"CurrentTotalXP",makeInt(xp));
        const std::int64_t effXP=effectiveXP();
        const std::int64_t level=levelForXP(effXP,difficultyValue());
        set(p,"CurrentPlayerLevel",makeInt(level));
        p->values["@levelApplied"]=makeBool(true);
        applyRow(p,level);
        set(p,"CurrentCoins",makeInt(oldCoins));
        if (vm->trace) vm->trace("progress reset for a new game: level "+std::to_string(level)+", xp "+std::to_string(xp)+", coins "+std::to_string(oldCoins)+" kept");
        auto it=p->values.find("OnCurrentSkillItemsChanged");
        if (it!=p->values.end()) { const Value d=it->second; vm->broadcast(d); }
        it=p->values.find("OnXPChanged");
        if (it!=p->values.end()) { Value v=makeInt(effXP); const Value d=it->second; vm->broadcast(d,{&v}); }
        call.result=makeBool(true);
    };
    // GetLevelLabelText (x64 0x144E75190): on the last game level (0x144E0C5B0: GameLevelDatas of
    // the rule > 1 and CurrentGameLevel equal to it) the text SYS_DIALOGUE_99inHELL_TITLE, else
    // SYS_05BTN_TURN_000 of DA_LocalizeTextData_UI formatted with CurrentGameLevel (1 without
    // progress).
    m.natives["BCS_LevelRoundBannerWidget.GetLevelLabelText"]=[this,progress,rule,get](Call& call) {
        const std::int64_t levels=std::int64_t(get(rule(),"GameLevelDatas").items.size());
        Value& lv=get(progress(),"CurrentGameLevel");
        const std::int64_t level=lv.kind==Kind::unknown ? 1 : integer(lv);
        const bool last=levels>1 && level==levels;
        Value t;
        t.kind=Kind::text;
        t.type="DA_LocalizeTextData_UI";
        t.s=last ? "SYS_DIALOGUE_99inHELL_TITLE" : "SYS_05BTN_TURN_000";
        if (last) { call.result=t; return; }
        Value name=makeString("0"), type=makeInt(0), number=makeInt(level), entry, args, text;
        name.name="ArgumentName"; type.name="ArgumentValueType"; number.name="ArgumentValueInt";
        entry.kind=Kind::structure;
        entry.items={name,type,number};
        args.kind=Kind::array;
        args.items={entry};
        text.kind=Kind::text;
        text.type="@format";
        text.items={t,args};
        localized(vm->objects,text,vm->language,text.s);
        call.result=std::move(text);
    };
    // GetRetryOpenLevelOptions (x64 0x144E65AE0; the challenge: maingame_challenge.cpp): "From=Continue?" after a
    // retry from the search snapshot (+0x1B7); "" after the last battle was restored (+0x1B5) or a
    // game level was set (+0x1D4); otherwise "From=NewGame?" (the level plays CS_EVENT_000_00).
    m.natives["BCS_GrowthScreenWidget.GetRetryOpenLevelOptions"]=[progress](Call& call) {
        Instance* p=progress();
        auto flag=[p](const char* k) { auto it=p->values.find(k); return it!=p->values.end() && truth(it->second); };
        call.result=makeString(flag("@retryFromSearch") ? "From=Continue?" : flag("@battleRestored") || flag("@levelChanged") ? "" : "From=NewGame?");
    };
    // IsLevelUpOnly: set by ShowLevelUp on its widget ("@levelUpOnly"), false on the Game Over screen.
    m.natives["BCS_GrowthScreenWidget.IsLevelUpOnly"]=[](Call& call) {
        auto it=call.self ? call.self->values.find("@levelUpOnly") : decltype(call.self->values.end()){};
        call.result=makeBool(call.self && it!=call.self->values.end() && truth(it->second));
    };
    // NotifyGrowthFinished: once per widget; ShowLevelUp shows its OK dialog, OnGrowthFinished is sent.
    m.natives["BCS_GrowthScreenWidget.NotifyGrowthFinished"]=[this](Call& call) {
        Instance* w=call.self;
        if (!w || w->values.count("@growthNotified")) return;
        w->values["@growthNotified"]=makeBool(true);
        chobi->growthFinished(dynamic_cast<pv::ui::Widget*>(w));
        auto it=w->values.find("OnGrowthFinished");
        if (it!=w->values.end()) { const Value d=it->second; vm->broadcast(d); }
    };
    m.natives["BCS_GrowthScreenWidget.HandleLevelHelpClosed"]=[](Call&) {};

    // SetEyeVisibleAnimated(Eye, bVisible): the eye counts as dark at once (IsEyeShown), its light goes
    // out in EyeHideDuration: Board3D draws that.
    m.natives["BCS_Board.SetEyeVisibleAnimated"]=[this](Call& call) {
        if (Instance* eye=vm->instance(arg(call,0))) { Value v=makeBool(truth(arg(call,1))); v.name="bVisible"; eye->values["bVisible"]=v; }
    };
    m.natives["BCS_StatusCheckSubsystem.IsStatusCheckOpen"]=[](Call& call) { call.result=makeBool(false); };
    m.natives["BCS_GrowthScreenWidget.ResolveRetryButtonText"]=[](Call& call) { call.result=arg(call,0); call.result.name.clear(); };
    // SetLP (x64 0x144E12B50): clamp to 0..CurrentMaxLP, OnLPChanged(old, new) when it changes.
    // AddLP adds, DecreaseLP subtracts 1 (and clears an unreflected flag +0x199, not kept),
    // ResetLP sets CurrentMaxLP.
    auto setLP=[this,lp,progress](std::int64_t want) {
        const std::int64_t old=integer(lp("CurrentLP")), mx=integer(lp("CurrentMaxLP"));
        const std::int64_t now=std::max<std::int64_t>(0,std::min(want,mx));
        if (now==old) return;
        set(progress(),"CurrentLP",makeInt(now));
        if (vm->trace) vm->trace("LP "+std::to_string(old)+" -> "+std::to_string(now));
        auto it=progress()->values.find("OnLPChanged");
        if (it!=progress()->values.end()) { Value a=makeInt(old), b=makeInt(now); vm->broadcast(it->second,{&a,&b}); }
    };
    m.natives["BCS_PlayerProgressSubsystem.SetLP"]=[setLP](Call& call) { setLP(integer(arg(call,0))); };
    m.natives["BCS_PlayerProgressSubsystem.AddLP"]=[setLP,lp](Call& call) { setLP(integer(lp("CurrentLP"))+integer(arg(call,0))); };
    m.natives["BCS_PlayerProgressSubsystem.DecreaseLP"]=[setLP,lp](Call&) { setLP(integer(lp("CurrentLP"))-1); };
    m.natives["BCS_PlayerProgressSubsystem.ResetLP"]=[setLP,lp](Call&) { setLP(integer(lp("CurrentMaxLP"))); };
    // ---- Trick cards in hand (R024) -------------------------------------------------------------
    // CurrentSkillItems of the progress subsystem: empty in a new game (assumption: the initial
    // hand of the rule is not dealt yet); cards come from DrawCard after each drink.
    auto hand=[progress]()->Value& {
        Value& v=progress()->values["CurrentSkillItems"];
        if (v.kind!=Kind::array) { v=list({}); v.name="CurrentSkillItems"; }
        return v;
    };
    m.natives["BCS_PlayerProgressSubsystem.GetCurrentSkillItems"]=[hand](Call& call) { call.result=hand(); call.result.name.clear(); };
    m.natives["BCS_PlayerProgressSubsystem.AddCurrentSkillItemAllowOverLimit"]=[this,hand](Call& call) {
        Instance* card=vm->instance(arg(call,0));
        if (!card) return;
        hand().items.push_back(makeObject(card));
        if (vm->trace) vm->trace("hand + "+(card->object>=0 ? vm->objects.all[std::size_t(card->object)].name : card->cls)+" ("+std::to_string(hand().items.size())+")");
    };
    // RemoveCurrentSkillItem(Item): the card leaves the hand (first equal entry).
    m.natives["BCS_PlayerProgressSubsystem.RemoveCurrentSkillItem"]=[this,hand](Call& call) {
        Instance* card=vm->instance(arg(call,0));
        auto& items=hand().items;
        for (auto it=items.begin();it!=items.end();++it) if (vm->instance(*it)==card) { items.erase(it); break; }
        if (vm->trace) vm->trace("hand - ("+std::to_string(items.size())+")");
    };
    // MakeSkillItemInstance(Asset, Source) (x64 0x144E0CC40): a duplicate of the card asset owned
    // by the subsystem, Source = the drink it came from. (The original also points the effects of
    // its SkillDataMap at the copy, OwnerSkillItem; effects are not run yet.)
    m.natives["BCS_PlayerProgressSubsystem.MakeSkillItemInstance"]=[this,progress](Call& call) {
        Instance* a=vm->instance(arg(call,0));
        // Diagnostics only (R087): PV_HAND=10,6 deals these tricks in turn, PV_HAND_RANK sets their rank.
        static const char* const dealt=std::getenv("PV_HAND");
        if (dealt && a) {
            static std::vector<int> ids;
            static std::size_t next=0;
            if (ids.empty()) for (const char* p=dealt;*p;) { ids.push_back(std::atoi(p)); while (*p && *p!=',') ++p; if (*p) ++p; }
            for (Instance* t:trickItems()) if (trickId(t)==ids[next%ids.size()]) { a=t; break; }
            ++next;
        }
        if (!a) { call.result=makeObject(nullptr); return; }
        Instance* c=make(a->object,a->classObject,a->cls);
        c->values=a->values;
        c->outer=progress();
        Value src=arg(call,1);
        set(c,"Source",src);
        call.result=makeObject(c);
    };
    // GetAdditionalSkillRandom (x64 0x144DC3790): AdditionalSkills by Weight (negative as 0);
    // r = rand()/32768 * total, the first entry whose running sum exceeds r; with total 0 a
    // uniform pick. The weight goes through a rank modifier (0x144DD0200), taken as 1 here.
    m.natives["BCS_DrinkDataAsset.GetAdditionalSkillRandom"]=[this](Call& call) {
        call.result=makeObject(nullptr);
        const Value* skills=call.self ? vm->get(call.self,"AdditionalSkills") : nullptr;
        if (!skills) return;
        std::vector<std::pair<Instance*,double>> c;
        double total=0;
        for (auto& e:skills->items) {
            const Value* s=e.field("Skill");
            Instance* i=s ? vm->instance(*s) : nullptr;
            if (!i) continue;
            const Value* w=e.field("Weight");
            const double weight=double(std::max<std::int64_t>(0,w ? integer(*w) : 0));
            c.push_back({i,weight});
            total+=weight;
        }
        if (c.empty()) return;
        Instance* pick=nullptr;
        if (total<=0) {
            const int n=int(c.size());
            pick=c[std::size_t(std::min(n-1,int((vm->random()&0x7fff)*double(n)/32768.0)))].first;
        } else {
            const double r=(vm->random()&0x7fff)/32768.0*total;
            double sum=0;
            for (auto& [i,w]:c) if (w>0) { sum+=w; pick=i; if (r<sum) break; }
        }
        call.result=makeObject(pick);
        if (vm->trace && pick) vm->trace("draw card "+pick->cls+" from "+call.self->cls);
    };
    // ApplyReplaceHandOnDraw (x64 0x144DAB890): true only when the player's DrawCardEffects hold a
    // replace-hand effect; none are added yet.
    m.natives["BCS_DrawCardEffectLibrary.ApplyReplaceHandOnDraw"]=[this,sub,ref,statusOf](Call& call) {
        Instance* status=statusOf(ref(sub(),"Player"));
        const Value* e=status ? vm->get(status,"DrawCardEffects") : nullptr;
        if (e && !e->items.empty() && vm->trace) vm->trace("draw card effects not supported");
        call.result=makeBool(false);
    };
    // GetIcon of drinks and trick cards (an interface function, BCS_AbilitySourceInterface without
    // exec natives): the asset's Icon (assumption).
    m.natives["GetIcon"]=[this](Call& call) {
        const Value* i=call.self ? vm->get(call.self,"Icon") : nullptr;
        call.result=i ? *i : makeObject(nullptr);
        call.result.name.clear();
    };
    // HasUsableTrick (x64 0x144DD0460): SkillDataMap holds EBCS_SkillType 0 or 1 (type 2 cards
    // are passive).
    m.natives["BCS_SkillItemDataAsset.HasUsableTrick"]=[this](Call& call) {
        bool usable=false;
        if (const Value* map=call.self ? vm->get(call.self,"SkillDataMap") : nullptr)
            for (auto& e:map->items) if (e.items.size()==2) { const auto k=integer(e.items[0]); usable|=k==0 || k==1; }
        call.result=makeBool(usable);
    };
    // GetTrickUseCoinCost (x64 0x144DF1C60): TrickUseCoinCost of the restriction x CoinUsedMultiplier
    // x TrickUseCoinCostMultiplier; 0 without a restriction (see maingame_famskill.cpp).
    auto trickCost=[this,sub]() -> std::int64_t { return famSkillTrickUseCoinCost(sub()); }; // famskill
    m.natives["BCS_MainGameSubsystem.GetTrickUseCoinCost"]=[trickCost](Call& call) { call.result=makeInt(trickCost()); };
    // Required alcohol of a trick card for the rank it works at now (maingame_tricks.cpp).
    auto requiredAlcohol=[this](Instance* item,Instance* drinker) -> std::int64_t {
        return item ? trickRequired(item,drinker,trickEffectiveRank(item,drinker)) : 0;
    };
    m.natives["BCS_SkillDataFunctionLibrary.GetEffectiveTrickRequiredAlcohol"]=[this,requiredAlcohol,sub,ref,statusOf](Call& call) {
        call.result=makeInt(requiredAlcohol(vm->instance(arg(call,1)),statusOf(ref(sub(),"Player"))));
    };
    // MarkFamWon (x64 0x144E0D5A0): sets the won flag of the save; true only the first time.
    m.natives["BCS_PlayerProgressSubsystem.MarkFamWon"]=[progress](Call& call) {
        Instance* p=progress();
        const bool first=!p->values.count("@famWon");
        p->values["@famWon"]=makeBool(true);
        call.result=makeBool(first);
    };
    m.natives["BCS_SkillDataFunctionLibrary.GetEffectiveTrickRank"]=[this,sub,ref,statusOf](Call& call) {
        call.result=makeInt(trickEffectiveRank(vm->instance(arg(call,1)),statusOf(ref(sub(),"Player"))));
    };
    // ShowHandCards(WidgetClass, Items, b, ZOrder) (x64 0x144E038E0 -> 0x144DE7B80): one hand
    // widget per match kept by the subsystem; a new one is created, given the items and added to
    // the viewport with ZOrder, an existing one is given the items again.
    m.natives["BCS_MainGameStateAbility.ShowHandCards"]=[this,sub](Call& call) {
        Instance* s=sub();
        auto* w=dynamic_cast<pv::ui::Widget*>(vm->instance(s->values["@hand"]));
        bool shown=false;
        if (w) for (auto& v:screen->viewport) shown|=v.second==w;
        if (!shown) {
            const int cls=vm->resolve(arg(call,0));
            w=cls>=0 ? screen->createWidget(cls) : nullptr;
            if (!w) { call.result=makeObject(nullptr); return; }
            s->values["@hand"]=makeObject(w);
            // The third argument (0x144E70B50): the hand is only looked at while cards are dealt. Its
            // Construct hides the button and takes the cards away from the pointer.
            set(w,"Is Draw Card",makeBool(truth(arg(call,2))));
            screen->addToViewport(*w,int(integer(arg(call,3))));
        }
        Value items=arg(call,1);
        vm->event(w,"SyncHandCards",{items});
        call.result=makeObject(w);
    };
    m.natives["BCS_MainGameStateAbility.HideHandCards"]=[this,sub](Call& call) {
        if (auto* w=dynamic_cast<pv::ui::Widget*>(vm->instance(arg(call,0)))) screen->removeFromViewport(*w);
        sub()->values.erase("@hand");
    };
    // EnterDiscardMode (x64 0x144E6CCC0): only when the hand is over the limit, count minus
    // max(0, BaseHandLimit + bonus) > 0 (0x144E0B020); BaseHandLimit of the level row (2 at
    // level 1, R025; the constructor's 5 is replaced by ResetProgressForNewGame), the bonus is
    // taken as 0. In discard mode (bDiscardMode +0x568) the cards are rebuilt with the flag
    // (SyncHandCards -> GetHandPageIndex copies it), so a pressed card reaches
    // HandleDiscardCardSelected instead of playing it (R029).
    m.natives["BCS_HandCardsWidget.EnterDiscardMode"]=[this,hand,newGame,progress](Call& call) {
        call.result=makeBool(false);
        Instance* w=call.self;
        std::int64_t limit=std::max<std::int64_t>(0,integer(newGame("BaseHandLimit"))+soulHandLimitBonus());
        if (auto t=progress()->values.find("@testHandLimit"); t!=progress()->values.end()) limit=integer(t->second);   // check_ui --hand-limit
        const std::int64_t over=std::int64_t(hand().items.size())-limit;
        if (!w || over<=0) return;
        set(w,"bDiscardMode",makeBool(true));
        set(w,"@discardNeed",makeInt(over));
        w->values["@discardPicked"]=list({});
        if (vm->trace) vm->trace("discard mode: hand "+std::to_string(hand().items.size())+" limit "+std::to_string(limit));
        Value items=hand();
        items.name.clear();
        vm->event(w,"SyncHandCards",{items});
        if (auto* hw=dynamic_cast<pv::ui::Widget*>(w)) discardOpen(*hw);
        call.result=makeBool(true);
    };
    // HandleDiscardCardSelected(Card) (x64 0x144E6E2E0): in discard mode the card's SkillData is
    // toggled in the selection (BCS_HandDiscardSelection, 0x144E75000); picks beyond the number
    // to discard are refused (assumption). Returns whether the selection changed.
    m.natives["BCS_HandCardsWidget.HandleDiscardCardSelected"]=[this,get](Call& call) {
        call.result=makeBool(false);
        Instance* w=call.self;
        Instance* card=vm->instance(arg(call,0));
        if (!w || !card || !truth(get(w,"bDiscardMode"))) return;
        const Value* data=vm->get(card,"SkillData");
        Instance* item=data ? vm->instance(*data) : nullptr;
        if (!item) return;
        auto& picked=w->values["@discardPicked"].items;
        for (auto it=picked.begin();it!=picked.end();++it) if (vm->instance(*it)==item) {
            picked.erase(it);
            if (vm->trace) vm->trace("discard unpick ("+std::to_string(picked.size())+")");
            if (auto* hw=dynamic_cast<pv::ui::Widget*>(w)) discardRefresh(*hw);
            call.result=makeBool(true);
            return;
        }
        if (std::int64_t(picked.size())>=integer(get(w,"@discardNeed"))) return;
        picked.push_back(makeObject(item));
        if (vm->trace) vm->trace("discard pick ("+std::to_string(picked.size())+")");
        if (auto* hw=dynamic_cast<pv::ui::Widget*>(w)) discardRefresh(*hw);
        call.result=makeBool(true);
    };
    // ConfirmDiscard (x64 0x144E6C680): only in discard mode with a complete selection
    // (0x144E74DA0). The picked cards leave the hand; the original burns them (0x144E70EC0) and
    // ends the mode when the burn is over (0x144E6D800), here at once: bDiscardMode off,
    // OnDiscardConfirmed. HandDiscardCoinPerCard of the rule (+0xC8) per card is paid
    // (assumption from the name: the payment site is not read yet).
    m.natives["BCS_HandCardsWidget.ConfirmDiscard"]=[this,hand,rule,get](Call& call) {
        call.result=makeBool(false);
        Instance* w=call.self;
        if (!w || !truth(get(w,"bDiscardMode"))) return;
        auto picked=w->values["@discardPicked"].items;
        const std::int64_t need=integer(get(w,"@discardNeed"));
        if (std::int64_t(picked.size())!=need) { if (vm->trace) vm->trace("discard needs "+std::to_string(need)); return; }
        auto& items=hand().items;
        for (auto& p:picked)
            for (auto it=items.begin();it!=items.end();++it) if (vm->instance(*it)==vm->instance(p)) { items.erase(it); break; }
        set(w,"bDiscardMode",makeBool(false));
        w->values["@discardPicked"]=list({});
        if (vm->trace) vm->trace("discard "+std::to_string(need)+", hand "+std::to_string(items.size()));
        // Not written in DA_MainGameRule: the constructor's 20 (x64 0x144DE7FF0).
        if (rule()) {
            const Value& per=get(rule(),"HandDiscardCoinPerCard");
            const Value gain=makeInt((per.kind==Kind::unknown ? 20 : integer(per))*need);
            if (auto add=vm->natives.find("BCS_PlayerProgressSubsystem.AddCoin"); add!=vm->natives.end() && integer(gain)) {
                Value g=gain, res;
                std::vector<Value*> a{&g};
                const std::string name="AddCoin", key="BCS_PlayerProgressSubsystem.AddCoin";
                Call c2{*vm,nullptr,a,res,name,&key};
                add->second(c2);
            }
        }
        if (auto* hw=dynamic_cast<pv::ui::Widget*>(w)) discardClose(*hw);
        auto it=w->values.find("OnDiscardConfirmed");
        if (it!=w->values.end()) { const Value d=it->second; vm->broadcast(d); }
        call.result=makeBool(true);
    };

    // ---- Deck (BCS_MainGameSubsystem) --------------------------------------------------------
    auto alcohol=[num](Instance* d) { return num(d,"Alcohol"); };
    // Copies of drink assets carry an ID (x64 0x144DF2B50: duplicate with the next id).
    auto duplicate=[this](Instance* d) {
        Instance* c=make(d->object,d->classObject,d->cls);
        c->values=d->values;
        c->outer=vm->wrap(std::string("BCS_MainGameSubsystem"));
        set(c,"ID",makeInt(drinkId++));
        return c;
    };
    // Order of the deck and of GetSortedDrinks: Alcohol descending, then DrinkID ascending.
    auto sorted=[this,alcohol,num](std::vector<Value> items) {
        std::stable_sort(items.begin(),items.end(),[&](const Value& a,const Value& b) {
            Instance* x=vm->instance(a);
            Instance* y=vm->instance(b);
            const auto ax=x ? alcohol(x) : 0, ay=y ? alcohol(y) : 0;
            if (ax!=ay) return ax>ay;
            return (x ? num(x,"DrinkID") : 0)<(y ? num(y,"DrinkID") : 0);
        });
        return items;
    };
    // InitDrinkDeckOption(Drinks): options by kind, strong = Alcohol >= 4 (x64 0x144DF20E0).
    m.natives["BCS_MainGameSubsystem.InitDrinkDeckOption"]=[sub](Call& call) {
        Value v=arg(call,0);
        set(sub(),"@options",v);
    };
    // SetupDrinkDeck: the drinks are drawn by maingame_deck.cpp, copied and sorted.
    m.natives["BCS_MainGameSubsystem.SetupDrinkDeck"]=[this,sub,alcohol,duplicate,sorted,num](Call&) {
        Instance* s=sub();
        std::vector<Value> deck;
        for (Instance* d:drawDeck()) {
            deck.push_back(makeObject(duplicate(d)));
            followBartender(vm->instance(deck.back()));
        }
        deck=sorted(deck);
        set(s,"DrinkDeck",list(deck));
        if (vm->trace) {
            std::string line="drink deck:";
            for (auto& d:deck) if (Instance* i=vm->instance(d)) line+=" "+std::to_string(num(i,"DrinkID"))+"/"+std::to_string(alcohol(i));
            vm->trace(line);
        }
    };
    // ShuffleDrinkDeck(Count): the function body is empty in this build (x64).
    m.natives["BCS_MainGameSubsystem.ShuffleDrinkDeck"]=[](Call&) {};
    m.natives["BCS_MainGameSubsystem.GetSortedDrinks"]=[sorted](Call& call) { call.result=list(sorted(arg(call,0).items)); };
    // TakeDrinkFromDeck: the last drink (Pop), none when empty.
    m.natives["BCS_MainGameSubsystem.TakeDrinkFromDeck"]=[this,sub](Call& call) {
        Value* deck=vm->get(sub(),"DrinkDeck");
        if (!deck || deck->items.empty()) return;
        call.result=deck->items.back();
        deck->items.pop_back();
    };
    // AddDrinkToDeckRandom(Drink, bDuplicate) (x64 0x144DEAF80): at a random index 0..Num; a copy
    // when bDuplicate. Blessings double the alcohol only with blessing counts (none here).
    m.natives["BCS_MainGameSubsystem.AddDrinkToDeckRandom"]=[this,sub,duplicate](Call& call) {
        Instance* d=vm->instance(arg(call,0));
        if (!d) { call.result=makeInt(-1); return; }
        Value* deck=vm->get(sub(),"DrinkDeck");
        if (deck->kind==Kind::unknown) deck->kind=Kind::array;
        const std::size_t at=random(std::uint32_t(deck->items.size()+1));
        Value v=makeObject(truth(arg(call,1)) ? duplicate(d) : d);
        deck->items.insert(deck->items.begin()+std::ptrdiff_t(at),v);
        call.result=makeInt(std::int64_t(at));
    };
    // CalcDrinkDeckBonus(out SumAlcohol, out SpecialDrinkCount, out SameAlcoholCount, out Bonus)
    // (x64 0x144DECED0): sum of Alcohol of the deck, special drinks, the largest number of drinks
    // with equal Alcohol; bonus = sum + 5 per special, x1.5 (truncated) for 2 equal, x2 for 3,
    // at least 0, then floor(x CoinGainedMultiplier x FamCoinGainedMultiplier).
    m.natives["BCS_MainGameSubsystem.CalcDrinkDeckBonus"]=[this,sub,alcohol,get](Call& call) {
        Instance* s=sub();
        std::int64_t sum=0, special=0, same=0;
        std::map<std::int64_t,std::int64_t> counts;
        for (auto& d:get(s,"DrinkDeck").items) if (Instance* i=vm->instance(d)) {
            sum+=alcohol(i);
            if (truth(get(i,"bIsSpecial"))) ++special;
            same=std::max(same,++counts[alcohol(i)]);
        }
        std::int64_t bonus=sum+5*special;
        if (same==2) bonus=std::int64_t(double(bonus)*1.5);
        else if (same>=3) bonus*=2;
        bonus=std::max<std::int64_t>(0,bonus);
        auto mult=[&](const char* n) { const Value& v=get(s,n); return v.kind==Kind::unknown ? 1.0 : number(v); };
        bonus=std::int64_t(std::floor(double(bonus)*mult("CoinGainedMultiplier")*mult("FamCoinGainedMultiplier")));
        assign(out(call,0),makeInt(sum));
        assign(out(call,1),makeInt(special));
        assign(out(call,2),makeInt(same));
        assign(out(call,3),makeInt(bonus));
        if (vm->trace) vm->trace("deck bonus sum "+std::to_string(sum)+" same "+std::to_string(same)+" -> "+std::to_string(bonus));
    };
    // Level data of the current game level (GameLevelDatas[CurrentGameLevel-1], R036) and round number.
    auto levelData=[this,rule,progress]()->Instance* {
        const Value* l=vm->get(rule(),"GameLevelDatas");
        if (!l || l->items.empty()) return nullptr;
        std::int64_t idx=0;
        const Value* cur=vm->get(progress(),"CurrentGameLevel");
        if (cur && cur->kind!=Kind::unknown) idx=std::max<std::int64_t>(0,std::min<std::int64_t>(integer(*cur)-1,std::int64_t(l->items.size())-1));
        return vm->instance(l->items[std::size_t(idx)]);
    };
    auto roundNumber=[num,progress] { return num(progress(),"CurrentLevelWinCount")+1; };
    auto roundData=[this,levelData,roundNumber]()->const Value* {
        Instance* l=levelData();
        const Value* rounds=l ? vm->get(l,"Rounds") : nullptr;
        if (!rounds || rounds->items.empty()) return nullptr;
        const std::int64_t r=std::max<std::int64_t>(0,std::min<std::int64_t>(roundNumber()-1,std::int64_t(rounds->items.size())-1));
        return &rounds->items[std::size_t(r)];
    };
    m.natives["BCS_MainGameSubsystem.GetCurrentRoundNumber"]=[roundNumber](Call& call) { call.result=makeInt(roundNumber()); };
    // CalcVictoryCoinReward (x64 0x144DED3A0, R025): (player + Fam AlcoholCurrent) x
    // VictoryCoinMultiplier of the level (2: the default of the asset's constructor x64
    // 0x144DE6B6C, also used without level data); an overkill (Fam above
    // AlcoholMax by at least OverkillAlcoholMargin, 10) adds the excess x OverkillCoinPerAlcohol
    // (5). 0x144DEB6E0 then applies CoinGainedMultiplier x FamCoinGainedMultiplier (1 if unset or
    // negative) and rounds down. The overkill also needs an unreflected flag of the player's status
    // (+0x120) to be clear: assumed clear.
    m.natives["BCS_MainGameSubsystem.CalcVictoryCoinReward"]=[this,sub,ref,num,get,rule,levelData,statusOf](Call& call) {
        Instance* s=sub();
        Instance* player=statusOf(ref(s,"Player"));
        Instance* fam=statusOf(ref(s,"Bartender"));
        const std::int64_t pa=player ? num(player,"AlcoholCurrent") : 0, fa=fam ? num(fam,"AlcoholCurrent") : 0;
        Instance* level=levelData();
        const Value* vcm=level ? vm->get(level,"VictoryCoinMultiplier") : nullptr;
        const std::int64_t mult=std::max<std::int64_t>(0,vcm && vcm->kind!=Kind::unknown ? integer(*vcm) : 2);
        double reward=double(mult*(pa+fa));
        const std::int64_t excess=fam ? std::max<std::int64_t>(0,fa-num(fam,"AlcoholMax")) : 0;
        const Value& margin=get(rule(),"OverkillAlcoholMargin");
        const std::int64_t need=std::max<std::int64_t>(1,margin.kind==Kind::unknown ? 10 : integer(margin));
        if (player && fam && excess>=need) {
            const Value& per=get(rule(),"OverkillCoinPerAlcohol");
            reward+=double(excess*std::max<std::int64_t>(0,per.kind==Kind::unknown ? 5 : integer(per)));
        }
        std::int64_t coins=std::int64_t(std::max(0.0,std::min(2147483647.0,std::floor(reward))));
        if (coins>0) {
            auto mul=[&](const char* n) { const Value& v=get(s,n); const double x=v.kind==Kind::unknown ? 1.0 : number(v); return std::isfinite(x) && x>=0 ? x : 1.0; };
            coins=std::int64_t(std::max(0.0,std::min(2147483647.0,std::floor(double(coins)*mul("CoinGainedMultiplier")*mul("FamCoinGainedMultiplier")))));
        }
        if (vm->trace) vm->trace("victory reward ("+std::to_string(pa)+"+"+std::to_string(fa)+") x "+std::to_string(mult)+", overkill "+std::to_string(excess)+" -> "+std::to_string(coins));
        call.result=makeInt(coins);
    };
    // GetCurrentFamAlcoholMax (0x144DF0E45): FamAlcoholMax of the round (12 without level data)
    // x FamAlcoholMaxMultiplier, rounded down.
    m.natives["BCS_MainGameSubsystem.GetCurrentFamAlcoholMax"]=[this,roundData](Call& call) {
        const Value* r=roundData();
        const Value* f=r ? r->field("FamAlcoholMax") : nullptr;
        call.result=makeInt(f ? std::int64_t(std::floor(number(*f)*hardModifier("FamAlcoholMaxMultiplier"))) : 12);
    };
    // GetCoinChangeFamRuleCost(Count) (x64 0x144DF0D20): the count is taken relative to the first
    // count asked this turn; cost = floor(count x base x CoinUsedMultiplier x difficulty factor),
    // base = RerollCostBaseOverride of the round when > 0, else RerollCostBase of the level (+0x50).
    m.natives["BCS_MainGameSubsystem.GetCoinChangeFamRuleCost"]=[this,sub,roundData,levelData,get,num](Call& call) {
        Instance* s=sub();
        std::int64_t n=std::max<std::int64_t>(0,integer(arg(call,0)));
        const std::int64_t turn=num(s,"CurrentTurn");
        auto& seenTurn=s->values["@costTurn"];
        auto& base0=s->values["@costBase"];
        if (seenTurn.kind==Kind::unknown || integer(seenTurn)!=turn || n<integer(base0)) { seenTurn=makeInt(turn); base0=makeInt(n); }
        n-=integer(base0);
        const Value* r=roundData();
        const Value* o=r ? r->field("RerollCostBaseOverride") : nullptr;
        std::int64_t base=o ? integer(*o) : 0;
        if (base<=0) {
            Instance* level=levelData();
            const Value* own=level ? vm->get(level,"RerollCostBase") : nullptr;
            base=own && own->kind!=Kind::unknown ? integer(*own) : 10;
        }
        const Value& used=get(s,"CoinUsedMultiplier");
        const double mult=used.kind==Kind::unknown || std::isnan(number(used)) || number(used)<0 ? 1.0 : number(used);
        call.result=makeInt(std::int64_t(std::floor(double(n*base)*mult)));
    };
    m.natives["BCS_MainGameSubsystem.AddCurrentTurn"]=[this,sub,num](Call& call) {
        Instance* s=sub();
        set(s,"CurrentTurn",makeInt(num(s,"CurrentTurn")+integer(arg(call,0))));
        // Tricks of the turn (+0x484) start over with the turn (assumption: the reset is not read).
        set(s,"@tricksThisTurn",makeInt(0));
        auto it=s->values.find("OnChangedCurrentTurn");
        if (it!=s->values.end()) vm->broadcast(it->second);
    };
    m.natives["BCS_MainGameSubsystem.GetAbilitySystemComponent"]=[this](Call& call) { call.result=makeObject(directorAsc()); };
    // IsTrickOveruseSelfDestructPending (x64 0x144DF2920): true only once the player's AlcoholMax
    // (+0x12C) has dropped to 0 or below, not reached yet. After-cheer trick scripts: none played.
    for (const char* n:{"BCS_MainGameSubsystem.IsTrickOveruseSelfDestructPending","BCS_MainGameSubsystem.WasTrickAfterCheerScriptPlayedThisTurn",
                        "BCS_MainGameSubsystem.IsFamRuleGaugeFull","BCS_FamDefeatSealedLibrary.IsFamDefeatSealedOnCheer"})
        m.natives[n]=[](Call& call) { call.result=makeBool(false); };
    for (const char* n:{"BCS_MainGameSubsystem.PlayTrickAfterCheerScript",
                        "BCS_FamDefeatSealedLibrary.GetFinalCheersAnimTag","BCS_FamDefeatSealedLibrary.GetFinalDrinkAnimTag",
                        "BCS_FamDefeatSealedLibrary.GetFinalResultAnimTag","BCS_FamDefeatSealedLibrary.UpdateFamDefeatSealedOnCheer",
                        "BCS_DrinkDataAsset.PlayEffects","BCS_HandChoiceWidget.EnableBattleHelp","BCS_Glass.ApplyWideNumber"})
        m.natives[n]=[](Call&) {};
    // Drinkers of the state abilities (weak pointers of the ability, x64 +0x4AC/+0x4B4): the
    // subsystem's player and bartender.
    m.natives["BCS_MainGameStateAbility.GetDrinkerPlayer"]=[sub,get](Call& call) { call.result=get(sub(),"Player"); call.result.name.clear(); };
    m.natives["BCS_MainGameStateAbility.GetDrinkerBartender"]=[sub,get](Call& call) { call.result=get(sub(),"Bartender"); call.result.name.clear(); };
    // BCS_NumberDisplayLibrary.MakeSignedNumberText(Value, bSpace) (x64 0x144E57270): the sign is
    // always there, "+5", "-3", "+0"; with bSpace "+ 5".
    m.natives["BCS_NumberDisplayLibrary.MakeSignedNumberText"]=[](Call& call) {
        const std::int64_t v=integer(arg(call,0));
        call.result=makeString(std::string(v<0 ? "-" : "+")+(truth(arg(call,1)) ? " " : "")+std::to_string(v<0 ? -v : v));
        call.result.kind=Kind::text;
    };
    // GetAlcoholUpdateEffectDuration(Amount): AlcoholUpdateEffectDuration over
    // AlcoholUpdateEffectChangeAmountRange, 0.5 s for a change of 1 to 1 s for 5 and more.
    m.natives["BCS_MainGameRuleDataAsset.GetAlcoholUpdateEffectDuration"]=[this](Call& call) {
        auto range=[&](const char* name,double from,double to) {
            const Value* r=call.self ? vm->get(call.self,name) : nullptr;
            const Value* a=r ? r->field("Min") : nullptr;
            const Value* b=r ? r->field("Max") : nullptr;
            return std::pair<double,double>{a && a->kind!=Kind::unknown ? number(*a) : from,b && b->kind!=Kind::unknown ? number(*b) : to};
        };
        const auto length=range("AlcoholUpdateEffectDuration",0.5,1.0), amount=range("AlcoholUpdateEffectChangeAmountRange",1,5);
        const double span=amount.second-amount.first;
        const double at=span>0 ? std::max(0.0,std::min(1.0,(std::fabs(number(arg(call,0)))-amount.first)/span)) : 1.0;
        call.result=makeFloat(length.first+(length.second-length.first)*at);
    };

    // ---- Glasses ------------------------------------------------------------------------------
    // AddGlassToBoard(Drink, PlacedBy): a glass of GlassClass is spawned at the handler with its
    // display slot (GetDisplayIndex, x64: 0, +1, -1, +2, -2 ...), DrinkData and PlacedBy set before BeginPlay; drinks of the player are listed in
    // PlayerDrinksPlayedThisRound; OnGlassAddedToBoard is broadcast.
    m.natives["BCS_MainGameSubsystem.AddGlassToBoard"]=[this,sub,handler,get](Call& call) {
        Instance* h=handler();
        if (!h) return;
        const Value& cls=get(h,"GlassClass");
        Instance* glass=spawnActor(vm->resolve(cls),false);
        if (!glass) return;
        Value* onBoard=vm->get(h,"GlassesOnBoard");
        if (onBoard->kind==Kind::unknown) onBoard->kind=Kind::array;
        const std::int64_t i=std::int64_t(onBoard->items.size());
        const std::int64_t at=i==0 ? 0 : (i%2 ? (i+1)/2 : -(i+1)/2);
        set(glass,"@offset",makeInt(at));
        placeGlass(glass,h);
        Value drink=arg(call,0);
        followBartender(vm->instance(drink));
        set(glass,"DrinkData",drink);
        set(glass,"PlacedBy",arg(call,1));
        set(glass,"bIsKnownToBartender",makeBool(vm->instance(arg(call,1))==vm->instance(get(sub(),"Bartender"))));
        Value e;
        e.kind=Kind::structure;
        e.type="BCS_GlassEffectToDrink";
        Value mlt=makeFloat(1.0);     // Multiplier default (assumption: 1)
        mlt.name="Multiplier";
        e.items.push_back(mlt);
        set(glass,"EffectToDrink",e);
        onBoard->items.push_back(makeObject(glass));
        if (vm->instance(arg(call,1))==vm->instance(get(sub(),"Player"))) {
            Value* played=vm->get(sub(),"PlayerDrinksPlayedThisRound");
            if (played->kind==Kind::unknown) played->kind=Kind::array;
            played->items.push_back(drink);
            played->items.back().name.clear();
        }
        finishSpawning(glass);
        auto it=h->values.find("OnGlassAddedToBoard");
        if (it!=h->values.end()) { Value g=makeObject(glass); vm->broadcast(it->second,{&g}); }
        if (vm->trace) vm->trace("glass added slot "+std::to_string(at));
        call.result=makeObject(glass);
    };
    // AddGlass of a script (CS_EVENT_000_01, CS_EVENT_230_00): the drink asset with this DrinkID
    // is copied into a glass placed by the bartender, as in a match.
    chobiCommands["BCS_ChobiCommand_AddGlass"]=[this,sub,get,num,duplicate](int object) {
        const Value* id=vm->objects.property(object,"DrinkID");
        const int want=id && id->kind!=Kind::unknown ? int(integer(*id)) : 0;
        char leaf[32];
        std::snprintf(leaf,sizeof leaf,"DA_Drink_%04d",want);
        const std::string package=std::string("/Game/Bacchus/Gameplay/MainGame/Drink/")+leaf;
        const int asset=vm->require(package) ? vm->objects.find(package,leaf) : -1;
        auto add=vm->natives.find("BCS_MainGameSubsystem.AddGlassToBoard");
        if (asset<0 || add==vm->natives.end()) {
            if (vm->trace) vm->trace("script glass: no drink "+std::to_string(want));
            return;
        }
        Value drink=makeObject(duplicate(vm->wrap(asset))), by=get(sub(),"Bartender"), res;
        std::vector<Value*> args{&drink,&by};
        const std::string key=add->first;
        Call c{*vm,sub(),args,res,"AddGlassToBoard",&key};
        add->second(c);
        if (Instance* glass=vm->instance(res)) set(glass,"bIsKnownToBartender",makeBool(true));
        if (vm->trace) vm->trace("script glass "+std::to_string(want)+(vm->instance(res) ? " on the board" : " failed"));
        (void)num;
    };
    chobi->glassHover=[this,get,num](int want) {
        for (Instance* g:glasses()) {
            Instance* data=vm->instance(get(g,"DrinkData"));
            const bool on=want>=0 && data && num(data,"DrinkID")==want;
            const bool was=g->values.count("@hovered") && truth(g->values["@hovered"]);
            if (on==was) continue;
            g->values["@hovered"]=makeBool(on);
            cursorOver(g,on);
        }
    };
    auto onBoard=[this,handler]()->std::vector<Instance*> {
        std::vector<Instance*> out;
        Instance* h=handler();
        const Value* l=h ? vm->get(h,"GlassesOnBoard") : nullptr;
        if (l) for (auto& g:l->items) if (Instance* i=vm->instance(g)) out.push_back(i);
        return out;
    };
    // CanUseTrick(Item, out Reason) (x64 0x144DED770, R029). Reasons in check order: 1 no item;
    // 2 not bCanSelect; 7 bIsSealed; 8 bRequiresUnopenedGlass and glasses on the board but none
    // unopened (0x144DEEE70, read as (glasses, unopened): assumption); 3 the player's
    // AlcoholCurrent below the required alcohol; 4 and 5 need unreflected flags of the subsystem
    // (+0x478, +0x480), taken as clear; 6 a later trick of the turn (+0x484 > 0) costs more coins
    // than held. bCanSelect is not written in the card assets: the C++ default is taken as true
    // (assumption: otherwise the commonest card could never be played).
    auto trickRefusal=[this,sub,ref,num,get,statusOf,onBoard,requiredAlcohol,coins,trickCost](Instance* card) -> std::int64_t {
        if (!card) return 1;
        const Value& selectable=get(card,"bCanSelect");
        if (selectable.kind!=Kind::unknown && !truth(selectable)) return 2;
        if (truth(get(card,"bIsSealed"))) return 7;
        if (truth(get(card,"bRequiresUnopenedGlass"))) {
            auto gl=onBoard();
            const auto closed=std::count_if(gl.begin(),gl.end(),[&](Instance* g) { return !truth(get(g,"bIsOpenedToPlayer")); });
            if (!gl.empty() && closed==0) return 8;
        }
        Instance* player=statusOf(ref(sub(),"Player"));
        if (player && num(player,"AlcoholCurrent")<requiredAlcohol(card,player)) return 3;
        const std::int64_t restricted=famSkillRestrictionRefusal(sub(),card); // famskill
        if (restricted) return restricted;
        const std::int64_t cost=famSkillTrickUseCoinCost(sub()); // famskill
        if (cost>0 && integer(coins())<cost) return 6;
        return 0;
    };
    m.natives["BCS_MainGameSubsystem.CanUseTrick"]=[this,trickRefusal](Call& call) {
        const std::int64_t why=trickRefusal(vm->instance(arg(call,0)));
        if (vm->trace && why) vm->trace("trick refused, reason "+std::to_string(why));
        Value r=makeInt(why);
        r.kind=Kind::byte;
        assign(out(call,1),r);
        call.result=makeBool(why==0);
    };
    // HasUnopenedGlass: a glass on the board not opened to the player.
    m.natives["BCS_MainGameSubsystem.HasUnopenedGlass"]=[onBoard,get](Call& call) {
        bool any=false;
        for (Instance* g:onBoard()) any|=!truth(get(g,"bIsOpenedToPlayer"));
        call.result=makeBool(any);
    };
    // NotifyTrickUsed(Item) (x64 0x144DF2CA0, R029): false when CanUseTrick refuses. Otherwise
    // FirstUsedTrickSkillItemID (+0x48C) is set on the first trick, the ReactionScript of the
    // ActiveSkill entry of SkillDataMap becomes PendingTrickReactionScript (+0x578) and true is
    // returned. Not reproduced: the dialogue join point "NextTrick" (0x144DF3580), the rank map
    // (+0x328), the cost of the next trick (+0x568) and the bookkeeping of 0x144DFABB0; the turn
    // counter +0x484 is kept as @tricksThisTurn (assumption: 0x144DFABB0 increments it).
    m.natives["BCS_MainGameSubsystem.NotifyTrickUsed"]=[this,sub,num,ref,statusOf,trickRefusal](Call& call) {
        Instance* card=vm->instance(arg(call,0));
        call.result=makeBool(false);
        if (trickRefusal(card)!=0) return;
        Instance* s=sub();
        if (num(s,"FirstUsedTrickSkillItemID")==-1 || !vm->get(s,"FirstUsedTrickSkillItemID")) set(s,"FirstUsedTrickSkillItemID",makeInt(num(card,"SkillItemID")));
        {
            // pg: used trick IDs of this round (MainGameSubsystem +0x2E0, read by the KeyItemSpit
            // condition and WaitPickKeyItems; r035_keys.md 2.5).
            Value& used=s->values["@usedTrickSkillIDs"];
            if (used.kind!=Kind::array) { used=list({}); used.name="@usedTrickSkillIDs"; }
            used.items.push_back(makeInt(num(card,"SkillItemID")));
        }
        Value script=makeObject(nullptr);
        if (const Value* map=vm->get(card,"SkillDataMap"))
            for (auto& e:map->items) if (e.items.size()==2 && integer(e.items[0])==1)
                if (const Value* r=e.items[1].field("ReactionScript")) script=*r;
        script.name="PendingTrickReactionScript";
        s->values["PendingTrickReactionScript"]=script;
        // Rank of the use (+0x580; by trick ID in +0x328): argument TrickRank of its scripts.
        const std::int64_t rank=trickEffectiveRank(card,statusOf(ref(sub(),"Player")));
        set(s,"@pendingTrickRank",makeInt(rank));
        {
            Value& ranks=s->values["@usedTrickRanks"];
            if (ranks.kind!=Kind::map) { ranks=Value{}; ranks.kind=Kind::map; ranks.name="@usedTrickRanks"; }
            bool known=false;
            for (auto& e:ranks.items) if (integer(e.items[0])==num(card,"SkillItemID")) { e.items[1]=makeInt(rank); known=true; }
            if (!known) {
                Value pair;
                pair.kind=Kind::structure;
                pair.items={makeInt(num(card,"SkillItemID")),makeInt(rank)};
                ranks.items.push_back(std::move(pair));
            }
        }
        set(s,"@tricksThisTurn",makeInt(num(s,"@tricksThisTurn")+1));
        if (vm->trace) vm->trace("trick used "+std::to_string(num(card,"SkillItemID")));
        call.result=makeBool(true);
    };
    // PlayPendingTrickReaction (x64 0x144DF4160): with a pending reaction script, it is run (join
    // point "JoinPoint", 0x144DF68C0) and returned; the pending script is cleared (assumption: the
    // queue of +0x5A8 of later reactions is not reproduced). Otherwise null.
    m.natives["BCS_MainGameSubsystem.PlayPendingTrickReaction"]=[this,sub](Call& call) {
        Instance* s=sub();
        Value script=s->values.count("PendingTrickReactionScript") ? s->values["PendingTrickReactionScript"] : makeObject(nullptr);
        const int k=vm->resolve(script);
        s->values["PendingTrickReactionScript"]=makeObject(nullptr);
        call.result=makeObject(nullptr);
        if (k<0) return;
        if (vm->trace) vm->trace("trick reaction "+vm->objects.all[std::size_t(k)].name);
        call.result=makeObject(chobi->start(k,Chobi::intArg("TrickRank",integer(*vm->get(s,"@pendingTrickRank")))));
    };
    // GetSkillDescriptionMain(SkillData, Rank) (x64 exec 0x144D21120 → 0x144DD0180 → 0x144DCFF10):
    // the rank limited to 0..3, then lowered to the first rank present in RankDataMap; its
    // SkillDescriptionMain (BCS_SkillRankData +0x10). Empty text without any (R033).
    m.natives["BCS_SkillDataFunctionLibrary.GetSkillDescriptionMain"]=[this](Call& call) {
        call.result=Value{};
        call.result.kind=Kind::text;
        const Value* data=trickRankData(arg(call,0),integer(arg(call,1)));
        if (const Value* d=data ? data->field("SkillDescriptionMain") : nullptr) { call.result=*d; call.result.name.clear(); }
    };
    // ActiveSkills(Avatar, SkillType) (x64 0x144DCF300): the rank of the card (0x144DCE980) picks
    // RankDataMap of the SkillDataMap entry of the type; its SkillEffects run (0x144DCF350) as
    // copies of the instanced effect objects with Owner = the avatar and OwnerSkillItem = the
    // card. Those with bActivateAfterSkillMovie wait for Bacchus.Event.Skill.Movie.End (the body
    // waits for that tag). Rank: 0x144DCE980 starts from the rank unlocked in the progress
    // (0x144E0B860) and lowers it while the player's alcohol is below the rank threshold.
    m.natives["BCS_SkillItemDataAsset.ActiveSkills"]=[this,sub,get,ref,statusOf](Call& call) {
        call.result=makeBool(false);
        Instance* card=call.self;
        const Value* map=card ? vm->get(card,"SkillDataMap") : nullptr;
        if (!map) return;
        const std::int64_t type=integer(arg(call,1)), rank=trickEffectiveRank(card,statusOf(ref(sub(),"Player")));
        // Owner: the avatar of the state ability. Our state abilities run on the director, which has
        // no DrinkerStatus, while the effects use Owner->DrinkerStatus (AddAlcoholMax); the cards
        // are the player's, so the player's drinker stands in (assumption, DECISIONS 73).
        Value owner=arg(call,0);
        if (Instance* avatar=vm->instance(owner); !avatar || !vm->isA(avatar,"BCS_Drinker")) {
            owner=get(sub(),"Player");
            owner.name.clear();
        }
        for (auto& e:map->items) {
            if (e.items.size()!=2 || integer(e.items[0])!=type) continue;
            const Value* data=trickRankData(e.items[1],rank);
            const Value* effects=data ? data->field("SkillEffects") : nullptr;
            if (!effects) continue;
            for (auto& ev:effects->items) {
                const int k=vm->resolve(ev);
                if (k<0) continue;
                const auto& ob=vm->objects.all[std::size_t(k)];
                if (ob.classObject<0) continue;
                Instance* fx=make(k,ob.classObject,vm->objects.all[std::size_t(ob.classObject)].name);
                set(fx,"Owner",owner);
                set(fx,"OwnerSkillItem",makeObject(card));
                call.result=makeBool(true);
                const Value* late=vm->get(fx,"bActivateAfterSkillMovie");
                if (late && truth(*late)) { afterSkillMovie.push_back(fx); continue; }
                if (vm->trace) {
                    Instance* own=vm->instance(owner);
                    vm->trace("skill effect "+fx->cls+" rank "+std::to_string(rank)+" owner "+(own ? own->cls : std::string("none")));
                }
                vm->event(fx,"Activate");
            }
        }
    };
    // Trick movie fades (maingame_trickfade.cpp). CollapseWidgetWhenBlack(Context, Widget) (x64
    // 0x144DFD560) collapses the widget at once when no fade is running, otherwise when the fade
    // reaches black; FadeOutFrame(Frame) (0x144E6D580) collapses the frame unless it can fade out
    // (0x144E6E830; here at once). RequestTrickMovieFadeIn(Context, Phase) opens the black.
    auto collapse=[this](Instance* w) {
        if (!w) return;
        auto it=vm->natives.find("Widget.SetVisibility");
        if (it==vm->natives.end()) return;
        Value vis=makeInt(1);
        vis.kind=Kind::byte;
        std::vector<Value*> a{&vis};
        Value r;
        const std::string name="SetVisibility", key="Widget.SetVisibility";
        Call c{*vm,w,a,r,name,&key};
        it->second(c);
    };
    m.natives["BCS_TrickMovieFadeSubsystem.CollapseWidgetWhenBlack"]=[this,collapse](Call& call) {
        Instance* w=vm->instance(arg(call,1));
        if (!trickFadeCollapses(w)) collapse(w);
    };
    m.natives["BCS_HandCardsWidget.FadeOutFrame"]=[this,collapse](Call& call) { collapse(vm->instance(arg(call,0))); };
    m.natives["BCS_TrickMovieFadeSubsystem.RequestTrickMovieFadeIn"]=[this](Call& call) { trickFadeIn(arg(call,1).s); };
    // StartSkillScript of WB_MainGame_RunSkill: runs its SkillScript (CS_Trick_*) over the movie
    // (assumption from the name and the property set by SelectTrickCard; x64 not read).
    m.natives["BCS_RunSkillWidget.StartSkillScript"]=[this](Call& call) {
        const Value* s=call.self ? vm->get(call.self,"SkillScript") : nullptr;
        const int k=s ? vm->resolve(*s) : -1;
        if (k<0) return;
        // Its arguments (+0x3A0 of the widget) carry the rank of the trick that owns the script.
        std::int64_t rank=0;
        Instance* game=vm->wrap(std::string("BCS_MainGameSubsystem"));
        Instance* player=vm->instance(*vm->get(game,"Player"));
        for (std::size_t i=0;i<vm->objects.all.size();++i) {
            const Value* map=vm->objects.all[i].cls=="BCS_SkillItemDataAsset" ? vm->objects.property(int(i),"SkillDataMap") : nullptr;
            bool owner=false;
            if (map) for (auto& e:map->items) if (e.items.size()==2)
                if (const Value* own=e.items[1].field("SkillScript")) owner|=vm->resolve(*own)==k;
            if (!owner) continue;
            Value item;
            item.kind=Kind::object;
            item.object=int(i);
            rank=trickEffectiveRank(vm->instance(item),player ? vm->instance(*vm->get(player,"DrinkerStatus")) : nullptr);
            break;
        }
        chobi->start(k,Chobi::intArg("TrickRank",rank));
    };
    // Base of the skill effects (BCS_InstancedObject/BCS_SkillEffect): Activate and OnEnd keep no
    // state here.
    m.natives["BCS_InstancedObject.Activate"]=[](Call&) {};
    m.natives["BCS_SkillEffect.OnEnd"]=[](Call&) {};
    // The glass furthest to the left or right, or the one in the centre.
    auto byOffset=[this,onBoard,get](int side)->Instance* {
        Instance* best=nullptr;
        double bo=0;
        for (Instance* g:onBoard()) {
            const double o=number(get(g,"@offset"));
            if (side==0 ? std::fabs(o)<1e-4 : side<0 ? (o<-1e-4 && (!best || o<bo)) : (o>1e-4 && (!best || o>bo))) { best=g; bo=o; }
        }
        return best;
    };
    // Shuffle(bArrange) (x64 0x144DC6C00): the glasses are closed unless a card keeps them all open,
    // their contents (DrinkData, PlacedBy, known to player, known to bartender) are permuted at
    // random (Fisher-Yates), then a card may open the glass in the centre (R086). The glasses keep
    // their places; bArrange puts them on the slots in the order of the list again.
    m.natives["BCS_GlassPlacementHandler.Shuffle"]=[this,handler,onBoard,byOffset,get](Call& call) {
        auto gl=onBoard();
        struct C { Value drink, placed, player, bartender; };
        std::vector<C> c;
        const bool allOpen=hasTag("Bacchus.SkillEffect.Glass.All.Alcohol.Open");
        for (Instance* g:gl) {
            if (!allOpen && !vm->event(g,"CloseFromPlayer")) set(g,"bIsOpenedToPlayer",makeBool(false));
            c.push_back({get(g,"DrinkData"),get(g,"PlacedBy"),get(g,"bIsKnownToPlayer"),get(g,"bIsKnownToBartender")});
        }
        for (std::size_t k=c.size();k>1;--k) std::swap(c[k-1],c[random(std::uint32_t(k))]);
        for (std::size_t k=0;k<gl.size();++k) {
            set(gl[k],"DrinkData",c[k].drink);
            set(gl[k],"PlacedBy",c[k].placed);
            set(gl[k],"bIsKnownToPlayer",c[k].player);
            set(gl[k],"bIsKnownToBartender",c[k].bartender);
            vm->event(gl[k],"Update Text");
            if (truth(arg(call,0))) {
                const std::int64_t n=std::int64_t(k+1)/2;
                set(gl[k],"@offset",makeInt(k%2 ? n : -n));
                placeGlass(gl[k],handler());
            }
        }
        if (hasTag("Bacchus.SkillEffect.Glass.Center.Alcohol.Open"))
            if (Instance* g=byOffset(0)) vm->event(g,"OpenToPlayer",{makeBool(false),makeObject(nullptr)});
        if (vm->trace) vm->trace("glasses shuffled "+std::to_string(gl.size()));
    };
    // TakeSelectedGlass(Drinker, out EffectToDrink): the first glass selected by the drinker leaves
    // the board and is destroyed; its drink is returned.
    m.natives["BCS_GlassPlacementHandler.TakeSelectedGlass"]=[this,handler,get](Call& call) {
        Instance* h=handler();
        Instance* who=vm->instance(arg(call,0));
        Value* l=h ? vm->get(h,"GlassesOnBoard") : nullptr;
        if (!l || !who) return;
        for (std::size_t k=0;k<l->items.size();++k) {
            Instance* g=vm->instance(l->items[k]);
            if (!g || vm->instance(get(g,"SelectedBy"))!=who) continue;
            assign(out(call,1),get(g,"EffectToDrink"));
            call.result=get(g,"DrinkData");
            call.result.name.clear();
            l->items.erase(l->items.begin()+std::ptrdiff_t(k));
            destroy(g);
            return;
        }
    };
    m.natives["BCS_GlassPlacementHandler.GetGlassLeft"]=[byOffset](Call& call) { call.result=makeObject(byOffset(-1)); };
    m.natives["BCS_GlassPlacementHandler.GetGlassRight"]=[byOffset](Call& call) { call.result=makeObject(byOffset(1)); };
    m.natives["BCS_GlassPlacementHandler.GetGlassCenter"]=[byOffset](Call& call) { call.result=makeObject(byOffset(0)); };
    // GetGlassLocationOffset(Glass): slot x SpawnLocationOffset.
    m.natives["BCS_GlassPlacementHandler.GetGlassLocationOffset"]=[this,handler,get](Call& call) {
        Instance* g=vm->instance(arg(call,0));
        const double o=g ? number(get(g,"@offset")) : 0;
        Value v=get(handler(),"SpawnLocationOffset");
        if (v.kind!=Kind::structure) { v=Value{}; v.kind=Kind::structure; v.type="Vector"; for (const char* n:{"X","Y","Z"}) { Value f=makeFloat(0); f.name=n; v.items.push_back(f); } }
        for (auto& f:v.items) f=[&]{ Value x=makeFloat(number(f)*o); x.name=f.name; return x; }();
        v.name.clear();
        call.result=v;
    };
    m.natives["BCS_GlassPlacementHandler.IsSelectedByPlayerAndBartender"]=[this,onBoard,get](Call& call) {
        int n=0;
        for (Instance* g:onBoard()) if (vm->instance(get(g,"SelectedBy"))) ++n;
        call.result=makeBool(n>=2);
    };
    m.natives["BCS_GlassPlacementHandler.RemoveGlassFromBoard"]=[this,handler](Call& call) {
        Instance* g=vm->instance(arg(call,0));
        Value* l=handler() ? vm->get(handler(),"GlassesOnBoard") : nullptr;
        if (l) l->items.erase(std::remove_if(l->items.begin(),l->items.end(),[&](const Value& v) { return vm->instance(v)==g; }),l->items.end());
        destroy(g);
    };
    m.natives["BCS_GlassPlacementHandler.Reset"]=[this,handler](Call&) {
        Instance* h=handler();
        if (!h) return;
        Value* l=vm->get(h,"GlassesOnBoard");
        for (auto& v:l->items) if (Instance* g=vm->instance(v)) destroy(g);
        l->items.clear();
    };
    // BCS_Glass: Select(Selector) sets SelectedBy and broadcasts OnSelected(Glass); OpenToPlayer
    // marks it opened and known to the player.
    m.natives["BCS_Glass.Select"]=[this](Call& call) {
        if (!call.self) return;
        set(call.self,"SelectedBy",arg(call,0));
        if (vm->trace) vm->trace("glass selected by "+(vm->instance(arg(call,0)) ? vm->instance(arg(call,0))->cls : std::string("none")));
        auto it=call.self->values.find("OnSelected");
        if (it!=call.self->values.end()) { Value g=makeObject(call.self); const Value d=it->second; vm->broadcast(d,{&g}); }
    };
    m.natives["BCS_Glass.Deselect"]=[](Call& call) { if (call.self) set(call.self,"SelectedBy",makeObject(nullptr)); };
    m.natives["BCS_Glass.OpenToPlayer"]=[](Call& call) {
        if (!call.self) return;
        set(call.self,"bIsOpenedToPlayer",makeBool(true));
        set(call.self,"bIsKnownToPlayer",makeBool(true));
    };
    m.natives["BCS_Glass.CloseFromPlayer"]=[](Call& call) { if (call.self) set(call.self,"bIsOpenedToPlayer",makeBool(false)); };
    m.natives["BCS_Glass.IsSelectedByDrinker"]=[this,get](Call& call) { call.result=makeBool(call.self && vm->instance(get(call.self,"SelectedBy"))); };
    // HasGlassLabel: GlassLabel (FText) set and not empty; an unset value is Kind::unknown, which
    // vm::string turns into "0" (r035_draw.md: labels then shrank the glass numbers to 0.6).
    m.natives["BCS_Glass.HasGlassLabel"]=[this,get](Call& call) {
        const Value v=call.self ? get(call.self,"GlassLabel") : Value{};
        const bool text=v.kind==Kind::text || v.kind==Kind::str || v.kind==Kind::name;
        call.result=makeBool(text && !string(vm->objects,v).empty() && v.s!="None");
    };

    // ---- Drinking (BCS_DrinkerStatusComponent) --------------------------------------------------
    // Percent = Current / Max; AlcoholState: > 0.6 -> 2, > 0.2 -> 1, else 0 (x64).
    // 0x144DAB010: AlcoholPrevious is the value before, or the new one when the change is not to be
    // shown as a step; the percent never passes 1.
    auto update=[this,get,num](Instance* s,std::int64_t cur,bool animated) {
        cur=std::max<std::int64_t>(0,cur);
        set(s,"AlcoholPrevious",makeInt(animated ? num(s,"AlcoholCurrent") : cur));
        set(s,"AlcoholCurrent",makeInt(cur));
        const std::int64_t mx=num(s,"AlcoholMax");
        const double p=mx>0 ? std::min(1.0,double(cur)/double(mx)) : 0;
        set(s,"AlcoholCurrentPercent",makeFloat(p));
        Value st=makeInt(p>0.6 ? 2 : p>0.2 ? 1 : 0);
        st.kind=Kind::byte;
        set(s,"AlcoholState",st);
        auto it=s->values.find("OnUpdatedAlcohol");
        if (it!=s->values.end()) { Value owner=makeObject(s->outer); const Value d=it->second; vm->broadcast(d,{&owner}); }
        (void)get;
    };
    // Per drink: clamp(trunc(Alcohol x Multiplier), -99, 99) -> FinalAlcohol (= ResultAlcohol
    // without result modifiers); the sum moves AlcoholCurrent (not below 0), TotalTP gains the TP
    // (0..3); Strong when the sum >= 5; busted when Current >= Max (x64 0x144DA9EE0).
    auto drinkSum=[this,get](const Value& drinks,const Value& effects,bool write,std::int64_t* tp) {
        std::int64_t sum=0;
        for (std::size_t k=0;k<drinks.items.size();++k) {
            Instance* d=vm->instance(drinks.items[k]);
            if (!d) continue;
            double mult=1;
            if (k<effects.items.size()) if (const Value* m=effects.items[k].field("Multiplier")) mult=number(*m);
            const std::int64_t v=std::max<std::int64_t>(-99,std::min<std::int64_t>(99,std::int64_t(std::trunc(double(integer(get(d,"Alcohol")))*mult))));
            if (write) { set(d,"FinalAlcohol",makeInt(v)); set(d,"ResultAlcohol",makeInt(v)); }
            if (tp) *tp+=integer(get(d,"TP"));
            sum+=v;
        }
        return sum;
    };
    // AddRunAlcoholConsumed (0x144E05B50): the run counter of the progress grows by delta > 0, up to
    // INT32_MAX. The drinker status adds what the player drank (0x144DA9AE0, only for an owner of
    // class BCS_Drinker_Player): from Drink and AddCurrentAlcohol (r035_xpcode.md 4.1). The counter
    // is the XP of the run, given by WB_GameOver: AddBattleXP(GetRunAlcoholConsumed()).
    auto addRunConsumed=[this,progress,num](std::int64_t delta) {
        if (delta<=0) return;
        Instance* p=progress();
        set(p,"CurrentRunAlcoholConsumed",makeInt(std::min<std::int64_t>(2147483647,num(p,"CurrentRunAlcoholConsumed")+delta)));
    };
    m.natives["BCS_PlayerProgressSubsystem.AddRunAlcoholConsumed"]=[addRunConsumed](Call& call) { addRunConsumed(integer(arg(call,0))); };
    auto playerDrank=[this,addRunConsumed](Instance* status,std::int64_t delta) {
        if (status && status->outer && vm->isA(status->outer,"BCS_Drinker_Player")) addRunConsumed(delta);
    };
    m.natives["BCS_DrinkerStatusComponent.Drink"]=[this,get,num,update,drinkSum,playerDrank](Call& call) {
        Instance* s=call.self;
        if (!s) return;
        std::int64_t tp=0;
        const std::int64_t sum=drinkResultEffects(s,arg(call,0),drinkSum(arg(call,0),arg(call,1),true,&tp),true);   // maingame_effects.cpp
        Value power=makeInt(sum>=5 ? 1 : 0);
        power.kind=Kind::byte;
        set(s,"LastDrinkAlcoholPower",power);
        set(s,"@lastDrinks",arg(call,0));
        update(s,num(s,"AlcoholCurrent")+sum,true);
        if (sum>0) { set(s,"TotalAlcoholConsumed",makeInt(num(s,"TotalAlcoholConsumed")+sum)); playerDrank(s,sum); }
        set(s,"TotalTP",makeInt(std::max<std::int64_t>(0,std::min<std::int64_t>(3,num(s,"TotalTP")+tp))));
        auto fire=[&](const char* n,std::vector<Value> a) {
            auto it=s->values.find(n);
            if (it==s->values.end()) return;
            std::vector<Value*> refs;
            for (auto& v:a) refs.push_back(&v);
            const Value d=it->second;
            vm->broadcast(d,refs);
        };
        fire("OnUpdatedTotalTP",{makeInt(num(s,"TotalTP"))});
        fire("OnDrinked",{});
        fire("OnUpdatedAlcoholByDrink",{makeInt(num(s,"AlcoholCurrent")),makeInt(sum)});
        const bool busted=num(s,"AlcoholCurrent")>=num(s,"AlcoholMax");
        if (vm->trace) vm->trace("drink "+std::to_string(sum)+" -> "+std::to_string(num(s,"AlcoholCurrent"))+"/"+std::to_string(num(s,"AlcoholMax"))+(busted ? " busted" : ""));
        if (busted) { set(s,"bBusted",makeBool(true)); fire("OnBusted",{makeObject(s->outer)}); }
        call.result=makeBool(!busted);
    };
    m.natives["BCS_DrinkerStatusComponent.WouldBustOnDrink"]=[this,num,drinkSum](Call& call) {
        Instance* s=call.self;
        const std::int64_t sum=drinkResultEffects(s,arg(call,0),drinkSum(arg(call,0),arg(call,1),false,nullptr),false);
        call.result=makeBool(s && std::max<std::int64_t>(0,num(s,"AlcoholCurrent")+sum)>=num(s,"AlcoholMax"));
    };
    m.natives["BCS_DrinkerStatusComponent.SetCurrentAlcohol"]=[update](Call& call) { if (call.self) update(call.self,integer(arg(call,0)),truth(arg(call,1))); };
    m.natives["BCS_DrinkerStatusComponent.AddCurrentAlcohol"]=[update,num,playerDrank](Call& call) {
        if (!call.self) return;
        const std::int64_t d=integer(arg(call,0));
        if (d>0) { set(call.self,"TotalAlcoholConsumed",makeInt(num(call.self,"TotalAlcoholConsumed")+d)); playerDrank(call.self,d); }
        update(call.self,num(call.self,"AlcoholCurrent")+d,true);
    };
    m.natives["BCS_DrinkerStatusComponent.SetAlcoholMax"]=[this,num](Call& call) {
        Instance* s=call.self;
        if (!s) return;
        set(s,"AlcoholMax",makeInt(std::max<std::int64_t>(0,integer(arg(call,0)))));
        const std::int64_t mx=num(s,"AlcoholMax");
        set(s,"AlcoholCurrentPercent",makeFloat(mx>0 ? std::min(1.0,double(num(s,"AlcoholCurrent"))/double(mx)) : 0));
        auto it=s->values.find("OnUpdatedAlcoholMax");
        if (it!=s->values.end()) { Value owner=makeObject(s->outer); const Value d=it->second; vm->broadcast(d,{&owner}); }
        if (vm->trace) vm->trace("alcohol max "+std::to_string(mx));
    };
    // AddAlcoholMax(Delta) (x64 0x144CF6A20 -> 0x144DA9870): SetAlcoholMax(AlcoholMax + Delta); for
    // the player's status (0x144DAAB00) the progress's PersistentAlcoholMaxBonus (+0x240) grows by
    // Delta (0x144E05540, int clamp) and the max becomes GetAlcoholMax (0x144E0A1F0) less the main
    // game's field +0x644, not below 0 (0x144DF17E0). +0x644 is not reflected and not read yet: 0
    // (assumption, "@alcoholMaxPenalty").
    m.natives["BCS_DrinkerStatusComponent.AddAlcoholMax"]=[this,num,sub,progress,effectiveAlcoholMax](Call& call) {
        Instance* s=call.self;
        if (!s) return;
        auto setMax=[this](Instance* st,std::int64_t v) {
            auto it=vm->natives.find("BCS_DrinkerStatusComponent.SetAlcoholMax");
            if (it==vm->natives.end()) return;
            Value a=makeInt(v), r;
            std::vector<Value*> args{&a};
            const std::string key=it->first;
            Call c{*vm,st,args,r,"SetAlcoholMax",&key};
            it->second(c);
        };
        const std::int64_t d=integer(arg(call,0));
        setMax(s,num(s,"AlcoholMax")+d);
        if (!s->outer || !vm->isA(s->outer,"BCS_Drinker_Player")) return;
        Instance* p=progress();
        const std::int64_t bonus=std::max<std::int64_t>(INT32_MIN,std::min<std::int64_t>(INT32_MAX,num(p,"PersistentAlcoholMaxBonus")+d));
        set(p,"PersistentAlcoholMaxBonus",makeInt(bonus));
        const std::int64_t mx=std::max<std::int64_t>(0,effectiveAlcoholMax()-num(sub(),"@alcoholMaxPenalty"));
        setMax(s,mx);
    };
    m.natives["BCS_DrinkerStatusComponent.GetAlcoholPercent"]=[get](Call& call) { call.result=makeFloat(call.self ? number(get(call.self,"AlcoholCurrentPercent")) : 0); };
    m.natives["BCS_DrinkerStatusComponent.SetTotalTP"]=[](Call& call) { if (call.self) set(call.self,"TotalTP",makeInt(integer(arg(call,0)))); };
    // GetLastDrink: BCS_DrinkDataList{Drinks} of the last Drink call.
    m.natives["BCS_DrinkerStatusComponent.GetLastDrink"]=[get](Call& call) {
        Value v;
        v.kind=Kind::structure;
        v.type="BCS_DrinkDataList";
        Value d=call.self ? get(call.self,"@lastDrinks") : Value{};
        d.kind=Kind::array;
        d.name="Drinks";
        v.items.push_back(d);
        call.result=v;
    };
    // Reset: drinkers sober and not busted (AlcoholMax of the player: the progress subsystem's
    // GetAlcoholMax, R025; how the original passes it to the status is not read), glasses and
    // deck cleared, turn 0.
    m.natives["BCS_MainGameSubsystem.Reset"]=[this,sub,statusOf,get,num,update,effectiveAlcoholMax](Call&) {
        Instance* s=sub();
        for (const char* who:{"Player","Bartender"}) if (Instance* d=vm->instance(get(s,who))) if (Instance* st=statusOf(d)) {
            st->outer=d;
            set(st,"bBusted",makeBool(false));
            set(st,"TotalTP",makeInt(0));
            if (!std::string(who).compare("Player")) {
                std::int64_t mx=effectiveAlcoholMax();
                // Diagnostics only (R025): PV_PLAYER_ALCOHOL_MAX lowers the player's limit to
                // reach the bust branch in a short run of check_ui.
                if (const char* e=std::getenv("PV_PLAYER_ALCOHOL_MAX")) { mx=std::max(1,std::atoi(e)); if (vm->trace) vm->trace("diagnostic player AlcoholMax "+std::to_string(mx)); }
                set(st,"AlcoholMax",makeInt(mx));
            }
            update(st,0,false);
        }
        if (Instance* h=vm->instance(get(s,"GlassPlacementHandler"))) {
            Value* l=vm->get(h,"GlassesOnBoard");
            for (auto& v:l->items) if (Instance* g=vm->instance(v)) destroy(g);
            l->items.clear();
            l->kind=Kind::array;
        }
        for (const char* n:{"DrinkDeck","PlayerDrinkHand","PlayerDrinksPlayedThisRound"}) set(s,n,list({}));
        // pg: BCS_MainGameSubsystem.Reset (x64 0x144DF57D0, r031_reset.md 4.1): the round's trick
        // state is cleared: FirstUsedTrickSkillItemID (+0x48C) = -1, 0x2E0 = used trick IDs empty.
        set(s,"FirstUsedTrickSkillItemID",makeInt(-1));
        set(s,"@tricksThisTurn",makeInt(0));
        {
            Value used=list({});
            used.name="@usedTrickSkillIDs";
            s->values["@usedTrickSkillIDs"]=std::move(used);
        }
        if (auto ti=s->values.find("OnTrickUseConditionChanged"); ti!=s->values.end()) vm->broadcast(ti->second);
        set(s,"CurrentTurn",makeInt(0));
        auto it=s->values.find("OnChangedCurrentTurn");
        if (it!=s->values.end()) vm->broadcast(it->second);
    };
}
}

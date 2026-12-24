// Script conditions of the battle and of the search that depend on the run (R083), and the native
// functions of the same rules: LP, overkill, Fam's retreat, sealed defeat, the script a trick plays
// after the cheers. Rules read from the x64 code of 1.0.2 (addresses at each rule, DECISIONS 148).
#include "core/maingame.hpp"
#include <algorithm>
#include <string>
#include <vector>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::io::Kind;
namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }
bool known(const Value* v) { return v && v->kind!=Kind::unknown; }
}

void MainGame::attachConditions() {
    Machine& m=*vm;
    auto sub=[this] { return vm->wrap(std::string("BCS_MainGameSubsystem")); };
    auto progress=[this] { return vm->wrap(std::string("BCS_PlayerProgressSubsystem")); };
    auto rule=[this,sub] { Instance* s=sub(); return s ? vm->instance(*vm->get(s,"MainGameRule")) : nullptr; };
    auto num=[this](Instance* i,const char* n,std::int64_t otherwise=0) {
        const Value* v=i ? vm->get(i,n) : nullptr;
        return known(v) ? integer(*v) : otherwise;
    };
    auto flag=[](Instance* i,const char* n) {
        if (!i) return false;
        auto it=i->values.find(n);
        return it!=i->values.end() && truth(it->second);
    };
    auto statusOf=[this,sub](const char* who) -> Instance* {
        Instance* s=sub();
        Instance* d=s ? vm->instance(*vm->get(s,who)) : nullptr;
        return d ? vm->instance(*vm->get(d,"DrinkerStatus")) : nullptr;
    };
    auto field=[this](int object,const char* n) {
        const Value* v=vm->objects.property(object,n);
        return known(v) ? integer(*v) : std::int64_t(0);
    };
    // ECBS_CompareOp: == != < <= > >=.
    auto compare=[field](int object,std::int64_t a) {
        const std::int64_t b=field(object,"Value");
        switch (field(object,"Op")) {
        case 0: return a==b;
        case 1: return a!=b;
        case 2: return a<b;
        case 3: return a<=b;
        case 4: return a>b;
        case 5: return a>=b;
        default: return false;
        }
    };
    auto margin=[rule,num] { return std::max<std::int64_t>(1,num(rule(),"OverkillAlcoholMargin",10)); };
    auto evaluate=[this](const char* cls) { auto it=chobiConditions.find(cls); return it!=chobiConditions.end() && it->second(-1); };

    // ---- Overkill (x64 0x144DF26B0) -------------------------------------------------------------
    // Fam's excess over the limit (0x144DAA4D0) reaches the margin while the player is not busted.
    auto overkill=[statusOf,num,flag,margin]() {
        Instance* fam=statusOf("Bartender");
        Instance* player=statusOf("Player");
        if (!fam || !player || flag(player,"bBusted")) return false;
        return std::max<std::int64_t>(0,num(fam,"AlcoholCurrent")-num(fam,"AlcoholMax"))>=margin();
    };
    chobiConditions["BCS_ChobiCondition_FamOverkill"]=[overkill](int) { return overkill(); };
    m.natives["BCS_MainGameSubsystem.IsFamOverkill"]=[overkill](Call& c) { c.result=makeBool(overkill()); };

    // The last level of the rule is being played (0x144E0C540).
    auto lastLevel=[this,rule,progress,num] {
        const Value* l=rule() ? vm->get(rule(),"GameLevelDatas") : nullptr;
        const std::int64_t n=l ? std::int64_t(l->items.size()) : 0;
        return n>1 && num(progress(),"CurrentGameLevel",1)==n;
    };
    // Fam retreats to her room (0x144DF7EF0): an overkill from FamRoomRetreatMinGameLevel on, not in
    // the last level, and by FamRoomRetreatTrick when the rule names one (1.0.2 does not).
    chobiConditions["BCS_ChobiCondition_FamRetreatOnWin"]=[this,rule,progress,sub,num,lastLevel,overkill](int) {
        Instance* r=rule();
        if (!r || lastLevel() || num(progress(),"CurrentGameLevel",1)<num(r,"FamRoomRetreatMinGameLevel",3) || !overkill()) return false;
        Instance* trick=vm->instance(*vm->get(r,"FamRoomRetreatTrick"));
        if (!trick) return true;
        const std::int64_t id=num(trick,"SkillItemID");
        return id!=0 && id==num(sub(),"@overkillSkillItemID");
    };

    // ---- LP, turns, retries ---------------------------------------------------------------------
    chobiConditions["BCS_ChobiCondition_RemainLife"]=[progress,num,compare](int object) { return compare(object,num(progress(),"CurrentLP")); };
    chobiConditions["BCS_ChobiCondition_CurrentTurn"]=[sub,num,compare](int object) { return compare(object,num(sub(),"CurrentTurn")+1); };
    // +0x199 of the progress: set by DecreaseLP and MarkStartFromRetry, cleared by the next win.
    chobiConditions["BCS_ChobiCondition_AfterRetry"]=[progress,flag](int) { return flag(progress(),"@afterRetry"); };
    m.natives["BCS_PlayerProgressSubsystem.IsStartFromRetry"]=[progress,flag](Call& c) { c.result=makeBool(flag(progress(),"@afterRetry")); };
    m.natives["BCS_PlayerProgressSubsystem.MarkStartFromRetry"]=[progress](Call&) { set(progress(),"@afterRetry",makeBool(true)); };
    {
        auto decrease=m.natives["BCS_PlayerProgressSubsystem.DecreaseLP"];
        m.natives["BCS_PlayerProgressSubsystem.DecreaseLP"]=[progress,decrease](Call& c) {
            set(progress(),"@afterRetry",makeBool(true));
            if (decrease) decrease(c);
        };
        auto advance=m.natives["BCS_PlayerProgressSubsystem.AdvanceClearedRoundIndex"];
        m.natives["BCS_PlayerProgressSubsystem.AdvanceClearedRoundIndex"]=[progress,advance](Call& c) {
            set(progress(),"@afterRetry",makeBool(false));
            if (advance) advance(c);
        };
    }
    // The player's limit is used up (0x144DF0120 and 0x144DF2830): the self-destruct trick of the
    // rule exists and AlcoholMax is not positive any more.
    auto overuse=[this,rule,statusOf,num] {
        Instance* r=rule();
        Instance* player=statusOf("Player");
        if (!r || !player) return false;
        const Value* trick=vm->get(r,"SelfDestructTrick");
        return trick && (trick->object>=0 || trick->instance || !trick->s.empty()) && num(player,"AlcoholMax",1)<=0;
    };
    chobiConditions["BCS_ChobiCondition_TrickOveruse"]=[overuse](int) { return overuse(); };
    m.natives["BCS_MainGameSubsystem.IsTrickOveruseSelfDestructPending"]=[overuse](Call& c) { c.result=makeBool(overuse()); };

    // ---- Search ---------------------------------------------------------------------------------
    chobiConditions["BCS_ChobiCondition_LoseSearch"]=[this](int) {
        Instance* s=searchSubsystem();
        return s && !truth(*vm->get(s,"bIsEventScene")) && !truth(*vm->get(s,"bIsWon"));
    };
    // A fall on the stairs after the player was overkilled (+0x66B, bustDrinker): TripDeathChance,
    // TripDeathChanceAfterAchieved once its ending is known.
    chobiConditions["BCS_ChobiCondition_TripDeath"]=[this,sub,rule,progress,flag,num](int) {
        Instance* r=rule();
        if (!r || !flag(sub(),"@playerOverkilled")) return false;
        bool achieved=false;
        if (const Value* list=vm->get(progress(),"AchievedEndingIDs"))
            for (auto& e:list->items) achieved|=integer(e)==num(r,"TripDeathEndingID",5);
        const Value* v=vm->get(r,achieved ? "TripDeathChanceAfterAchieved" : "TripDeathChance");
        const double chance=std::max(0.0,std::min(1.0,known(v) ? number(*v) : achieved ? 0.05 : 0.5));
        const double roll=double(vm->random()&0x7fff)/32768.0;
        if (vm->trace) vm->trace("trip death chance "+std::to_string(chance)+" roll "+std::to_string(roll));
        return roll<chance;
    };
    chobiConditions["BCS_ChobiCondition_TipAcquired"]=[this](int object) {
        const Value* id=vm->objects.property(object,"ID");
        return id && !id->s.empty() && tipAcquired(id->s);
    };    // Every soul of EscapeSpecialSouls was acquired (0x144E2EA20 for each).
    chobiConditions["BCS_ChobiCondition_HasEscapeSpecialSoul"]=[this,rule](int) {
        const Value* list=rule() ? vm->get(rule(),"EscapeSpecialSouls") : nullptr;
        if (!list || list->items.empty()) return false;
        const std::vector<Value> souls=list->items;
        const Value* counts=vm->get(soulSub(),"AcquiredSoulCounts");
        const std::vector<Value> owned=counts ? counts->items : std::vector<Value>{};
        for (const Value& soft:souls) {
            Instance* soul=vm->instance(soft);
            const Value* id=soul ? vm->get(soul,"SoulID") : nullptr;
            if (!id || id->s.empty()) return false;
            bool found=false;
            for (auto& pair:owned) found|=pair.items.size()>=2 && pair.items[0].s==id->s && integer(pair.items[1])>0;
            if (!found) return false;
        }
        return true;
    };
    // The night that is about to be recorded completes OneNightEndingCount (0x144E0F100 counts it
    // and starts over at the limit).
    chobiConditions["BCS_ChobiCondition_OneNightEnding"]=[rule,progress,num](int) {
        const std::int64_t need=num(rule(),"OneNightEndingCount",3);
        return need>0 && num(progress(),"@oneNightCount")+1>=need;
    };

    // ---- Sealed defeat of Fam (0x144D9CB20) -----------------------------------------------------
    // Known before the cheers: this drink busts Fam but not the player, and the win ends level 4 or
    // the last level. The Fam then plays the "Final" cheers, drink and result clips.
    auto effectOf=[this](Instance* status,const char* cls) -> Instance* {
        const Value* l=status ? vm->get(status,"DrinkResultEffects") : nullptr;
        if (l) for (auto& v:l->items) if (Instance* e=vm->instance(v)) if (vm->isA(e,cls)) return e;
        return nullptr;
    };
    auto preview=[this](Instance* status,const Value& drinks,const Value& effects) -> std::int64_t {
        const std::string key="BCS_DrinkerStatusComponent.PreviewAlcoholDelta";
        auto it=vm->natives.find(key);
        if (!status || it==vm->natives.end()) return 0;
        Value a=drinks, b=effects, r;
        std::vector<Value*> args{&a,&b};
        Call c{*vm,status,args,r,"PreviewAlcoholDelta",&key};
        it->second(c);
        return integer(r);
    };
    m.natives["BCS_FamDefeatSealedLibrary.UpdateFamDefeatSealedOnCheer"]=[=](Call& c) {
        Instance* fam=statusOf("Bartender");
        Instance* player=statusOf("Player");
        bool sealed=false;
        const bool decisive=evaluate("BCS_ChobiCondition_AdvanceConditionMetOnWin") &&
                            (num(progress(),"CurrentGameLevel",1)==4 || lastLevel());
        if (fam && player && decisive) {
            Instance* give=effectOf(player,"BCS_DrinkResultEffect_GiveDeltaAlcohol");
            if (give) set(give,"DeltaAlcohol",makeInt(0));
            const std::int64_t playerDelta=preview(player,arg(c,1),arg(c,2));
            const std::int64_t famDelta=preview(fam,arg(c,3),arg(c,4));
            std::int64_t given=give ? std::max<std::int64_t>(0,num(give,"DeltaAlcohol")) : 0;
            const std::int64_t now=std::max<std::int64_t>(0,num(fam,"AlcoholCurrent")+famDelta), limit=num(fam,"AlcoholMax");
            const bool overkillOnly=effectOf(fam,"BCS_DrinkResultEffect_OverkillOnly")!=nullptr;
            const bool wasGiven=given>0;
            if (wasGiven && effectOf(fam,"BCS_DrinkResultEffect_InvertAlcohol")) given=-std::min(given,now);
            bool busts;
            if (overkillOnly && give) busts=std::max<std::int64_t>(0,now+given)>=limit+margin();
            else busts=now>=limit || (wasGiven && std::max<std::int64_t>(0,now+given)>=limit+(overkillOnly ? margin() : 0));
            const bool playerBusts=std::max<std::int64_t>(0,num(player,"AlcoholCurrent")+playerDelta)>=num(player,"AlcoholMax");
            sealed=busts && !playerBusts;
        }
        if (fam) set(fam,"@defeatSealed",makeBool(sealed));
        if (vm->trace && sealed) vm->trace("fam defeat sealed on cheer");
        c.result=makeBool(sealed);
    };
    m.natives["BCS_FamDefeatSealedLibrary.IsFamDefeatSealedOnCheer"]=[statusOf,flag](Call& c) { c.result=makeBool(flag(statusOf("Bartender"),"@defeatSealed")); };
    chobiConditions["BCS_ChobiCondition_FamDefeatSealedOnCheer"]=[statusOf,flag](int) { return flag(statusOf("Bartender"),"@defeatSealed"); };
    for (const char* part:{"Cheers","Drink","Result"}) {
        const std::string tag=std::string("Bacchus.Anim.Fam.MainGame.Final")+part;
        m.natives[std::string("BCS_FamDefeatSealedLibrary.GetFinal")+part+"AnimTag"]=[tag](Call& c) {
            Value v;
            v.kind=Kind::structure;
            v.type="GameplayTag";
            Value name;
            name.kind=Kind::name;
            name.name="TagName";
            name.s=tag;
            v.items.push_back(std::move(name));
            c.result=std::move(v);
        };
    }

    // ---- Script of a trick after the cheers (0x144DF4360) ---------------------------------------
    // Once per turn: the first drink effect of the player whose trick has an AfterCheerScript.
    m.natives["BCS_MainGameSubsystem.PlayTrickAfterCheerScript"]=[this,sub,num,statusOf](Call& c) {
        c.result=makeObject(nullptr);
        Instance* s=sub();
        Instance* player=statusOf("Player");
        const std::int64_t turn=num(s,"CurrentTurn");
        if (!player || num(s,"@afterCheerTurn",-1)==turn) return;
        const Value* l=vm->get(player,"DrinkResultEffects");
        const std::vector<Value> effects=l ? l->items : std::vector<Value>{};
        for (const Value& v:effects) {
            Instance* e=vm->instance(v);
            Instance* card=e ? vm->instance(*vm->get(e,"OwnerSkillItem")) : nullptr;
            const Value* map=card ? vm->get(card,"SkillDataMap") : nullptr;
            if (!map) continue;
            for (auto& pair:map->items) {
                if (pair.items.size()!=2 || integer(pair.items[0])!=1) continue;
                const Value* script=pair.items[1].field("AfterCheerScript");
                if (!script) continue;
                const Value found=*script;
                const int k=vm->resolve(found);
                if (k<0) continue;
                set(s,"@afterCheerTurn",makeInt(turn));
                // The rank of its use this round (+0x328), else the one it would work at now.
                std::int64_t rank=-1;
                const std::int64_t id=num(card,"SkillItemID");
                if (const Value* ranks=vm->get(s,"@usedTrickRanks"))
                    for (auto& r:ranks->items) if (r.items.size()==2 && integer(r.items[0])==id) rank=integer(r.items[1]);
                if (rank<0) rank=trickEffectiveRank(card,player);
                if (vm->trace) vm->trace("trick after cheer "+vm->objects.all[std::size_t(k)].name+" rank "+std::to_string(rank));
                c.result=makeObject(chobi->start(k,Chobi::intArg("TrickRank",rank)));
                return;
            }
        }
    };
    m.natives["BCS_MainGameSubsystem.WasTrickAfterCheerScriptPlayedThisTurn"]=[sub,num](Call& c) {
        const std::int64_t at=num(sub(),"@afterCheerTurn",-1);
        c.result=makeBool(at!=-1 && at==num(sub(),"CurrentTurn"));
    };
    {
        auto reset=m.natives["BCS_MainGameSubsystem.Reset"];
        m.natives["BCS_MainGameSubsystem.Reset"]=[sub,statusOf,reset](Call& c) {
            if (reset) reset(c);
            set(sub(),"@afterCheerTurn",makeInt(-1));
            sub()->values.erase("@usedTrickRanks");
            set(sub(),"@playerOverkilled",makeBool(false));
            set(sub(),"@overkillSkillItemID",makeInt(0));
            set(statusOf("Bartender"),"@defeatSealed",makeBool(false));
        };
    }
}
}
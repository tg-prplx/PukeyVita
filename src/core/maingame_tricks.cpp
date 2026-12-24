// Trick cards and what souls change in a round (R078): unlocked tricks, their ranks with the
// alcohol a rank needs, badges of new ranks, and the effects of souls taken before the round.
// Behaviour of the x64 code: effective rank 0x144DCE5F0, required alcohol 0x144DCFFA0 with the
// correction 0x144DCE9D0, unlocked tricks 0x144E0EB50, start of the round 0x144DEBB90 (called by
// StartGamePhase) with 0x144E29B90, end of the round 0x144E2CD30 (EndGamePhase).
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>

namespace pv::game {
using namespace pv::vm;
using pv::io::Kind;
using pv::io::Value;
namespace {
void set(Instance* i,const char* n,Value v) { v.name=n; i->values[n]=std::move(v); }
Value field(const char* n,Value v) { v.name=n; return v; }
std::int64_t num(const Value* v,std::int64_t otherwise=0) { return v && v->kind!=Kind::unknown ? integer(*v) : otherwise; }
// A TMap<int,int> of the progress; -1 without an entry.
std::int64_t mapped(const Value* map,std::int64_t key) {
    if (map) for (auto& e:map->items) if (e.items.size()==2 && integer(e.items[0])==key) return integer(e.items[1]);
    return -1;
}
Value roundTotals(std::int64_t alcohol,std::int64_t change,std::int64_t offset,double coins,Value rates) {
    rates.kind=Kind::map;
    Value v;
    v.kind=Kind::structure;
    v.type="BCS_SoulModifierTotals";
    v.items={field("AlcoholMaxBonus",makeInt(alcohol)),field("FreeChangeCountBonus",makeInt(change)),field("HandLimitBonus",makeInt(0)),
             field("RequiredAlcoholOffset",makeInt(offset)),field("CoinGainedMultiplier",makeFloat(coins)),
             field("SpecialDrinkRateMultipliers",std::move(rates))};
    return v;
}
}
std::int64_t MainGame::trickId(Instance* item) { return item ? num(vm->get(item,"SkillItemID")) : 0; }
// The rank reached in the progress (SkillItemRanks, raised by souls).
std::int64_t MainGame::trickRank(Instance* item) {
    return std::max<std::int64_t>(0,mapped(vm->get(soulProgress(),"SkillItemRanks"),trickId(item)));
}
std::int64_t MainGame::playerAlcoholMax() {
    auto native=vm->natives.find("BCS_PlayerProgressSubsystem.GetAlcoholMax");
    if (native==vm->natives.end()) return 0;
    std::vector<Value*> none;
    Value result;
    Call call{*vm,soulProgress(),none,result,"GetAlcoholMax",&native->first};
    native->second(call);
    return num(&result);
}
// Alcohol that a rank asks for: an entry of RankRequiredAlcohol, each not below the previous one,
// or RequiredAlcohol, which may be relative to AlcoholMax.
std::int64_t MainGame::trickThreshold(Instance* item,std::int64_t alcoholMax,std::int64_t rank) {
    const Value* ranks=vm->get(item,"RankRequiredAlcohol");
    if (!ranks || ranks->items.empty()) {
        const std::int64_t v=num(vm->get(item,"RequiredAlcohol"));
        if (!truth(*vm->get(item,"bRequiredAlcoholIsPercentage"))) return v;
        return alcoholMax>0 ? std::int64_t(std::ceil(double(alcoholMax)*double(v)/100.0)) : 0;
    }
    const bool relative=num(vm->get(item,"RankRequiredAlcoholMode"))==1;
    std::int64_t need=0;
    for (std::int64_t i=0;i<=std::min<std::int64_t>(3,rank);++i) {
        std::int64_t v=integer(ranks->items[std::min(std::size_t(i),ranks->items.size()-1)]);
        if (relative) v=alcoholMax>0 ? std::max<std::int64_t>(0,v+alcoholMax) : 0;
        need=i ? std::max(need,v) : v;
    }
    return need;
}
namespace {
// Diagnostics only (R087): PV_HAND_RANK=0..3, tricks of this rank without a required alcohol.
int testRank() { static const char* const e=std::getenv("PV_HAND_RANK"); return e ? std::atoi(e) : -1; }
}
std::int64_t MainGame::trickRequired(Instance* item,Instance* drinker,std::int64_t rank) {
    if (testRank()>=0) return 0;
    const std::int64_t base=trickThreshold(item,drinker ? num(vm->get(drinker,"AlcoholMax")) : 0,rank);
    std::int64_t v=famSkillAdjustRequiredAlcohol(vm->wrap(std::string("BCS_MainGameSubsystem")),base);
    // RequiredAlcoholOffset of the souls: not for tricks relative to AlcoholMax and not for Fam's.
    const Value* ranks=vm->get(item,"RankRequiredAlcohol");
    const bool relative=ranks && !ranks->items.empty() ? num(vm->get(item,"RankRequiredAlcoholMode"))==1
                                                      : truth(*vm->get(item,"bRequiredAlcoholIsPercentage"));
    if (!relative && !vm->isA(item,"BCS_FamSkillItemDataAsset"))
        if (const Value* totals=vm->get(soulSub(),"ActiveRoundTotals")) v+=num(totals->field("RequiredAlcoholOffset"));
    return std::max<std::int64_t>(0,v);
}
// A trick works at the highest rank whose alcohol the drinker has; the first rank is the floor.
std::int64_t MainGame::trickEffectiveRank(Instance* item,Instance* drinker) {
    if (!item) return 0;
    std::int64_t rank=trickRank(item);
    if (vm->isA(item,"BCS_FamSkillItemDataAsset")) return rank;
    if (testRank()>=0) return testRank();
    rank=std::min<std::int64_t>(3,rank);
    const std::int64_t alcohol=drinker ? num(vm->get(drinker,"AlcoholCurrent")) : 0;
    while (rank>0 && alcohol<trickRequired(item,drinker,rank)) --rank;
    return rank;
}
// RankDataMap entry of a rank, or of the nearest lower one (0x144DCFB80).
const Value* MainGame::trickRankData(const Value& skill,std::int64_t rank) const {
    const Value* ranks=skill.field("RankDataMap");
    if (ranks) for (std::int64_t r=std::max<std::int64_t>(0,std::min<std::int64_t>(3,rank));r>=0;--r)
        for (auto& e:ranks->items) if (e.items.size()==2 && integer(e.items[0])==r) return &e.items[1];
    return nullptr;
}
// A trick is known when an unlocked drink gives it.
bool MainGame::trickUnlocked(Instance* item) {
    const std::int64_t id=trickId(item);
    Instance* progress=soulProgress();
    auto native=vm->natives.find("BCS_PlayerProgressSubsystem.GetUnlockedDrinks");
    if (id<=0 || native==vm->natives.end()) return false;
    std::vector<Value*> none;
    Value drinks;
    Call call{*vm,progress,none,drinks,"GetUnlockedDrinks",&native->first};
    native->second(call);
    for (auto& d:drinks.items) {
        Instance* drink=vm->instance(d);
        if (!drink) continue;
        if (const Value* special=vm->get(drink,"AdditionalSpecialSkill"); special && trickId(vm->instance(*special))==id) return true;
        if (const Value* skills=vm->get(drink,"AdditionalSkills")) for (auto& e:skills->items)
            if (const Value* skill=e.field("Skill"); skill && trickId(vm->instance(*skill))==id) return true;
    }
    return false;
}
bool MainGame::trickRankNew(Instance* item,std::int64_t rank) {
    return rank<=trickRank(item) && mapped(vm->get(soulProgress(),"SeenSkillRanks"),trickId(item))<rank && trickUnlocked(item);
}
void MainGame::trickSeen(Instance* item) {
    const std::int64_t id=trickId(item), rank=trickRank(item);
    if (id<=0 || mapped(vm->get(soulProgress(),"SeenSkillRanks"),id)>=rank) return;
    Value seen=*vm->get(soulProgress(),"SeenSkillRanks");
    seen.kind=Kind::map;
    bool found=false;
    for (auto& e:seen.items) if (e.items.size()==2 && integer(e.items[0])==id) { e.items[1]=makeInt(rank); found=true; }
    if (!found) { Value e; e.items={makeInt(id),makeInt(rank)}; seen.items.push_back(std::move(e)); }
    set(soulProgress(),"SeenSkillRanks",std::move(seen));
}
// The tricks of the pause menu, SkillItemID 1..10.
std::vector<Instance*> MainGame::trickItems(std::int64_t first,std::int64_t last) {
    std::vector<Instance*> out;
    for (std::int64_t id=first;id<=last;++id) {
        const std::string number=std::to_string(id), name="DA_SkillItemV2_"+std::string(4-std::min<std::size_t>(4,number.size()),'0')+number;
        const std::string package="/Game/Bacchus/Gameplay/MainGame/SkillItem/"+name;
        if (!vm->require(package)) continue;
        Instance* item=vm->wrap(vm->objects.find(package,name));
        if (!item) continue;
        const Value* enabled=vm->get(item,"bIsEnabled");
        if (!enabled || enabled->kind==Kind::unknown || truth(*enabled)) out.push_back(item);
    }
    return out;
}
// ---- Souls taken before the round --------------------------------------------------------------
void MainGame::soulStartRound() {
    Instance* sub=soulSub();
    std::int64_t alcohol=0, change=0, offset=0;
    double coins=1;
    Value rates;
    std::vector<Value> draws;
    const Value taken=*vm->get(sub,"PendingNextRoundSoulIDs");
    for (auto& id:taken.items) {
        Instance* soul=soulFindByID(id.s);
        const Value* e=soul ? vm->get(soul,"NextRoundEffect") : nullptr;
        if (!e) continue;
        alcohol+=num(e->field("AlcoholMaxBonus"));
        change+=num(e->field("FreeChangeCountBonus"));
        offset+=num(e->field("RequiredAlcoholOffset"));
        if (const Value* m=e->field("CoinGainedMultiplier"); m && m->kind!=Kind::unknown) coins*=number(*m);
        if (const Value* boosts=e->field("SpecialDrinkRateBoosts")) for (auto& b:boosts->items) {
            const Value* drink=b.field("Drink");
            const Value* mult=b.field("RateMultiplier");
            Instance* data=drink ? vm->instance(*drink) : nullptr;
            const std::int64_t key=data ? num(vm->get(data,"DrinkID")) : 0;
            if (!key || !mult) continue;
            bool found=false;
            for (auto& r:rates.items) if (integer(r.items[0])==key) { r.items[1]=makeFloat(number(r.items[1])*number(*mult)); found=true; }
            if (!found) { Value r; r.items={makeInt(key),makeFloat(number(*mult))}; rates.items.push_back(std::move(r)); }
        }
        if (num(e->field("DrawSkillItemCount"))>0) draws.push_back(*e);
    }
    set(sub,"ActiveRoundTotals",roundTotals(alcohol,change,offset,coins,std::move(rates)));
    Value none;
    none.kind=Kind::array;
    set(sub,"PendingNextRoundSoulIDs",std::move(none));
    if (vm->trace && !taken.items.empty())
        vm->trace("souls of the round "+std::to_string(taken.items.size())+": alcohol max "+std::to_string(alcohol)+", changes "+
                  std::to_string(change)+", trick alcohol "+std::to_string(offset)+", coins x"+std::to_string(coins));
    if (auto it=sub->values.find("OnSoulModifiersChanged"); it!=sub->values.end()) vm->broadcast(it->second);
    set(vm->wrap(std::string("BCS_MainGameSubsystem")),"CoinGainedMultiplier",makeFloat(coins));
    for (auto& e:draws) {
        std::vector<std::pair<Instance*,std::int64_t>> cards;
        std::int64_t total=0;
        if (const Value* list=e.field("DrawSkillItemCandidates")) for (auto& c:list->items) {
            const Value* skill=c.field("SkillItem");
            Instance* item=skill ? vm->instance(*skill) : nullptr;
            const std::int64_t weight=num(c.field("Weight"));
            if (weight>0 && trickUnlocked(item)) { cards.push_back({item,weight}); total+=weight; }
        }
        for (std::int64_t k=num(e.field("DrawSkillItemCount"));k>0 && total>0;--k) {
            const Value* held=vm->get(soulProgress(),"CurrentSkillItems");
            const std::int64_t limit=std::max<std::int64_t>(0,num(vm->get(soulProgress(),"BaseHandLimit"))+soulHandLimitBonus());
            if (held && std::int64_t(held->items.size())>=limit) break;
            std::int64_t at=std::min<std::int64_t>(total-1,std::int64_t((vm->random()&0x7fff)/32768.0*double(total)));
            Instance* pick=cards.back().first;
            for (auto& c:cards) { if (at<c.second) { pick=c.first; break; } at-=c.second; }
            auto add=vm->natives.find("BCS_PlayerProgressSubsystem.AddCurrentSkillItemAllowOverLimit");
            if (add==vm->natives.end()) break;
            Value card=makeObject(pick), result;
            std::vector<Value*> args{&card};
            Call call{*vm,soulProgress(),args,result,"AddCurrentSkillItemAllowOverLimit",&add->first};
            add->second(call);
        }
    }
}
void MainGame::soulEndRound() {
    Instance* sub=soulSub();
    set(sub,"ActiveRoundTotals",roundTotals(0,0,0,1.0,{}));
    if (auto it=sub->values.find("OnSoulModifiersChanged"); it!=sub->values.end()) vm->broadcast(it->second);
}
}

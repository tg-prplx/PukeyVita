// Souls of the search mode (R035): BCS_SoulSubsystem, soul slots of the interact points and the
// BCS_RewardEffect_AcquireSoul flow, reproduced from the x64 code (build/code/r035_soul.md).
// Rabbits live in maingame_rabbit.cpp (another worker). Save data, achievements, statistics and
// the icon borrower (SearchIconBorrower / 0x144E34830) are not reproduced; GetSoulIconFlipbook
// returns the soul's IconFlipbook soft reference. The soul assets are loaded by a fixed list:
// the package directory is /Game/Bacchus/Gameplay/MainGame/Soul (census-all.txt), like
// pointAssets in maingame_search.cpp.
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <vector>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::io::Kind;
namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }
Value list(std::vector<Value> items) { Value v; v.kind=Kind::array; for (auto& e:items) e.name.clear(); v.items=std::move(items); return v; }
Value field(const char* n,Value v) { v.name=n; return v; }
Value nameValue(const std::string& s) { Value v; v.kind=Kind::name; v.s=s; return v; }
bool given(const Value* v) { return v && v->kind!=Kind::unknown; }
// A property of an asset or actor: the runtime value first, then the object/template chain.
const Value* prop(Machine& m,Instance* i,const char* n) {
    if (!i) return nullptr;
    auto it=i->values.find(n);
    if (it!=i->values.end() && it->second.kind!=Kind::unknown) return &it->second;
    if (i->object>=0) return m.objects.property(i->object,n);
    return nullptr;
}
std::int64_t intProp(Machine& m,Instance* i,const char* n,std::int64_t otherwise=0) {
    const Value* v=prop(m,i,n);
    return given(v) ? integer(*v) : otherwise;
}
bool flagProp(Machine& m,Instance* i,const char* n,bool otherwise=false) {
    const Value* v=prop(m,i,n);
    return given(v) ? truth(*v) : otherwise;
}
bool textEmpty(const Objects& o,const Value& v,const std::string& language) {
    if (v.kind==Kind::unknown) return true;
    if (v.kind==Kind::text) {
        std::string s;
        if (!v.type.empty() && o.localize(v,language,s)) return s.empty();
        return v.s.empty();
    }
    if (v.kind==Kind::str || v.kind==Kind::name) return v.s.empty();
    return false;
}
bool callNative(Machine& m,Instance* self,const std::string& key,std::vector<Value> values,Value& result) {
    auto it=m.natives.find(key);
    if (it==m.natives.end()) return false;
    std::vector<Value*> refs;
    for (auto& v:values) refs.push_back(&v);
    const std::string name=key.substr(key.find('.')+1);
    Call c{m,self,refs,result,name,&key};
    it->second(c);
    return true;
}
Value makeTotals(std::int64_t alcoholMax,std::int64_t freeChange,std::int64_t handLimit,
                 std::int64_t requiredOffset=0,double coinMultiplier=1.0) {
    Value v;
    v.kind=Kind::structure;
    v.type="BCS_SoulModifierTotals";
    v.items.push_back(field("AlcoholMaxBonus",makeInt(alcoholMax)));
    v.items.push_back(field("FreeChangeCountBonus",makeInt(freeChange)));
    v.items.push_back(field("HandLimitBonus",makeInt(handLimit)));
    v.items.push_back(field("RequiredAlcoholOffset",makeInt(requiredOffset)));
    v.items.push_back(field("CoinGainedMultiplier",makeFloat(coinMultiplier)));
    Value map;
    map.kind=Kind::map;
    v.items.push_back(field("SpecialDrinkRateMultipliers",map));
    return v;
}
std::int64_t totalField(Machine& m,Instance* sub,const char* totals,const char* name) {
    const Value* t=prop(m,sub,totals);
    if (!t) return 0;
    const Value* f=t->field(name);
    return f ? integer(*f) : 0;
}
// AcquiredSoulCounts: TMap<FName,int>.
std::int64_t soulCountOf(Machine& m,Instance* sub,const std::string& id) {
    const Value* counts=prop(m,sub,"AcquiredSoulCounts");
    if (!counts) return 0;
    for (auto& pair:counts->items) {
        if (pair.items.size()<2 || pair.items[0].s!=id) continue;
        return std::max<std::int64_t>(0,integer(pair.items[1]));
    }
    return 0;
}
void soulSetCount(Machine& m,Instance* sub,const std::string& id,std::int64_t value) {
    Value map;
    map.kind=Kind::map;
    const Value* old=prop(m,sub,"AcquiredSoulCounts");
    if (old) map=*old;
    map.kind=Kind::map;
    map.name="AcquiredSoulCounts";
    bool found=false;
    for (auto& pair:map.items) {
        if (pair.items.size()<2 || pair.items[0].s!=id) continue;
        pair.items[1]=makeInt(value);
        found=true;
        break;
    }
    if (!found) {
        Value pair;
        pair.items.resize(2);
        pair.items[0]=nameValue(id);
        pair.items[1]=makeInt(value);
        map.items.push_back(std::move(pair));
    }
    set(sub,"AcquiredSoulCounts",map);
}
std::vector<std::string> nameList(const Value* v) {
    std::vector<std::string> out;
    if (!v) return out;
    for (auto& e:v->items) if (!e.s.empty()) out.push_back(e.s);
    return out;
}
Value namesArray(const std::vector<std::string>& names) {
    std::vector<Value> items;
    for (auto& s:names) items.push_back(nameValue(s));
    return list(items);
}
// Spot -> SoulID of SearchAssignments (TMap<byte spot,FName>).
std::vector<std::pair<int,std::string>> assignmentList(const Value* map) {
    std::vector<std::pair<int,std::string>> out;
    if (!map) return out;
    for (auto& pair:map->items) {
        if (pair.items.size()<2) continue;
        const int spot=int(integer(pair.items[0]));
        const std::string id=pair.items[1].s;
        if (!id.empty()) out.emplace_back(spot,id);
    }
    return out;
}
const char* const soulDir="/Game/Bacchus/Gameplay/MainGame/Soul/";
const char* const ruleFor="/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule";
const char* const defaultAcquireScript="/Game/Bacchus/EventScript/Search/CS_Search_AcquireSoul.CS_Search_AcquireSoul";
const char* const silverAcquireScript="/Game/Bacchus/EventScript/Search/CS_Search_GetKey_Silver.CS_Search_GetKey_Silver";
const char* const goldAcquireScript="/Game/Bacchus/EventScript/Search/CS_Search_GetKey_Gold.CS_Search_GetKey_Gold";
// DA_Soul_* packages of census-all.txt (54 assets).
const char* const soulAssets[]={
    "DA_Soul_Common_Blessed01","DA_Soul_Common_Drunkard01","DA_Soul_Common_Envy05","DA_Soul_Common_Gluttony05",
    "DA_Soul_Common_Greed05","DA_Soul_Common_Lust05","DA_Soul_Common_Miser01","DA_Soul_Common_Pride05",
    "DA_Soul_Common_Rejection01","DA_Soul_Common_Sloth05","DA_Soul_Common_Wrath05","DA_Soul_Special_Gold01",
    "DA_Soul_Special_Silver01","DA_Soul_Unique_Charity01","DA_Soul_Unique_Courage01","DA_Soul_Unique_Dareka01",
    "DA_Soul_Unique_Dareka02","DA_Soul_Unique_Dareka03","DA_Soul_Unique_Envy01","DA_Soul_Unique_Envy02",
    "DA_Soul_Unique_Envy03","DA_Soul_Unique_Envy04","DA_Soul_Unique_Faith01","DA_Soul_Unique_Gluttony01",
    "DA_Soul_Unique_Gluttony02","DA_Soul_Unique_Gluttony03","DA_Soul_Unique_Gluttony04","DA_Soul_Unique_Greed01",
    "DA_Soul_Unique_Greed02","DA_Soul_Unique_Greed03","DA_Soul_Unique_Greed04","DA_Soul_Unique_Hope01",
    "DA_Soul_Unique_Ice01","DA_Soul_Unique_Ice02","DA_Soul_Unique_Ice03","DA_Soul_Unique_Justice01",
    "DA_Soul_Unique_Lust01","DA_Soul_Unique_Lust02","DA_Soul_Unique_Lust03","DA_Soul_Unique_Lust04",
    "DA_Soul_Unique_Order01","DA_Soul_Unique_Pride01","DA_Soul_Unique_Pride02","DA_Soul_Unique_Pride03",
    "DA_Soul_Unique_Pride04","DA_Soul_Unique_Prudence01","DA_Soul_Unique_Sloth01","DA_Soul_Unique_Sloth02",
    "DA_Soul_Unique_Sloth03","DA_Soul_Unique_Sloth04","DA_Soul_Unique_Wrath01","DA_Soul_Unique_Wrath02",
    "DA_Soul_Unique_Wrath03","DA_Soul_Unique_Wrath04"};
// LCG of GenerateSearchAssignments (0x144E2C0F0): state=state*0x0BB38435+0x3619636B, next float
// in [0,1) from bits (state>>9)|0x3F800000. Its seed is CRT rand() in the original (srand in
// PreInit); here the seed is MainGame::random(32768) (the MSVC rand range), as allowed.
struct SoulRng {
    std::uint32_t state=0;
    float next() {
        state=state*0x0BB38435u+0x3619636Bu;
        const std::uint32_t bits=(state>>9)|0x3F800000u;
        float f=0;
        std::memcpy(&f,&bits,sizeof(f));
        return f-1.0f;
    }
    int index(int n) { return n>0 ? int(next()*float(n)) : 0; }
};
// PickWeightedSoul (0x144E2F890): groups by DrawSeriesID (empty series: its own group), group
// weight = max DrawWeight, weighted group by rngIndex(sum), uniform member by rngIndex(Num).
int pickWeightedSoul(Machine& m,std::vector<Instance*>& pool,SoulRng& rng) {
    struct Group { std::vector<std::size_t> members; int weight=0; };
    std::vector<Group> groups;
    std::map<std::string,std::size_t> bySeries;
    for (std::size_t i=0;i<pool.size();++i) {
        Instance* s=pool[i];
        if (!s) continue;
        const Value* series=prop(m,s,"DrawSeriesID");
        const std::string key=series ? series->s : std::string();
        std::size_t gi=groups.size();
        if (!key.empty()) {
            auto it=bySeries.find(key);
            if (it!=bySeries.end()) gi=it->second;
            else { bySeries[key]=gi; groups.push_back(Group{}); }
        } else groups.push_back(Group{});
        groups[gi].members.push_back(i);
        const int w=int(std::max<std::int64_t>(0,intProp(m,s,"DrawWeight",1)));   // ctor default 1
        if (w>groups[gi].weight) groups[gi].weight=w;
    }
    std::int64_t total=0;
    for (auto& g:groups) total+=std::max(0,g.weight);
    if (total<=0) return -1;
    const int sum=total>std::numeric_limits<int>::max() ? std::numeric_limits<int>::max() : int(total);
    int r=rng.index(sum);
    Group* chosen=nullptr;
    for (auto& g:groups) {
        if (g.weight>0 && r<g.weight) { chosen=&g; break; }
        r-=std::max(0,g.weight);
    }
    if (!chosen || chosen->members.empty()) return -1;
    return int(chosen->members[std::size_t(rng.index(int(chosen->members.size())))]);
}
// NextRoundEffect considered empty by IsEmptyNextRoundEffect (0x144E363E0).
bool nextRoundEmpty(Machine& m,Instance* soul) {
    const Value* e=prop(m,soul,"NextRoundEffect");
    if (!e) return true;
    const Value* mult=e->field("CoinGainedMultiplier");
    const double cm=given(mult) ? number(*mult) : 1.0;
    if (std::fabs(cm-1.0)>1e-8) return false;
    if ((given(e->field("FreeChangeCountBonus")) ? integer(*e->field("FreeChangeCountBonus")) : 0)!=0) return false;
    if ((given(e->field("AlcoholMaxBonus")) ? integer(*e->field("AlcoholMaxBonus")) : 0)!=0) return false;
    if ((given(e->field("RequiredAlcoholOffset")) ? integer(*e->field("RequiredAlcoholOffset")) : 0)!=0) return false;
    if ((given(e->field("DrawSkillItemCount")) ? integer(*e->field("DrawSkillItemCount")) : 0)>0) return false;
    const Value* boosts=e->field("SpecialDrinkRateBoosts");
    if (boosts && !boosts->items.empty()) return false;
    return true;
}
}
Value makeSoulPointData(Machine& m,Instance* effect,Instance* soul,const std::string& id,std::int64_t cost) {
    Value data;
    data.kind=Kind::structure;
    data.type="BCS_SearchModeInteractPointData";
    auto add=[&](const char* n,Value v) { v.name=n; data.items.push_back(std::move(v)); };
    auto text=[&](const char* source,const char* target) {
        const Value* s=prop(m,soul,source);
        Value v=s ? *s : Value{};
        v.name=target;
        data.items.push_back(std::move(v));
    };
    text("SoulName","RewardChoiceTitle");
    text("DescriptionMain","RewardChoiceDescriptionMain");
    text("DescriptionSub","RewardChoiceDescriptionSub");
    text("ChoiceAcceptText","ChoiceAcceptText");
    text("ChoiceRejectText","ChoiceRejectText");
    text("SoulName","RewardAcceptTitle");
    const Value* accept=prop(m,soul,"AcceptDescription");
    const bool acceptEmpty=!accept || textEmpty(m.objects,*accept,m.language);
    const Value* main=(!acceptEmpty && accept) ? accept : prop(m,soul,"DescriptionMain");
    Value acceptMain=main ? *main : Value{};
    add("RewardAcceptDescriptionMain",acceptMain);
    text("DescriptionSub","RewardAcceptDescriptionSub");
    add("bIsSkipRewardChoiceUI",makeBool(false));
    add("bIsSpendSearchCost",makeBool(true));
    add("RewardEffects",list({makeObject(effect)}));
    add("Conditions",list({}));
    add("RequiredCoin",makeInt(cost));
    add("SoulID",nameValue(id));
    return data;
}

Instance* MainGame::soulSub() { return vm->wrap(std::string("BCS_SoulSubsystem")); }
Instance* MainGame::soulProgress() { return vm->wrap(std::string("BCS_PlayerProgressSubsystem")); }
Instance* MainGame::mainRule() {
    vm->require(ruleFor);
    return vm->wrap(vm->objects.find(ruleFor,"DA_MainGameRule"));
}
Instance* MainGame::currentLevel() {
    Instance* rule=mainRule();
    if (!rule) return nullptr;
    const Value* levels=prop(*vm,rule,"GameLevelDatas");
    if (!levels || levels->items.empty()) return nullptr;
    std::int64_t level=1;
    if (const Value* lv=prop(*vm,soulProgress(),"CurrentGameLevel"))
        if (given(lv) && integer(*lv)>0) level=integer(*lv);
    const std::int64_t idx=std::max<std::int64_t>(0,std::min<std::int64_t>(level-1,std::int64_t(levels->items.size())-1));
    return vm->instance(levels->items[std::size_t(idx)]);
}
Instance* MainGame::soulFindByID(const std::string& id) {
    if (!soulCacheLoaded) soulInit();
    auto it=soulCache.find(id);
    return it==soulCache.end() ? nullptr : vm->wrap(it->second);
}
void MainGame::addSoulPackages(std::vector<std::string>& out) const {
    for (const char* name:soulAssets) out.push_back(std::string(soulDir)+name);
}
void MainGame::soulInit() {
    if (soulCacheLoaded) return;
    soulCacheLoaded=true;
    for (const char* name:soulAssets) {
        const std::string pkg=std::string(soulDir)+name;
        if (!vm->require(pkg)) continue;
        const int object=vm->objects.find(pkg,name);
        if (object<0) continue;
        Instance* asset=vm->wrap(object);
        const Value* id=prop(*vm,asset,"SoulID");
        if (!id || id->s.empty()) continue;
        soulCache[id->s]=object;
    }
    Value cache;
    cache.kind=Kind::map;
    std::vector<Value> items;
    for (auto& [id,object]:soulCache) {
        Value pair;
        pair.items.resize(2);
        pair.items[0]=nameValue(id);
        pair.items[1]=makeObject(vm->wrap(object));
        cache.items.push_back(std::move(pair));
    }
    set(soulSub(),"SoulCache",cache);
    if (vm->trace) vm->trace("soul cache "+std::to_string(soulCache.size()));
}
std::vector<Instance*> MainGame::soulAll() {
    if (!soulCacheLoaded) soulInit();
    std::vector<Instance*> out;
    for (auto& [id,object]:soulCache) if (Instance* i=vm->wrap(object)) out.push_back(i);
    return out;
}
std::int64_t MainGame::soulEffectiveCoin(Instance* soul) {
    if (!soul) return 0;
    const double v=std::floor(double(std::max<std::int64_t>(0,intProp(*vm,soul,"RequiredCoin",0)))*hardModifier("SoulCostMultiplier"));
    return std::isfinite(v) ? std::int64_t(std::max(0.0,std::min(2147483647.0,v))) : 0;
}
// HardModifiers of the rule (0x144E0AB30): on Hard and, on any difficulty, in the last level.
const Value* MainGame::hardModifiers() {
    Instance* progress=soulProgress();
    Instance* rule=mainRule();
    if (!progress || !rule) return nullptr;
    const Value* levels=prop(*vm,rule,"GameLevelDatas");
    const std::int64_t n=levels ? std::int64_t(levels->items.size()) : 0;
    const Value* difficulty=prop(*vm,progress,"Difficulty");
    if (!given(difficulty)) difficulty=prop(*vm,progress,"@Difficulty");
    bool hard=n>1 && intProp(*vm,progress,"CurrentGameLevel",1)==n;
    if (given(difficulty)) {
        const bool word=difficulty->kind==Kind::str || difficulty->kind==Kind::name || difficulty->kind==Kind::text;
        hard|=word ? difficulty->s=="1" || difficulty->s.find("Hard")!=std::string::npos : integer(*difficulty)==1;
    }
    return hard ? prop(*vm,rule,"HardModifiers") : nullptr;
}
double MainGame::hardModifier(const char* name) {
    const Value* all=hardModifiers();
    const Value* v=all ? all->field(name) : nullptr;
    const double x=given(v) ? number(*v) : 1.0;
    return std::isfinite(x) && x>=0 ? x : 1.0;
}
bool MainGame::soulCanAppear(Instance* soul,std::int64_t level,std::int64_t winCount) {
    if (!soul) return false;
    if (!flagProp(*vm,soul,"bIsEnabled",true)) return false;
    const std::int64_t category=intProp(*vm,soul,"Category",1);   // BCS_SoulDataAsset ctor: Common
    const Value* idv=prop(*vm,soul,"SoulID");
    const std::string id=idv ? idv->s : std::string();
    if (category!=1 && soulCountOf(*vm,soulSub(),id)>0) return false;
    Instance* progress=soulProgress();
    Instance* rule=mainRule();
    const Value* levels=rule ? prop(*vm,rule,"GameLevelDatas") : nullptr;
    const std::int64_t n=levels ? std::int64_t(levels->items.size()) : 0;
    std::int64_t current=1;
    if (progress) if (const Value* lv=prop(*vm,progress,"CurrentGameLevel")) if (given(lv)) current=integer(*lv);
    const bool lastLevel=n>1 && current==n;
    const Value* cond=prop(*vm,soul,"AppearCondition");
    if (lastLevel) {
        const Value* effect=prop(*vm,soul,"AcquireEffect");
        const Value* keys=effect ? effect->field("GrantKeyItems") : nullptr;
        if (keys && !keys->items.empty()) return false;
    } else if (cond) {
        if ((given(cond->field("MinGameLevel")) ? integer(*cond->field("MinGameLevel")) : 1)>level) return false;
        const Value* allowed=cond->field("AllowedGameLevels");
        if (allowed && !allowed->items.empty()) {
            bool found=false;
            for (auto& e:allowed->items) found|=integer(e)==level;
            if (!found) return false;
        }
        if ((given(cond->field("RequiredLevelWinCount")) ? integer(*cond->field("RequiredLevelWinCount")) : 0)>winCount) return false;
        const std::int64_t needSpecial=(given(cond->field("RequiredUnlockedSpecialDrinkCount")) ? integer(*cond->field("RequiredUnlockedSpecialDrinkCount")) : 0);
        if (needSpecial>0) {
            if (progress && !progress->values.count("UnlockedDrinks")) {
                Value r;
                callNative(*vm,progress,"BCS_PlayerProgressSubsystem.GetUnlockedDrinks",{},r);
            }
            std::int64_t special=0;
            const Value* unlocked=progress ? prop(*vm,progress,"UnlockedDrinks") : nullptr;
            if (unlocked) for (auto& d:unlocked->items) {
                Instance* drink=vm->instance(d);
                if (drink && flagProp(*vm,drink,"bIsSpecial",false)) ++special;
            }
            if (special<needSpecial) return false;
        }
    }
    if (cond) {
        if (const Value* req=cond->field("RequiredSoulIDs")) for (auto& r:req->items)
            if (soulCountOf(*vm,soulSub(),r.s)<=0) return false;
        const Value* tip=cond->field("RequiredTipID");
        if (given(tip) && !tip->s.empty() && tip->s!="None" && !tipAcquired(tip->s)) return false;
    }
    return true;
}
bool MainGame::soulCanAcquire(const std::string& id) {
    if (!soulCacheLoaded) soulInit();
    Instance* soul=soulFindByID(id);
    if (!soul) return false;
    if (!flagProp(*vm,soul,"bIsEnabled",true)) return false;
    if (intProp(*vm,soul,"Category",1)!=1 && soulCountOf(*vm,soulSub(),id)>0) return false;
    Instance* progress=soulProgress();
    if (!progress) return false;
    Value coinsValue;
    if (!callNative(*vm,progress,"BCS_PlayerProgressSubsystem.GetCoin",{},coinsValue)) {
        const Value* c=prop(*vm,progress,"CurrentCoins");
        coinsValue=given(c) ? *c : makeInt(0);
    }
    const std::int64_t coins=integer(coinsValue);
    return coins>=soulEffectiveCoin(soul);
}
// What taking a soul does to the tricks (0x144E2FFF0), by SkillItemID: tricks of the drinks it
// opens, then ranks up to RankUpTo. `related`: a soul that changes none names the tricks it is
// about, those of the drinks it favours, opens or ranks up (its help window).
std::vector<MainGame::TrickChange> MainGame::soulTrickChanges(Instance* soul,bool related) {
    std::map<std::int64_t,TrickChange> out;
    const Value* effect=soul ? prop(*vm,soul,"AcquireEffect") : nullptr;
    const Value* drinks=effect ? effect->field("UnlockDrinks") : nullptr;
    const Value* ranked=effect ? effect->field("RankUpSkillItems") : nullptr;
    if (drinks) for (auto& d:drinks->items) {
        Instance* drink=vm->instance(d);
        if (!drink) continue;
        std::vector<Instance*> tricks;
        if (const Value* list=vm->get(drink,"AdditionalSkills")) for (auto& e:list->items)
            if (const Value* skill=e.field("Skill")) tricks.push_back(vm->instance(*skill));
        if (const Value* special=vm->get(drink,"AdditionalSpecialSkill")) tricks.push_back(vm->instance(*special));
        for (Instance* t:tricks) if (trickId(t) && !trickUnlocked(t)) out[trickId(t)]={t,true,0,trickRank(t)};
    }
    const Value* upTo=effect ? effect->field("RankUpTo") : nullptr;
    if (ranked) for (auto& v:ranked->items) {
        Instance* t=vm->instance(v);
        const std::int64_t id=trickId(t), was=trickRank(t);
        const std::int64_t to=std::min<std::int64_t>(3,std::max(was,given(upTo) ? integer(*upTo) : 0));
        if (!id || to<=was || (!out.count(id) && !trickUnlocked(t))) continue;
        TrickChange& c=out.try_emplace(id,TrickChange{t,false,was,was}).first->second;
        c.to=to;
    }
    if (out.empty() && related) {
        auto about=[&](Instance* t) { if (trickId(t)) out.try_emplace(trickId(t),TrickChange{t,false,trickRank(t),trickRank(t)}); };
        auto special=[&](const Value* d) {
            Instance* drink=d ? vm->instance(*d) : nullptr;
            if (const Value* s=drink ? vm->get(drink,"AdditionalSpecialSkill") : nullptr) about(vm->instance(*s));
        };
        const Value* next=soul ? prop(*vm,soul,"NextRoundEffect") : nullptr;
        if (const Value* boosts=next ? next->field("SpecialDrinkRateBoosts") : nullptr) for (auto& b:boosts->items) special(b.field("Drink"));
        if (drinks) for (auto& d:drinks->items) special(&d);
        if (ranked) for (auto& v:ranked->items) about(vm->instance(v));
    }
    std::vector<TrickChange> list;
    for (auto& e:out) list.push_back(e.second);
    return list;
}
// The soul of the choice on the screen.
Instance* MainGame::soulOffered() {
    Instance* object=chobi->rewardObject();
    if (!object || !vm->isA(object,"BCS_InteractObjectReward")) return nullptr;
    const Value* data=prop(*vm,object,"InteractPointData");
    const Value* id=data ? data->field("SoulID") : nullptr;
    return given(id) ? soulFindByID(id->s) : nullptr;
}
bool MainGame::coinAsked() {                                // 0x144DF1B70 and the search half of CanShowHelp
    if (hasTag("Bacchus.MainGame.State.SelectTrickCard"))
        return famSkillTrickUseCoinCost(vm->wrap(std::string("BCS_MainGameSubsystem")))>0;
    const Value* choice=vm->get(searchSubsystem(),"@soulChoice");
    Instance* object=choice && truth(*choice) ? chobi->rewardObject() : nullptr;
    const Value* data=object && vm->isA(object,"BCS_InteractObjectReward") ? prop(*vm,object,"InteractPointData") : nullptr;
    const Value* cost=data ? data->field("RequiredCoin") : nullptr;
    return given(cost) && integer(*cost)>0;
}
bool MainGame::soulAcquire(const std::string& id) {
    if (!soulCanAcquire(id)) return false;
    Instance* soul=soulFindByID(id);
    Instance* sub=soulSub();
    Instance* progress=soulProgress();
    const std::int64_t cost=soulEffectiveCoin(soul);
    Value coinsValue;
    if (!callNative(*vm,progress,"BCS_PlayerProgressSubsystem.GetCoin",{},coinsValue)) {
        const Value* c=prop(*vm,progress,"CurrentCoins");
        coinsValue=given(c) ? *c : makeInt(0);
    }
    const std::int64_t before=integer(coinsValue);
    if (cost>0) {
        Value r;
        if (!callNative(*vm,progress,"BCS_PlayerProgressSubsystem.AddCoin",{makeInt(-cost)},r)) {
            const std::int64_t coinsNow=std::max<std::int64_t>(0,before-cost);
            set(progress,"CurrentCoins",makeInt(coinsNow));
            const Value delegate=*vm->get(progress,"OnCoinChanged");
            Value was=makeInt(before), v=makeInt(coinsNow);
            vm->broadcast(delegate,{&was,&v});
        }
    }
    soulSetCount(*vm,sub,id,soulCountOf(*vm,sub,id)+1);
    // AddRecentSoul(SoulID, max=5): append and keep the last five.
    std::vector<std::string> recent=nameList(prop(*vm,sub,"RecentAcquiredSoulIDs"));
    recent.push_back(id);
    if (recent.size()>5) recent.erase(recent.begin(),recent.begin()+std::ptrdiff_t(recent.size()-5));
    set(sub,"RecentAcquiredSoulIDs",namesArray(recent));
    sub->values.erase("LastAcquireTrickChanges");
    if (const auto tricks=soulTrickChanges(soul,false); !tricks.empty()) {
        Value last, changes;
        changes.kind=Kind::array;
        for (auto& c:tricks) {
            Value one;
            one.kind=Kind::structure;
            one.type="BCS_SoulAcquireTrickChange";
            one.items={field("SkillItem",makeObject(c.item)),field("bNewlyUnlocked",makeBool(c.unlocked)),
                       field("OldRank",makeInt(c.from)),field("NewRank",makeInt(c.to))};
            changes.items.push_back(std::move(one));
        }
        last.kind=Kind::structure;
        last.type="BCS_SoulAcquireTrickChanges";
        last.items={field("SoulID",nameValue(id)),field("Changes",std::move(changes))};
        set(sub,"LastAcquireTrickChanges",last);
    }
    // AcquireEffect: unlock drinks, rank up skill items, grant key items.
    if (const Value* effect=prop(*vm,soul,"AcquireEffect")) {
        if (const Value* drinks=effect->field("UnlockDrinks")) {
            if (progress && (drinks->items.empty() || !progress->values.count("UnlockedDrinks"))) {
                Value r;
                callNative(*vm,progress,"BCS_PlayerProgressSubsystem.GetUnlockedDrinks",{},r);
            }
            if (progress && !drinks->items.empty()) {
                Value unlocked=*prop(*vm,progress,"UnlockedDrinks");
                if (unlocked.kind!=Kind::array) unlocked.kind=Kind::array;
                for (auto& d:drinks->items) {
                    Instance* drink=vm->instance(d);
                    if (!drink) continue;
                    bool known=false;
                    for (auto& e:unlocked.items) {
                        Instance* existing=vm->instance(e);
                        known|=existing==drink || (e.object>=0 && drink->object>=0 && e.object==drink->object);
                    }
                    if (!known) {
                        Value v=makeObject(drink);
                        unlocked.items.push_back(v);
                    }
                }
                unlocked.name="UnlockedDrinks";
                progress->values["UnlockedDrinks"]=std::move(unlocked);
            }
        }
        if (const Value* items=effect->field("RankUpSkillItems")) {
            const Value* rankField=effect->field("RankUpTo");
            const std::int64_t rankUp=given(rankField) ? integer(*rankField) : 0;
            Value ranks;
            ranks.kind=Kind::map;
            if (const Value* old=prop(*vm,progress,"SkillItemRanks")) ranks=*old;
            ranks.kind=Kind::map;
            ranks.name="SkillItemRanks";
            bool changed=false;
            for (auto& it:items->items) {
                Instance* skill=vm->instance(it);
                if (!skill) continue;
                const std::int64_t sid=intProp(*vm,skill,"SkillItemID",0);
                if (sid<=0) continue;
                bool found=false;
                for (auto& pair:ranks.items) {
                    if (pair.items.size()<2 || integer(pair.items[0])!=sid) continue;
                    const std::int64_t current=integer(pair.items[1]);
                    if (rankUp>current) { pair.items[1]=makeInt(rankUp); changed=true; }
                    found=true;
                    break;
                }
                if (!found) {
                    Value pair;
                    pair.items.resize(2);
                    pair.items[0]=makeInt(sid);
                    pair.items[1]=makeInt(rankUp);
                    ranks.items.push_back(std::move(pair));
                    changed=true;
                }
            }
            if (changed) set(progress,"SkillItemRanks",ranks);
        }
        if (const Value* keys=effect->field("GrantKeyItems")) for (auto& k:keys->items) {
            Instance* asset=vm->instance(k);
            const Value* keyId=asset ? prop(*vm,asset,"KeyItemID") : nullptr;
            if (keyId && !keyId->s.empty()) soulGrantKeyItem(keyId->s);
        }
    }
    // The two special souls' objects are read inexactly (r035_soul.md 1.4, r033_search.md 3.2.2):
    // their AcquireEffect.GrantKeyItems is lost by the reader; the scripts name the keys.
    if (id=="SOULS_SPECIAL_SILVER01") soulGrantKeyItem("KEY_SILVER");
    else if (id=="SOULS_SPECIAL_GOLD01") soulGrantKeyItem("KEY_GOLD");
    soulRecomputePassives();
    if (!nextRoundEmpty(*vm,soul)) {
        std::vector<std::string> pendingIds=nameList(prop(*vm,sub,"PendingNextRoundSoulIDs"));
        pendingIds.push_back(id);
        set(sub,"PendingNextRoundSoulIDs",namesArray(pendingIds));
        if (vm->trace) vm->trace("soul next round effect pending "+id);
    }
    if (auto it=sub->values.find("OnSoulAcquired"); it!=sub->values.end()) {
        Value self=makeObject(soul);
        vm->broadcast(it->second,{&self});
    }
    if (vm->trace) vm->trace("soul acquired "+id+" cost "+std::to_string(cost)+", coins "+std::to_string(before)+" -> "+std::to_string(before-cost));
    // x64 AcquireSoul 0x144E29B7B: call 0x144E06570 (WriteSaveData with bSave=true, AsyncSaveData).
    autosave();
    return true;
}
void MainGame::soulRecomputePassives() {
    Instance* sub=soulSub();
    std::int64_t alcohol=0, freeChange=0, hand=0;
    const Value* counts=prop(*vm,sub,"AcquiredSoulCounts");
    if (counts) for (auto& pair:counts->items) {
        if (pair.items.size()<2) continue;
        const std::string id=pair.items[0].s;
        const std::int64_t n=std::max<std::int64_t>(0,integer(pair.items[1]));
        if (n<=0) continue;
        Instance* soul=soulFindByID(id);
        const Value* passive=soul ? prop(*vm,soul,"PassiveEffect") : nullptr;
        if (!passive) continue;
        if (const Value* v=passive->field("AlcoholMaxBonus")) alcohol+=integer(*v)*n;
        if (const Value* v=passive->field("FreeChangeCountBonus")) freeChange+=integer(*v)*n;
        if (const Value* v=passive->field("HandLimitBonus")) hand+=integer(*v)*n;
    }
    const Value* old=prop(*vm,sub,"CachedPassiveTotals");
    const std::int64_t oldA=(old && old->field("AlcoholMaxBonus")) ? integer(*old->field("AlcoholMaxBonus")) : 0;
    const std::int64_t oldF=(old && old->field("FreeChangeCountBonus")) ? integer(*old->field("FreeChangeCountBonus")) : 0;
    const std::int64_t oldH=(old && old->field("HandLimitBonus")) ? integer(*old->field("HandLimitBonus")) : 0;
    if (old && oldA==alcohol && oldF==freeChange && oldH==hand) return;
    set(sub,"CachedPassiveTotals",makeTotals(alcohol,freeChange,hand));
    if (vm->trace) vm->trace("soul passive totals "+std::to_string(alcohol)+"/"+std::to_string(freeChange)+"/"+std::to_string(hand));
    if (auto it=sub->values.find("OnSoulModifiersChanged"); it!=sub->values.end()) vm->broadcast(it->second);
}
void MainGame::soulHandleSearchStarted(bool win) {
    Instance* sub=soulSub();
    set(sub,"RecentAcquiredSoulIDs",namesArray({}));
    sub->values.erase("LastAcquireTrickChanges");
    if (win) {
        Instance* progress=soulProgress();
        Instance* level=currentLevel();
        const std::int64_t winCount=intProp(*vm,progress,"CurrentLevelWinCount",0);
        if (level) if (const Value* entries=prop(*vm,level,"KeyItemsReturnedOnWin")) for (auto& entry:entries->items) {
            const Value* lwc=entry.field("LevelWinCount");
            if (!lwc || integer(*lwc)!=winCount) continue;
            const Value* keys=entry.field("KeyItems");
            if (!keys) continue;
            for (auto& k:keys->items) {
                Instance* asset=vm->instance(k);
                const Value* keyId=asset ? prop(*vm,asset,"KeyItemID") : nullptr;
                if (keyId && !keyId->s.empty() && !soulHasKeyItem(keyId->s)) soulGrantKeyItem(keyId->s);
            }
        }
    }
    set(sub,"KeyItemsReturnedThisWin",namesArray({}));
    set(sub,"KeyItemsSpitThisWin",namesArray({}));
}
void MainGame::soulBuildAssignments(bool win,std::vector<std::pair<int,std::string>>& out) {
    out.clear();
    soulInit();
    Instance* progress=soulProgress();
    Instance* sub=soulSub();
    if (progress) {
        std::int64_t level=1;
        if (const Value* lv=prop(*vm,progress,"CurrentGameLevel")) if (given(lv) && integer(*lv)>0) level=integer(*lv);
        const std::int64_t winCount=intProp(*vm,progress,"CurrentLevelWinCount",0);
        if (vm->trace) vm->trace("soul layout win "+std::to_string(win?1:0)+" level "+std::to_string(level)+" wins "+std::to_string(winCount));
        std::set<int> used;
        SoulRng rng;
        rng.state=std::uint32_t(random(32768u));
        // Phase 1: guaranteed souls on fixed spots (both outcomes).
        for (Instance* soul:soulAll()) {
            if (!soul) continue;
            if (!flagProp(*vm,soul,"bGuaranteedWhenAvailable",false)) continue;
            const Value* fixed=prop(*vm,soul,"FixedSpotCandidates");
            if (!fixed || fixed->items.empty()) continue;
            const int appear=int(intProp(*vm,soul,"AppearOn",0));
            if (appear==0 && !win) continue;
            if (appear==1 && win) continue;
            if (appear>2) continue;
            if (!soulCanAppear(soul,level,winCount)) continue;
            std::vector<int> candidates;
            for (auto& e:fixed->items) {
                const int spot=int(integer(e));
                if (spot==0 || used.count(spot)) continue;
                if (std::find(candidates.begin(),candidates.end(),spot)!=candidates.end()) continue;
                candidates.push_back(spot);
            }
            if (candidates.empty()) continue;
            const int idx=candidates.size()>1 ? rng.index(int(candidates.size())) : 0;
            const int spot=candidates[std::size_t(idx)];
            const Value* idv=prop(*vm,soul,"SoulID");
            if (!idv || idv->s.empty()) continue;
            out.emplace_back(spot,idv->s);
            used.insert(spot);
        }
        // Phase 2: random souls on the level's SoulSpotCandidates (wins only).
        if (win) {
            Instance* levelData=currentLevel();
            if (levelData) {
                // C++ defaults of BCS_GameLevelDataAsset (ctor 0x144DE6A20): SoulDropCount 3,
                // UniqueSoulDrawRate 80, SoulSpotCandidates {8,7,3,9}; the assets do not store them.
                std::vector<int> spots;
                if (const Value* cands=prop(*vm,levelData,"SoulSpotCandidates")) {
                    for (auto& e:cands->items) {
                        const int spot=int(integer(e));
                        if (spot==0 || used.count(spot)) continue;
                        if (std::find(spots.begin(),spots.end(),spot)!=spots.end()) continue;
                        spots.push_back(spot);
                    }
                } else {
                    for (int spot:{8,7,3,9}) {
                        if (used.count(spot)) continue;
                        spots.push_back(spot);
                    }
                }
                for (std::size_t i=0;i+1<spots.size();++i) {
                    const std::size_t j=i+std::size_t(rng.index(int(spots.size()-i)));
                    std::swap(spots[i],spots[j]);
                }
                const int drop=int(intProp(*vm,levelData,"SoulDropCount",3));
                const int dropCount=std::min<int>(int(spots.size()),std::max(0,drop));
                const int uniqueRate=std::max(0,std::min(100,int(intProp(*vm,levelData,"UniqueSoulDrawRate",80))));
                std::vector<Instance*> uniquePool, commonPool;
                for (Instance* soul:soulAll()) {
                    if (!soul) continue;
                    if (intProp(*vm,soul,"DrawWeight",1)<=0) continue;
                    const Value* fixed=prop(*vm,soul,"FixedSpotCandidates");
                    if (fixed && !fixed->items.empty()) continue;
                    if (intProp(*vm,soul,"AppearOn",0)==1) continue;
                    if (!soulCanAppear(soul,level,winCount)) continue;
                    const std::int64_t category=intProp(*vm,soul,"Category",1);
                    if (category==0) {
                        if (flagProp(*vm,soul,"bGuaranteedWhenAvailable",false)) continue;
                        uniquePool.push_back(soul);
                    } else if (category==1) commonPool.push_back(soul);
                }
                if (vm->trace) vm->trace("soul spots "+std::to_string(spots.size())+" drop "+std::to_string(dropCount)+" uniqueRate "+std::to_string(uniqueRate)+" pools "+std::to_string(uniquePool.size())+"/"+std::to_string(commonPool.size()));
                for (int slot=0;slot<dropCount;++slot) {
                    if (uniquePool.empty() && commonPool.empty()) break;
                    const int roll=rng.index(100);
                    const bool wantUnique=roll<uniqueRate;
                    std::vector<Instance*>* pool=nullptr;
                    if (wantUnique) pool=!uniquePool.empty() ? &uniquePool : &commonPool;
                    else pool=!commonPool.empty() ? &commonPool : &uniquePool;
                    const int idx=pickWeightedSoul(*vm,*pool,rng);
                    if (idx<0) break;
                    Instance* soul=(*pool)[std::size_t(idx)];
                    (*pool).erase((*pool).begin()+idx);
                    const Value* idv=prop(*vm,soul,"SoulID");
                    if (!idv || idv->s.empty()) continue;
                    out.emplace_back(spots[std::size_t(slot)],idv->s);
                }
            }
        }
    }
    // Diagnostic: PV_SOUL=<id>[,<id>] puts these souls on the spots of the search.
    if (const char* wanted=std::getenv("PV_SOUL"); wanted && *wanted) {
        std::size_t at=0;
        for (const char* p=wanted;*p && at<out.size();++at) {
            const std::size_t n=std::strcspn(p,",");
            out[at].second.assign(p,n);
            p+=n+(p[n] ? 1 : 0);
        }
    }
    Value map;
    map.kind=Kind::map;
    for (auto& [spot,id]:out) {
        Value pair;
        pair.items.resize(2);
        Value key=makeInt(spot);
        key.kind=Kind::enumeration;
        key.type="EBCS_SearchModeInteractPointID";
        pair.items[0]=key;
        pair.items[1]=nameValue(id);
        map.items.push_back(std::move(pair));
    }
    set(sub,"SearchAssignments",map);
    if (vm->trace) vm->trace("search souls "+std::to_string(out.size()));
}
void MainGame::activateSouls(bool win) {
    Instance* s=searchSubsystem();
    const bool resumed=s && s->values.count("@resumingSearch") && truth(s->values["@resumingSearch"]);
    Instance* p=soulProgress();
    const bool fromSnapshot=resumed && p && p->values.count("@rsSoulAssignments");
    std::vector<std::pair<int,std::string>> list;
    if (fromSnapshot) {
        // polish: ResumeFromSave / ApplySoulsAndRefresh (0x144E17620): on resume
        // SoulSubsystem.RestoreSearchState (0x144E35830) restores SearchAssignments from
        // SearchState.SoulAssignments instead of HandleSearchStarted/BuildSearchAssignments.
        Instance* sub=soulSub();
        set(sub,"RecentAcquiredSoulIDs",namesArray({}));
        sub->values.erase("LastAcquireTrickChanges");
        set(sub,"KeyItemsReturnedThisWin",namesArray({}));
        set(sub,"KeyItemsSpitThisWin",namesArray({}));
        Value map;
        map.kind=Kind::map;
        if (const Value* snap=prop(*vm,p,"@rsSoulAssignments"))
            if (snap->kind==Kind::array) for (auto& e:snap->items) {
                const Value* sid=e.field("SoulID");
                if (!sid || sid->s.empty()) continue;
                const Value* id=e.field("SpotID");
                const int spot=id && id->kind!=Kind::unknown ? int(integer(*id)) : 0;
                if (spot<=0) continue;
                list.emplace_back(spot,sid->s);
                Value pair;
                pair.items.resize(2);
                Value key=makeInt(spot);
                key.kind=Kind::enumeration;
                key.type="EBCS_SearchModeInteractPointID";
                pair.items[0]=std::move(key);
                pair.items[1]=nameValue(sid->s);
                map.items.push_back(std::move(pair));
            }
        set(sub,"SearchAssignments",map);
        if (vm->trace) vm->trace("soul layout restored from snapshot "+std::to_string(list.size()));
    } else {
        soulHandleSearchStarted(win);
        soulBuildAssignments(win,list);
    }
    soulApplyPoints(win,list);
}
void MainGame::soulApplyPoints(bool win,const std::vector<std::pair<int,std::string>>& list) {
    for (auto& [spot,id]:list) {
        Instance* soul=soulFindByID(id);
        if (!soul) continue;
        Instance* point=nullptr;
        for (Instance* a:actors) {
            if (a->destroyed || !vm->isA(a,"BCS_InteractObject")) continue;
            const Value* pid=prop(*vm,a,"InteractPointID");
            if (!given(pid) || integer(*pid)!=spot) continue;
            point=a;
            break;
        }
        if (!point) {
            if (vm->trace) vm->trace("soul "+id+" has no object at point "+std::to_string(spot));
            continue;
        }
        if (!win && !flagProp(*vm,point,"bCanInteractWhenLose",false)) {
            if (vm->trace) vm->trace("soul "+id+" skipped at point "+std::to_string(spot)+" (cannot interact when lose)");
            continue;
        }
        Instance* effect=make(-1,-1,"BCS_RewardEffect_AcquireSoul");
        Value sid=nameValue(id);
        sid.name="SoulID";
        effect->values["SoulID"]=sid;
        effect->values["@point"]=makeObject(point);
        Value data=makeSoulPointData(*vm,effect,soul,id,soulEffectiveCoin(soul));
        data.name="InteractPointData";
        point->values["InteractPointData"]=std::move(data);
        point->values["@enabled"]=makeBool(true);
        point->values["@pointActive"]=makeBool(true);
        if (vm->trace) vm->trace("soul "+id+" at point "+std::to_string(spot));
    }
}
void MainGame::soulGrantKeyItem(const std::string& id) {
    if (id.empty()) return;
    Value a=nameValue(id), r;
    callNative(*vm,soulSub(),"BCS_SoulSubsystem.GrantKeyItem",{a},r);
}
bool MainGame::soulHasKeyItem(const std::string& id) {
    if (id.empty()) return false;
    Value a=nameValue(id), r;
    if (!callNative(*vm,soulSub(),"BCS_SoulSubsystem.HasKeyItem",{a},r)) return false;
    return truth(r);
}
std::int64_t MainGame::soulAlcoholMaxBonus() {
    Instance* sub=soulSub();
    return totalField(*vm,sub,"ActiveRoundTotals","AlcoholMaxBonus")+totalField(*vm,sub,"CachedPassiveTotals","AlcoholMaxBonus");
}
std::int64_t MainGame::soulHandLimitBonus() {
    return totalField(*vm,soulSub(),"CachedPassiveTotals","HandLimitBonus");
}
MainGame::Readout MainGame::readout() {
    Readout r;
    Instance* progress=soulProgress();
    auto call=[&](const char* key) {
        Value v;
        return callNative(*vm,progress,key,{},v) && v.kind!=Kind::unknown ? integer(v) : std::int64_t(0);
    };
    r.alcohol=call("BCS_PlayerProgressSubsystem.GetAlcoholMax");
    r.alcoholBonus=soulAlcoholMaxBonus();
    // Souls that work in the next round count before it begins.
    if (const std::int64_t next=call("BCS_SoulSubsystem.GetPendingNextRoundAlcoholMaxBonus")) {
        r.alcoholBonus+=next;
        const std::int64_t cap=intProp(*vm,vm->instance(*vm->get(progress,"MainGameRule")),"MaxAlcoholMax",99);
        r.alcohol=std::max<std::int64_t>(0,std::min(call("BCS_PlayerProgressSubsystem.GetBaseAlcoholMax")+r.alcoholBonus,std::max<std::int64_t>(0,cap)));
    }
    r.lives=intProp(*vm,progress,"CurrentLP",0);
    const std::int64_t first=intProp(*vm,progress,"InitialActiveTrickCount",0), more=intProp(*vm,progress,"InitialActiveTrickCountBonus",0);
    auto held=[](std::int64_t v) { return std::max<std::int64_t>(0,std::min<std::int64_t>(v,5)); };
    r.hand=held(first+more);
    r.handBonus=std::max<std::int64_t>(0,r.hand-held(first));
    r.limitBonus=soulHandLimitBonus();
    r.limit=std::max<std::int64_t>(0,intProp(*vm,progress,"BaseHandLimit",0)+r.limitBonus);
    r.battle=truth(*vm->get(vm->wrap(std::string("BCS_MainGameSubsystem")),"bIsGamePhase"));
    return r;
}
std::int64_t MainGame::soulFreeChangeBonus() {
    Instance* sub=soulSub();
    return totalField(*vm,sub,"ActiveRoundTotals","FreeChangeCountBonus")+totalField(*vm,sub,"CachedPassiveTotals","FreeChangeCountBonus");
}
void MainGame::soulTick() {
    Instance* sub=searchSubsystem();
    if (!sub) return;
    // Target actor of CallFunction commands of a running soul script.
    auto actor=sub->values.find("@soulActor");
    if (actor!=sub->values.end() && !chobi->running()) sub->values.erase(actor);
    // Input while WB_Choise (the soul offer) is on screen: the pad navigates its buttons and
    // cross presses one; the search pad (focus/interact) is paused until it closes.
    auto choice=sub->values.find("@soulChoice");
    if (choice==sub->values.end() || !truth(choice->second)) return;
    bool present=false;
    if (screen) for (auto& v:screen->viewport) {
        pv::ui::Widget* w=v.second;
        if (!w || w->classObject<0) continue;
        const auto& ob=vm->objects.all[std::size_t(w->classObject)];
        if (ob.package.find("WB_Choise")!=std::string::npos || ob.name.find("WB_Choise")!=std::string::npos) { present=true; break; }
    }
    if (present) return;
    const auto prev=sub->values.find("@soulChoicePrev");
    const bool restore=prev==sub->values.end() || truth(prev->second);
    sub->values.erase(choice);
    sub->values.erase("@soulChoicePrev");
    if (restore) {
        if (chobi->playerControl) chobi->playerControl(true);
        else playerControl=true;
    }
    if (vm->trace) vm->trace("soul choice closed");
}

void MainGame::attachSoul() {
    Machine& m=*vm;
    Instance* sub=soulSub();
    if (!sub->values.count("AcquiredSoulCounts")) {
        Value map;
        map.kind=Kind::map;
        map.name="AcquiredSoulCounts";
        sub->values["AcquiredSoulCounts"]=std::move(map);
    }
    if (!sub->values.count("SearchAssignments")) {
        Value map;
        map.kind=Kind::map;
        map.name="SearchAssignments";
        sub->values["SearchAssignments"]=std::move(map);
    }
    for (const char* n:{"RecentAcquiredSoulIDs","PendingNextRoundSoulIDs","KeyItemsReturnedThisWin","KeyItemsSpitThisWin"})
        if (!sub->values.count(n)) set(sub,n,namesArray({}));
    if (!sub->values.count("CachedPassiveTotals")) set(sub,"CachedPassiveTotals",makeTotals(0,0,0));
    if (!sub->values.count("ActiveRoundTotals")) set(sub,"ActiveRoundTotals",makeTotals(0,0,0));
    for (const char* n:{"OnSoulAcquired","OnSoulModifiersChanged"}) {
        Value& d=*vm->get(sub,n);
        if (d.kind==Kind::unknown) d.kind=Kind::inlineMulticast;
    }
    // ---- BCS_SoulSubsystem (r035_soul.md 1.1, 1.3, 1.4) --------------------------------
    m.natives["BCS_SoulSubsystem.HandleSearchStarted"]=[this](Call& c) {
        soulHandleSearchStarted(truth(arg(c,0)));
        std::vector<std::pair<int,std::string>> out;
        soulBuildAssignments(truth(arg(c,0)),out);
    };
    m.natives["BCS_SoulSubsystem.BuildSearchAssignments"]=[this](Call& c) {
        const bool win=truth(arg(c,0));
        std::vector<std::pair<int,std::string>> out;
        soulBuildAssignments(win,out);
        if (c.args.size()>1 && c.args[1]) {
            Value* dst=c.args[1];
            const std::string keep=dst->name;
            std::vector<Value> items;
            for (auto& [spot,id]:out) {
                Value st;
                st.kind=Kind::structure;
                st.type="BCS_SoulSpotAssignment";
                Value key=makeInt(spot);
                key.kind=Kind::enumeration;
                key.type="EBCS_SearchModeInteractPointID";
                st.items.push_back(field("SpotID",key));
                st.items.push_back(field("SoulID",nameValue(id)));
                items.push_back(std::move(st));
            }
            *dst=list(std::move(items));
            dst->name=keep;
        }
    };
    m.natives["BCS_SoulSubsystem.ClearSearchAssignments"]=[this](Call&) {
        Value map;
        map.kind=Kind::map;
        set(soulSub(),"SearchAssignments",map);
    };
    auto spotID=[this](const Value& v)->std::string {
        if (v.kind==Kind::object || v.instance) {
            Instance* soul=vm->instance(v);
            const Value* id=soul ? prop(*vm,soul,"SoulID") : nullptr;
            return id ? id->s : std::string();
        }
        return v.s;
    };
    m.natives["BCS_SoulSubsystem.GetAssignedSoul"]=[this](Call& c) {
        const int spot=int(integer(arg(c,0)));
        Instance* soul=nullptr;
        if (const Value* map=prop(*vm,soulSub(),"SearchAssignments"))
            for (auto& pair:map->items) if (pair.items.size()>=2 && int(integer(pair.items[0]))==spot) {
                soul=soulFindByID(pair.items[1].s);
                break;
            }
        c.result=soul ? makeObject(soul) : Value{};
    };
    m.natives["BCS_SoulSubsystem.GetSearchAssignments"]=[this](Call& c) {
        std::vector<Value> items;
        if (const Value* map=prop(*vm,soulSub(),"SearchAssignments"))
            for (auto& [spot,id]:assignmentList(map)) {
                Value st;
                st.kind=Kind::structure;
                st.type="BCS_SoulSpotAssignment";
                Value key=makeInt(spot);
                key.kind=Kind::enumeration;
                key.type="EBCS_SearchModeInteractPointID";
                st.items.push_back(field("SpotID",key));
                st.items.push_back(field("SoulID",nameValue(id)));
                items.push_back(std::move(st));
            }
        c.result=list(std::move(items));
    };
    m.natives["BCS_SoulSubsystem.GetSoulIconFlipbook"]=[this](Call& c) {
        Instance* soul=vm->instance(arg(c,0));
        if (!soul && !arg(c,0).s.empty()) soul=soulFindByID(arg(c,0).s);
        const Value* fb=soul ? prop(*vm,soul,"IconFlipbook") : nullptr;
        if (given(fb) && (fb->object>=0 || !fb->s.empty())) { c.result=*fb; c.result.name.clear(); }
        else c.result=Value{};
    };
    m.natives["BCS_SoulSubsystem.CanAcquireSoul"]=[this,spotID](Call& c) { c.result=makeBool(soulCanAcquire(spotID(arg(c,0)))); };
    m.natives["BCS_SoulSubsystem.AcquireSoul"]=[this,spotID](Call& c) { c.result=makeBool(soulAcquire(spotID(arg(c,0)))); };
    m.natives["BCS_SoulSubsystem.GetEffectiveRequiredCoin"]=[this,spotID](Call& c) {
        Instance* soul=vm->instance(arg(c,0));
        if (!soul) { const std::string id=spotID(arg(c,0)); if (!id.empty()) soul=soulFindByID(id); }
        c.result=makeInt(soulEffectiveCoin(soul));
    };
    m.natives["BCS_SoulSubsystem.FindSoulByID"]=[this,spotID](Call& c) {
        Instance* soul=soulFindByID(spotID(arg(c,0)));
        c.result=soul ? makeObject(soul) : Value{};
    };
    m.natives["BCS_SoulSubsystem.GetAllSouls"]=[this](Call& c) {
        std::vector<Value> items;
        for (Instance* soul:soulAll()) items.push_back(makeObject(soul));
        c.result=list(std::move(items));
    };
    m.natives["BCS_SoulSubsystem.GetSoulAcquiredCount"]=[this,spotID](Call& c) {
        c.result=makeInt(soulCountOf(*vm,soulSub(),spotID(arg(c,0))));
    };
    m.natives["BCS_SoulSubsystem.IsSoulAcquired"]=[this,spotID](Call& c) {
        c.result=makeBool(soulCountOf(*vm,soulSub(),spotID(arg(c,0)))>0);
    };
    m.natives["BCS_SoulSubsystem.GetRecentAcquiredSouls"]=[this](Call& c) {
        std::vector<Value> items;
        for (auto& id:nameList(prop(*vm,soulSub(),"RecentAcquiredSoulIDs")))
            if (Instance* soul=soulFindByID(id)) items.push_back(makeObject(soul));
        c.result=list(std::move(items));
    };
    m.natives["BCS_SoulSubsystem.GetPassiveTotals"]=[this](Call& c) {
        const Value* t=prop(*vm,soulSub(),"CachedPassiveTotals");
        c.result=t ? *t : makeTotals(0,0,0);
        c.result.name.clear();
    };
    m.natives["BCS_SoulSubsystem.GetRoundTotals"]=[this](Call& c) {
        const Value* t=prop(*vm,soulSub(),"ActiveRoundTotals");
        c.result=t ? *t : makeTotals(0,0,0);
        c.result.name.clear();
    };
    m.natives["BCS_SoulSubsystem.GetPassiveAlcoholMaxBonus"]=[this](Call& c) {
        c.result=makeInt(totalField(*vm,soulSub(),"CachedPassiveTotals","AlcoholMaxBonus"));
    };
    m.natives["BCS_SoulSubsystem.GetHandLimitBonus"]=[this](Call& c) {
        c.result=makeInt(totalField(*vm,soulSub(),"CachedPassiveTotals","HandLimitBonus"));
    };
    m.natives["BCS_SoulSubsystem.GetFreeChangeCount"]=[this](Call& c) { c.result=makeInt(soulFreeChangeBonus()); };
    m.natives["BCS_SoulSubsystem.GetRoundAlcoholMaxBonus"]=[this](Call& c) {
        c.result=makeInt(totalField(*vm,soulSub(),"ActiveRoundTotals","AlcoholMaxBonus"));
    };
    m.natives["BCS_SoulSubsystem.GetRoundCoinGainedMultiplier"]=[this](Call& c) {
        Instance* sub=soulSub();
        const Value* t=prop(*vm,sub,"ActiveRoundTotals");
        const Value* f=t ? t->field("CoinGainedMultiplier") : nullptr;
        c.result=makeFloat(f && given(f) ? number(*f) : 1.0);
    };
    m.natives["BCS_SoulSubsystem.GetPendingNextRoundAlcoholMaxBonus"]=[this](Call& c) {
        std::int64_t sum=0;
        for (auto& id:nameList(prop(*vm,soulSub(),"PendingNextRoundSoulIDs"))) {
            Instance* soul=soulFindByID(id);
            const Value* effect=soul ? prop(*vm,soul,"NextRoundEffect") : nullptr;
            const Value* v=effect ? effect->field("AlcoholMaxBonus") : nullptr;
            if (given(v)) sum+=integer(*v);
        }
        c.result=makeInt(sum);
    };
    m.natives["BCS_SoulSubsystem.GetSpecialDrinkRateMultiplier"]=[this](Call& c) {
        const std::int64_t drink=integer(arg(c,0));
        double value=1.0;
        Instance* sub=soulSub();
        const Value* totals=prop(*vm,sub,"ActiveRoundTotals");
        const Value* map=totals ? totals->field("SpecialDrinkRateMultipliers") : nullptr;
        if (map) for (auto& pair:map->items) {
            if (pair.items.size()<2 || integer(pair.items[0])!=drink) continue;
            value=number(pair.items[1]);
            break;
        }
        c.result=makeFloat(value);
    };
    m.natives["BCS_SoulSubsystem.MakeInteractPointData"]=[this](Call& c) {
        Instance* soul=vm->instance(arg(c,0));
        const Value* idv=soul ? prop(*vm,soul,"SoulID") : nullptr;
        const std::string id=idv ? idv->s : std::string();
        if (!soul || id.empty()) { c.result=Value{}; return; }
        Instance* effect=make(-1,-1,"BCS_RewardEffect_AcquireSoul");
        Value sid=nameValue(id);
        sid.name="SoulID";
        effect->values["SoulID"]=sid;
        Value data=makeSoulPointData(*vm,effect,soul,id,soulEffectiveCoin(soul));
        if (c.args.size()>1 && c.args[1]) {
            Value& out=*c.args[1];
            Value assigned=data;
            vm::assign(out,assigned);
        }
        c.result=data;
        c.result.name.clear();
    };
    // Passive sums used by the match (r035_soul.md 3, 7.5).
    m.natives["BCS_PlayerProgressSubsystem.GetHandLimit"]=[this](Call& c) {
        Instance* progress=soulProgress();
        if (progress && !progress->values.count("@levelApplied")) {
            Value r;
            callNative(*vm,progress,"BCS_PlayerProgressSubsystem.GetBaseAlcoholMax",{},r);
        }
        const std::int64_t base=progress ? intProp(*vm,progress,"BaseHandLimit",0) : 0;
        c.result=makeInt(std::max<std::int64_t>(0,base+soulHandLimitBonus()));
    };
    // ---- BCS_RewardEffect_AcquireSoul (r035_soul.md 1.5) -------------------------------
    m.natives["BCS_RewardEffect_AcquireSoul.CanActivate"]=[this](Call& c) {
        const Value* v=c.self ? prop(*vm,c.self,"SoulID") : nullptr;
        c.result=makeBool(v ? soulCanAcquire(v->s) : false);
    };
    m.natives["BCS_RewardEffect_AcquireSoul.Activate"]=[this](Call& c) {
        Instance* e=c.self;
        if (!e || std::find(effects.begin(),effects.end(),e)!=effects.end()) return;
        const Value* idv=prop(*vm,e,"SoulID");
        const std::string id=idv ? idv->s : std::string();
        Instance* search=searchSubsystem();
        Instance* actor=nullptr;
        if (auto it=e->values.find("@point"); it!=e->values.end()) actor=vm->instance(it->second);
        if (!actor && search) {
            auto it=search->values.find("CurrentInteractingObject");
            if (it!=search->values.end()) actor=vm->instance(it->second);
        }
        if (search && actor && !actor->destroyed) search->values["@soulActor"]=makeObject(actor);
        Instance* soul=soulFindByID(id);
        const Value* scriptProp=soul ? prop(*vm,soul,"AcquireScript") : nullptr;
        const bool ok=soulAcquire(id);
        if (ok) {
            if (search) search->values["@skipNextCost"]=makeBool(true);
            int script=-1;
            if (scriptProp && (scriptProp->object>=0 || !scriptProp->s.empty())) script=vm->resolve(*scriptProp);
            if (script<0) {
                Value path;
                path.kind=Kind::softObject;
                if (id=="SOULS_SPECIAL_SILVER01") path.s=silverAcquireScript;
                else if (id=="SOULS_SPECIAL_GOLD01") path.s=goldAcquireScript;
                else path.s=chobi->settings.count("DefaultSoulAcquireScript") ? chobi->settings["DefaultSoulAcquireScript"] : defaultAcquireScript;
                script=vm->resolve(path);
            }
            set(e,"bIsActive",makeBool(true));
            if (vm->trace) vm->trace("soul effect acquire "+id+" script "+(script>=0 ? vm->objects.all[std::size_t(script)].name : std::string("none")));
            if (script<0) {
                set(e,"bIsActive",makeBool(false));
                Value self=makeObject(e);
                auto it=e->values.find("OnEndedDelegate");
                if (it!=e->values.end()) vm->broadcast(it->second,{&self});
                return;
            }
            chobi->start(script);
            effects.push_back(e);
        } else {
            if (vm->trace) vm->trace("soul effect cannot acquire "+id);
            set(e,"bIsActive",makeBool(false));
            Value self=makeObject(e);
            auto it=e->values.find("OnEndedDelegate");
            if (it!=e->values.end()) vm->broadcast(it->second,{&self});
        }
    };
    // ---- BCS_InteractObjectReward soul choice (r035_soul.md 1.4) ------------------------
    auto choiceText=[this](Call& c,bool accept) {
        const Value& def=arg(c,0);
        const Value* data=c.self ? prop(*vm,c.self,"InteractPointData") : nullptr;
        const Value* t=data ? data->field(accept ? "ChoiceAcceptText" : "ChoiceRejectText") : nullptr;
        const bool empty=!t || t->kind==Kind::unknown || textEmpty(vm->objects,*t,vm->language);
        c.result=empty ? def : *t;
        c.result.name.clear();
    };
    m.natives["BCS_InteractObjectReward.GetChoiceAcceptText"]=[choiceText](Call& c) { choiceText(c,true); };
    m.natives["BCS_InteractObjectReward.GetChoiceRejectText"]=[choiceText](Call& c) { choiceText(c,false); };
    // 0x144DC8D80: the line of the choice leaves the screen (closed without taking the reward).
    m.natives["BCS_InteractObjectReward.ClearChoiceDialogueText"]=[this](Call&) { chobi->dialogue(nullptr); };
    for (const char* n:{"BCS_InteractObjectReward.ShowChoiceDialogueText",
                        "BCS_InteractObjectReward.ShowSoulWithFade","BCS_InteractObjectReward.HideSoulWithFade",
                        "BCS_InteractObjectReward.ChobiStopAura"})
        m.natives[n]=[](Call&) {};
    // ---- ChobiScript CallFunction (CS_Search_InteractSoul / CS_Search_AcquireSoul) ------
    chobiCommands["CBS_Command_CallFunction"]=[this](int object) {
        const Value* fn=vm->objects.property(object,"FunctionName");
        if (!fn || fn->s.empty()) return;
        Instance* search=searchSubsystem();
        Instance* target=nullptr;
        if (search) {
            auto it=search->values.find("@soulActor");
            if (it!=search->values.end()) target=vm->instance(it->second);
            if (!target) {
                auto cur=search->values.find("CurrentInteractingObject");
                if (cur!=search->values.end()) target=vm->instance(cur->second);
            }
        }
        if (!target) target=searchFocus;
        if (!target || target->destroyed) {
            if (vm->trace) vm->trace("soul call function "+fn->s+" skipped (no target)");
            return;
        }
        if (vm->trace) vm->trace("soul call function "+fn->s+" on "+target->cls);
        const bool choice=fn->s=="ShowChoiseWidget";
        vm->event(target,fn->s);
        if (!choice) return;
        bool shown=false;
        if (screen) for (auto& v:screen->viewport) {
            pv::ui::Widget* w=v.second;
            if (!w || w->classObject<0) continue;
            const auto& ob=vm->objects.all[std::size_t(w->classObject)];
            if (ob.package.find("WB_Choise")!=std::string::npos || ob.name.find("WB_Choise")!=std::string::npos) { shown=true; break; }
        }
        if (!shown) {
            if (vm->trace) vm->trace("soul choice widget not shown");
            return;
        }
        if (search) {
            search->values["@soulChoicePrev"]=makeBool(playerControl);
            search->values["@soulChoice"]=makeBool(true);
            search->values["@soulActor"]=makeObject(target);
        }
        if (chobi->playerControl) chobi->playerControl(false);
        else playerControl=false;
        if (vm->trace) vm->trace("soul choice shown");
    };
    vm->tickers.push_back([this](double) { if (!vm->paused) soulTick(); });
}
}

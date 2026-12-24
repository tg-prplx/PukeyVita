// Fam's rule gauge (R035): BCS_MainGameSubsystem.AddFamRuleGauge, GetFamRuleGauge, IsFamRuleGaugeFull,
// PayFamRuleChangeCost and the rule change of the bartender, reproduced from the x64 code
// (build/code/r035_rule.md). attachRule runs after attachBoard: natives set here replace the stubs.
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::io::Kind;
namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }
bool given(const Value* v) { return v && v->kind!=Kind::unknown; }
std::int64_t clampInt(std::int64_t v) { return std::max<std::int64_t>(0,std::min<std::int64_t>(2147483647,v)); }
const char* const ruleFor="/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule";
}

void MainGame::attachRule() {
    Machine& m=*vm;
    auto sub=[this] { return vm->wrap(std::string("BCS_MainGameSubsystem")); };
    auto rule=[this] {
        vm->require(ruleFor);
        return vm->wrap(vm->objects.find(ruleFor,"DA_MainGameRule"));
    };
    auto field=[this](Instance* i,const char* n)->const Value* {
        if (!i) return nullptr;
        const Value* v=vm->get(i,n);
        return given(v) ? v : nullptr;
    };
    // FamRuleGaugeMax of the rule; the C++ constructor's 3 when the asset does not serialize it
    // (x64 0x144DF1750 / 0x144DF7260).
    auto maxGauge=[this,rule,field]() -> std::int64_t {
        const Value* v=field(rule(),"FamRuleGaugeMax");
        if (!v) return 3;
        return std::max<std::int64_t>(1,integer(*v));
    };
    auto extraKey="@famRuleGaugeExtra";
    auto boostKey="@famRuleGaugeBoost";
    auto boostObjKey="@famRuleGaugeBoostObj";
    auto gaugeOf=[sub]() -> std::int64_t {
        Instance* s=sub();
        return s && s->values.count("FamRuleGauge") ? integer(s->values["FamRuleGauge"]) : 0;
    };
    auto setGauge=[this,sub,maxGauge]() -> std::function<void(std::int64_t)> {
        return [this,sub,maxGauge](std::int64_t value) {
            Instance* s=sub();
            if (!s) return;
            const std::int64_t mx=maxGauge();
            value=std::max<std::int64_t>(0,std::min<std::int64_t>(value,mx));
            const std::int64_t old=s->values.count("FamRuleGauge") ? integer(s->values["FamRuleGauge"]) : 0;
            if (old==value) return;
            set(s,"FamRuleGauge",makeInt(value));
            if (vm->trace) vm->trace("fam rule gauge "+std::to_string(old)+" -> "+std::to_string(value)+"/"+std::to_string(mx));
            Value a=makeInt(value), b=makeInt(mx);
            Value d=*vm->get(s,"OnChangedFamRuleGauge");
            vm->broadcast(d,{&a,&b});
        };
    }();
    // AddFamRuleGauge(Count) (x64 0x144DEB200): current + overflow + Count, the part above the
    // maximum is kept in +0x634 (overflow), the gauge is clamped to 0..max and broadcast.
    auto addGauge=[this,sub,maxGauge,setGauge,extraKey](std::int64_t delta) {
        if (delta<=0) return;
        Instance* s=sub();
        if (!s) return;
        const std::int64_t mx=maxGauge();
        const std::int64_t cur=s->values.count("FamRuleGauge") ? integer(s->values["FamRuleGauge"]) : 0;
        const std::int64_t extra=s->values.count(extraKey) ? integer(s->values[extraKey]) : 0;
        const std::int64_t total=cur+extra+delta;
        set(s,extraKey,makeInt(std::max<std::int64_t>(0,std::min<std::int64_t>(2147483647,total-mx))));
        setGauge(total<mx ? total : mx);
    };
    // ResetFamRuleGauge (x64 0x144DF5D80): one reset consumes the gauge (or, when the gauge is
    // full and there is overflow, consumes one maximum of the overflow and stays full).
    auto resetGauge=[this,sub,maxGauge,setGauge,extraKey] {
        Instance* s=sub();
        if (!s) return;
        const std::int64_t mx=maxGauge();
        const std::int64_t cur=s->values.count("FamRuleGauge") ? integer(s->values["FamRuleGauge"]) : 0;
        std::int64_t extra=s->values.count(extraKey) ? integer(s->values[extraKey]) : 0;
        if (cur>=mx && extra>0) {
            extra-=std::min(extra,mx);
            set(s,extraKey,makeInt(extra));
            setGauge(mx);
            if (vm->trace) vm->trace("fam rule gauge reset (overflow "+std::to_string(extra)+")");
        } else {
            set(s,extraKey,makeInt(0));
            setGauge(0);
            if (vm->trace) vm->trace("fam rule gauge reset");
        }
    };
    m.natives["BCS_MainGameSubsystem.AddFamRuleGauge"]=[addGauge](Call& c) { addGauge(integer(arg(c,0))); };
    m.natives["BCS_MainGameSubsystem.GetFamRuleGauge"]=[gaugeOf](Call& c) { c.result=makeInt(gaugeOf()); };
    m.natives["BCS_MainGameSubsystem.GetFamRuleGaugeMax"]=[maxGauge](Call& c) { c.result=makeInt(maxGauge()); };
    m.natives["BCS_MainGameSubsystem.IsFamRuleGaugeFull"]=[gaugeOf,maxGauge](Call& c) {
        c.result=makeBool(gaugeOf()>=maxGauge());
    };
    m.natives["BCS_MainGameSubsystem.ResetFamRuleGauge"]=[resetGauge](Call&) { resetGauge(); };
    // FamRuleGauge boost (+0x638 multiplier, +0x63C weak object): set by
    // BCS_FamSkillAbility_MultiplyGlassAlcohol through 0x144DF72D0; valid only while the object
    // is alive, otherwise the multiplier is 1.
    auto boostValue=[this,sub,boostKey,boostObjKey,maxGauge]() -> std::int64_t {
        (void)maxGauge;
        Instance* s=sub();
        if (!s) return 1;
        const auto it=s->values.find(boostObjKey);
        if (it==s->values.end()) return 1;
        Instance* obj=vm->instance(it->second);
        if (!obj || obj->destroyed) return 1;
        const auto b=s->values.find(boostKey);
        return b==s->values.end() ? 1 : std::max<std::int64_t>(1,integer(b->second));
    };
    auto setBoost=[this,sub,boostKey,boostObjKey,setGauge](Instance* obj,std::int64_t count) {
        Instance* s=sub();
        if (!s) return;
        if (!obj || obj->destroyed) { set(s,boostObjKey,makeObject(nullptr)); set(s,boostKey,makeInt(1)); return; }
        set(s,boostObjKey,makeObject(obj));
        set(s,boostKey,makeInt(std::max<std::int64_t>(1,std::min<std::int64_t>(2147483647,count))));
        (void)setGauge;
        if (vm->trace) vm->trace("fam rule gauge boost x"+std::to_string(count)+" by "+obj->cls);
    };
    // ---- Fam skill suggestion, cost and application (R035) --------------------------------
    // All fields below live in the subsystem's VM variables under the UPROPERTY names where the
    // original has them (LastSuggestedFamSkill*, CurrentFamSkill*, FamRuleGauge) and @famRule*
    // for C++ members without a UPROPERTY. See build/code/r035_rule.md for the x64 mapping.
    auto prop=[this](Instance* i,const char* n)->const Value* {
        if (!i) return nullptr;
        auto it=i->values.find(n);
        if (it!=i->values.end() && it->second.kind!=Kind::unknown) return &it->second;
        if (i->object>=0) return vm->objects.property(i->object,n);
        return nullptr;
    };
    auto propInt=[prop](Instance* i,const char* n,std::int64_t def)->std::int64_t {
        const Value* v=prop(i,n); return given(v)?integer(*v):def;
    };
    auto propNum=[prop](Instance* i,const char* n,double def)->double {
        const Value* v=prop(i,n); return given(v)?number(*v):def;
    };
    auto propFlag=[prop](Instance* i,const char* n,bool def)->bool {
        const Value* v=prop(i,n); return given(v)?truth(*v):def;
    };
    auto vint=[](const Value* v,std::int64_t def)->std::int64_t { return given(v)?integer(*v):def; };
    auto vnum=[](const Value* v,double def)->double { return given(v)?number(*v):def; };
    auto vflag=[](const Value* v,bool def)->bool { return given(v)?truth(*v):def; };
    auto progress=[this]() { return vm->wrap(std::string("BCS_PlayerProgressSubsystem")); };
    auto getObj=[this,sub](const char* n)->Instance* {
        Instance* s=sub();
        if (!s) return nullptr;
        auto it=s->values.find(n);
        return it==s->values.end() ? nullptr : vm->instance(it->second);
    };
    auto callNative=[this](Instance* self,const std::string& key,std::vector<Value> values,Value& result)->bool {
        auto it=vm->natives.find(key);
        if (it==vm->natives.end()) return false;
        std::vector<Value*> refs;
        for (auto& v:values) refs.push_back(&v);
        const std::string name=key.substr(key.find('.')+1);
        Call c{*vm,self,refs,result,name,&key};
        it->second(c);
        return true;
    };
    auto currentGameLevel=[progress,propInt]() -> std::int64_t {
        Instance* p=progress();
        return std::max<std::int64_t>(1,p ? propInt(p,"CurrentGameLevel",1) : 1);
    };
    auto famTableLevel=[this] { return this->famTableLevel(); };            // 0x144E0AE40
    auto famLevelData=[this,rule,prop,famTableLevel]() -> Instance* {
        const Value* levels=prop(rule(),"GameLevelDatas");
        if (!levels || levels->items.empty()) return nullptr;
        const std::int64_t table=famTableLevel();
        if (table<1 || table>std::int64_t(levels->items.size())) return nullptr;
        return vm->instance(levels->items[std::size_t(table-1)]);
    };
    auto famAlcohol=[this,sub,propInt]() -> std::pair<std::int64_t,std::int64_t> {
        Instance* main=sub();
        Instance* bartender=main ? vm->instance(*vm->get(main,"Bartender")) : nullptr;
        Instance* status=bartender ? vm->instance(*vm->get(bartender,"DrinkerStatus")) : nullptr;
        return {propInt(status,"AlcoholCurrent",0),propInt(status,"AlcoholMax",0)};
    };
    auto unlockedDrinks=[this,progress,prop,propFlag,callNative]() -> std::vector<Instance*> {
        std::vector<Instance*> out;
        Instance* p=progress();
        if (!p) return out;
        if (!p->values.count("UnlockedDrinks")) {
            Value r;
            callNative(p,"BCS_PlayerProgressSubsystem.GetUnlockedDrinks",{},r);
        }
        if (const Value* list=prop(p,"UnlockedDrinks"))
            for (const Value& v:list->items) if (Instance* d=vm->instance(v)) out.push_back(d);
        (void)propFlag;
        return out;
    };
    // BCS_FamSkillItemDataAsset availability (x64 0x144DCDDE0 + 0x144DCE480):
    // RequiredUnlockedSpecialDrinkCount, RequiredUnlockedDrinks and RequiredFamAlcoholPercent.
    auto skillAvailable=[this,prop,propInt,propFlag,unlockedDrinks,famAlcohol](Instance* skill)->bool {
        if (!skill) return false;
        if (!propFlag(skill,"bIsEnabled",true)) return false;
        const std::vector<Instance*> unlocked=unlockedDrinks();
        const std::int64_t needSpecial=propInt(skill,"RequiredUnlockedSpecialDrinkCount",0);
        if (needSpecial>0) {
            std::int64_t have=0;
            for (Instance* d:unlocked) if (propFlag(d,"bIsSpecial",false)) ++have;
            if (have<needSpecial) return false;
        }
        if (const Value* req=prop(skill,"RequiredUnlockedDrinks")) {
            for (const Value& rv:req->items) {
                Instance* want=vm->instance(rv);
                if (!want) return false;
                const std::int64_t wantId=propInt(want,"DrinkID",0);
                const std::string wantName=want->object>=0 ? vm->objects.all[std::size_t(want->object)].name : std::string();
                bool found=false;
                for (Instance* d:unlocked) {
                    if (d==want) { found=true; break; }
                    if (wantId>0 && propInt(d,"DrinkID",-1)==wantId) { found=true; break; }
                    if (!wantName.empty() && d->object>=0 && vm->objects.all[std::size_t(d->object)].name==wantName) { found=true; break; }
                }
                if (!found) return false;
            }
        }
        const Value* hard=hardModifiers();                  // 0x144DE6360
        const Value* free=hard ? hard->field("FamSkillsIgnoringFamAlcoholCondition") : nullptr;
        const std::int64_t percent=propInt(skill,"RequiredFamAlcoholPercent",0);
        if (percent>0 && !(free && std::any_of(free->items.begin(),free->items.end(),[&](const Value& v) { return vm->instance(v)==skill; }))) {
            const auto [cur,max]=famAlcohol();
            if (max<=0 || cur*100<percent*max) return false;
        }
        return true;
    };
    auto weightScaling=[](std::int64_t mode,std::int64_t cur,std::int64_t max)->double {
        if (mode==1) return max>0 ? std::max(0.0,std::min(1.0,double(cur)/double(max))) : 0.0;
        if (mode==2) return (max>0 && 2*cur>=max) ? 2.0 : 1.0;
        return 1.0;
    };
    // 0x144DE6270 and 0x144DE5F80: the multiplier of a skill in one of the lists of HardModifiers.
    auto hardWeight=[this](const char* list,Instance* skill)->double {
        const Value* hard=hardModifiers();
        const Value* all=hard && skill ? hard->field(list) : nullptr;
        if (all) for (const Value& e:all->items) {
            const Value* item=e.field("SkillItem");
            const Value* x=e.field("Multiplier");
            if (item && x && vm->instance(*item)==skill) return std::isfinite(number(*x)) && number(*x)>=0 ? number(*x) : 1.0;
        }
        return 1.0;
    };
    struct FamCand { Instance* skill=nullptr; double weight=0; };
    struct FamComboCand { const Value* entry=nullptr; Instance* skill=nullptr; Instance* partner=nullptr; double weight=0; };
    // Weighted FamSkillItems of the current FamTableLevel (x64 0x144DF6320 0x44DF64BE..0x44DF65C2),
    // or the rule's FamSkillItemDataAssets when there is no level asset.
    auto famCandidates=[this,rule,prop,propFlag,skillAvailable,famAlcohol,famLevelData,weightScaling,hardWeight,vnum,vint]() -> std::vector<FamCand> {
        std::vector<FamCand> out;
        const auto [cur,max]=famAlcohol();
        Instance* levelData=famLevelData();
        const Value* items=levelData ? prop(levelData,"FamSkillItems") : nullptr;
        if (items) {
            for (const Value& e:items->items) {
                const double base=vnum(e.field("Weight"),0);
                if (!std::isfinite(base) || base<=0) continue;
                const Value* sv=e.field("SkillItem");
                Instance* skill=sv ? vm->instance(*sv) : nullptr;
                if (!skill || !propFlag(skill,"bIsEnabled",true) || !skillAvailable(skill)) continue;
                const std::int64_t mode=vint(e.field("WeightScaling"),0);
                double weight=base*weightScaling(mode,cur,max)*hardWeight("FamSkillWeightMultipliers",skill);
                if (!std::isfinite(weight) || weight<0) weight=0;
                if (weight<=0) continue;
                out.push_back({skill,weight});
            }
            return out;
        }
        if (const Value* assets=prop(rule(),"FamSkillItemDataAssets"))
            for (const Value& sv:assets->items) {
                Instance* skill=vm->instance(sv);
                if (!skill || !propFlag(skill,"bIsEnabled",true) || !skillAvailable(skill)) continue;
                out.push_back({skill,1.0});
            }
        return out;
    };
    auto pickWeighted=[this](const std::vector<FamCand>& c)->Instance* {
        if (c.empty()) return nullptr;
        double total=0;
        for (const FamCand& x:c) total+=std::max(0.0,x.weight);
        if (!(total>0)) return c[std::size_t(vm->random()%c.size())].skill;
        const double r=double(vm->random())/4294967296.0*total;
        double sum=0;
        for (const FamCand& x:c) if (x.weight>0) {
            sum+=x.weight;
            if (r<=sum) return x.skill;
        }
        return c.back().skill;
    };
    // Combo suggestion (x64 0x144DF3690): weighted FamSkillCombos of the level; a random-pair entry
    // needs two distinct eligible skills. A fixed combo's skill and partner must both be eligible.
    auto tryCombo=[this,prop,skillAvailable,famAlcohol,famLevelData,weightScaling,famCandidates,pickWeighted,hardWeight,vnum,vint,vflag](
        Instance** outSkill,Instance** outPartner,bool* outFlag,std::int64_t* outCost)->bool {
        Instance* levelData=famLevelData();
        if (!levelData) return false;
        const Value* combos=prop(levelData,"FamSkillCombos");
        if (!combos || combos->items.empty()) return false;
        const auto [cur,max]=famAlcohol();
        const std::vector<FamCand> cands=famCandidates();
        auto eligible=[&](Instance* s) {
            for (const FamCand& x:cands) if (x.skill==s) return true;
            return false;
        };
        std::vector<FamComboCand> cc;
        for (const Value& e:combos->items) {
            const double base=vnum(e.field("Weight"),0);
            if (!std::isfinite(base) || base<=0) continue;
            const double weight=base*weightScaling(vint(e.field("WeightScaling"),0),cur,max);
            if (!std::isfinite(weight) || weight<=0) continue;
            const bool randomPair=vflag(e.field("bRandomPair"),false);
            if (randomPair) {
                if (cands.size()>=2) cc.push_back({&e,nullptr,nullptr,weight});
                continue;
            }
            const Value* sv=e.field("SkillItem");
            Instance* skill=sv ? vm->instance(*sv) : nullptr;
            if (!skill || !eligible(skill)) continue;
            const Value* pv=e.field("PartnerSkillItem");
            Instance* partner=pv ? vm->instance(*pv) : nullptr;
            if (partner && (partner==skill || !eligible(partner))) continue;
            double factor=1;
            for (Instance* s:{skill,partner}) for (const char* list:{"FamSkillWeightMultipliers","FamSkillComboWeightMultipliers"}) factor*=hardWeight(list,s);
            if (weight*factor>0) cc.push_back({&e,skill,partner,weight*factor});
        }
        if (cc.empty()) return false;
        double total=0;
        for (const FamComboCand& x:cc) total+=x.weight;
        const double r=double(vm->random())/4294967296.0*total;
        const FamComboCand* chosen=&cc.back();
        double sum=0;
        for (const FamComboCand& x:cc) {
            sum+=x.weight;
            if (r<=sum) { chosen=&x; break; }
        }
        const bool randomPair=vflag(chosen->entry->field("bRandomPair"),false);
        Instance* skill=chosen->skill;
        Instance* partner=chosen->partner;
        if (randomPair) {
            skill=pickWeighted(cands);
            std::vector<FamCand> rest;
            for (const FamCand& x:cands) if (x.skill!=skill) rest.push_back(x);
            partner=pickWeighted(rest);
            if (!skill || !partner) return false;
        }
        *outSkill=skill;
        *outPartner=partner;
        *outFlag=true;
        *outCost=vint(chosen->entry->field("ChangeCost"),-1);
        (void)skillAvailable;
        return skill!=nullptr;
    };
    // 0x144DF6320: weighted single skill or a combo. outSkill is returned, outPartner/outComboFlag/
    // outCost are the other three outputs; outCost is -1 for single suggestions.
    auto generate=[this,sub,prop,propNum,famLevelData,famAlcohol,famCandidates,pickWeighted,tryCombo](
        bool allowPair,Instance** outPartner,bool* outFlag,std::int64_t* outCost)->Instance* {
        *outPartner=nullptr;
        *outFlag=false;
        *outCost=-1;
        bool wantCombo=allowPair;
        if (!wantCombo) {
            Instance* ld=famLevelData();
            if (ld) {
                const Value* combos=prop(ld,"FamSkillCombos");
                if (combos && !combos->items.empty()) {
                    double base=propNum(ld,"FamSkillComboBaseChance",0.0);
                    if (!std::isfinite(base)) base=0;
                    base=std::max(0.0,std::min(1.0,base));
                    const auto [cur,max]=famAlcohol();
                    const double ratio=max>0 ? std::max(0.0,std::min(1.0,double(cur)/double(max))) : 0.0;
                    const double chance=base*ratio;
                    if (chance>0 && double(vm->random())/4294967296.0<chance) wantCombo=true;
                }
            }
        }
        Instance* skill=nullptr;
        if (wantCombo && tryCombo(&skill,outPartner,outFlag,outCost) && skill) return skill;
        *outPartner=nullptr;
        *outFlag=false;
        *outCost=-1;
        return pickWeighted(famCandidates());
    };
    auto setLast=[sub](Instance* skill,Instance* partner,bool flag,std::int64_t cost) {
        Instance* s=sub();
        if (!s) return;
        set(s,"LastSuggestedFamSkill",makeObject(skill));
        set(s,"LastSuggestedFamSkillPartner",makeObject(partner));
        set(s,"@famRulePartnerFlag",makeBool(flag));
        set(s,"@famRuleLastCost",makeInt(cost));
    };
    auto clearPending=[sub] {
        Instance* s=sub();
        if (!s) return;
        set(s,"@famRulePendingSkill",makeObject(nullptr));
        set(s,"@famRulePendingPartner",makeObject(nullptr));
        set(s,"@famRulePendingFlag",makeBool(false));
        set(s,"@famRulePendingCost",makeInt(-1));
        set(s,"@famRulePendingTurn",makeInt(-1));
        set(s,"@famRulePendingValid",makeBool(false));
    };
    auto syncTurn=[sub,propInt,clearPending]() -> std::int64_t {
        Instance* s=sub();
        if (!s) return 0;
        const std::int64_t turn=propInt(s,"CurrentTurn",0);
        const std::int64_t seen=s->values.count("@famRuleChangeTurn") ? integer(s->values["@famRuleChangeTurn"]) : -1;
        if (seen!=turn) {
            set(s,"@famRuleChangeTurn",makeInt(turn));
            set(s,"@famRuleChangeCount",makeInt(0));
            clearPending();
        }
        return turn;
    };
    auto famCostMultiplier=[this] { return hardModifier("FamRuleChangeCostMultiplier"); };
    auto rerollBaseCost=[this,progress,rule,prop,propInt,currentGameLevel,vint]() -> std::int64_t {
        Instance* p=progress();
        if (!p) return 10;
        Instance* ld=nullptr;
        const Value* levels=prop(rule(),"GameLevelDatas");
        if (levels && !levels->items.empty()) {
            const std::int64_t idx=std::max<std::int64_t>(0,std::min<std::int64_t>(currentGameLevel()-1,std::int64_t(levels->items.size())-1));
            ld=vm->instance(levels->items[std::size_t(idx)]);
        }
        if (!ld) return 10;
        if (const Value* rounds=prop(ld,"Rounds")) {
            if (!rounds->items.empty()) {
                std::int64_t idx=std::max<std::int64_t>(1,propInt(p,"CurrentLevelWinCount",0)+1);
                idx=std::min<std::int64_t>(idx,std::int64_t(rounds->items.size()));
                const Value& rd=rounds->items[std::size_t(idx-1)];
                const std::int64_t ov=vint(rd.field("RerollCostBaseOverride"),0);
                if (ov>0) return ov;
            }
        }
        const Value* base=prop(ld,"RerollCostBase");
        return given(base) ? integer(*base) : 10;
    };
    auto findSkillCost=[this,prop,famLevelData,vint](Instance* skill) -> std::int64_t {
        Instance* ld=famLevelData();
        if (!ld || !skill) return -1;
        const Value* items=prop(ld,"FamSkillItems");
        if (!items) return -1;
        for (const Value& e:items->items) {
            const Value* sv=e.field("SkillItem");
            Instance* s=sv ? vm->instance(*sv) : nullptr;
            if (s!=skill) continue;
            return vint(e.field("ChangeCost"),-1);
        }
        return -1;
    };
    auto findComboCost=[this,prop,famLevelData,vint,vflag](Instance* skill,Instance* partner) -> std::int64_t {
        Instance* ld=famLevelData();
        if (!ld || !skill) return -1;
        const Value* combos=prop(ld,"FamSkillCombos");
        if (!combos) return -1;
        for (const Value& e:combos->items) {
            if (vflag(e.field("bRandomPair"),false)) continue;
            const Value* sv=e.field("SkillItem");
            Instance* s=sv ? vm->instance(*sv) : nullptr;
            if (s!=skill) continue;
            const Value* pv=e.field("PartnerSkillItem");
            Instance* p=pv ? vm->instance(*pv) : nullptr;
            if (partner ? p!=partner : p!=nullptr) continue;
            return vint(e.field("ChangeCost"),-1);
        }
        return -1;
    };
    // GetFamRuleChangeCost (x64 0x144DF14F0).
    auto getCost=[this,sub,prop,propNum,getObj,famLevelData,findSkillCost,findComboCost,
                  syncTurn,famCostMultiplier,rerollBaseCost]() -> std::int64_t {
        Instance* s=sub();
        if (!s) return 0;
        syncTurn();
        Instance* lastSkill=getObj("LastSuggestedFamSkill");
        Instance* lastPartner=getObj("LastSuggestedFamSkillPartner");
        const bool partnerFlag=s->values.count("@famRulePartnerFlag") && truth(s->values["@famRulePartnerFlag"]);
        Instance* ld=famLevelData();
        std::int64_t explicitCost=-1;
        if (partnerFlag || lastPartner) {
            const Value* combos=ld ? prop(ld,"FamSkillCombos") : nullptr;
            if (combos && !combos->items.empty()) {
                explicitCost=s->values.count("@famRuleLastCost") ? integer(s->values["@famRuleLastCost"]) : -1;
                if (explicitCost==-1) explicitCost=findComboCost(lastSkill,lastPartner);
            } else explicitCost=findSkillCost(lastSkill);
        } else explicitCost=findSkillCost(lastSkill);
        double used=propNum(s,"CoinUsedMultiplier",1.0);
        if (!std::isfinite(used) || used<0) used=1.0;
        double diff=famCostMultiplier();
        if (!std::isfinite(diff) || diff<0) diff=1.0;
        double value=0;
        if (explicitCost!=-1) {
            value=double(std::max<std::int64_t>(0,explicitCost))*used*diff;
        } else {
            const std::int64_t count=std::max<std::int64_t>(0,(s->values.count("@famRuleChangeCount") ? integer(s->values["@famRuleChangeCount"]) : 0)+1);
            const std::int64_t base=rerollBaseCost();
            value=double(count)*double(std::max<std::int64_t>(0,base))*used*diff;
        }
        if (!std::isfinite(value)) return 0;
        value=std::floor(value);
        const std::int64_t result=clampInt(std::int64_t(std::max(0.0,std::min(2147483647.0,value))));
        if (vm->trace) vm->trace("fam rule cost "+std::to_string(result)+" (explicit "+std::to_string(explicitCost)+")");
        return result;
    };
    // SelectRandomFamSkillItem (x64 0x144DF6C70): a pending suggestion generated by the previous
    // PayFamRuleChangeCost is returned once; otherwise a new one is generated.
    auto selectRandom=[this,sub,propInt,getObj,generate,setLast,clearPending]() -> Instance* {
        Instance* s=sub();
        if (!s) return nullptr;
        const std::int64_t turn=propInt(s,"CurrentTurn",0);
        const bool pending=s->values.count("@famRulePendingValid") && truth(s->values["@famRulePendingValid"]);
        const std::int64_t pendingTurn=s->values.count("@famRulePendingTurn") ? integer(s->values["@famRulePendingTurn"]) : -1;
        Instance* pendingSkill=getObj("@famRulePendingSkill");
        Instance* skill=nullptr;
        Instance* partner=nullptr;
        bool flag=false;
        std::int64_t cost=-1;
        if (pending && pendingTurn==turn && pendingSkill) {
            skill=pendingSkill;
            partner=getObj("@famRulePendingPartner");
            flag=s->values.count("@famRulePendingFlag") && truth(s->values["@famRulePendingFlag"]);
            cost=s->values.count("@famRulePendingCost") ? integer(s->values["@famRulePendingCost"]) : -1;
            clearPending();
        } else {
            clearPending();
            skill=generate(false,&partner,&flag,&cost);
        }
        setLast(skill,partner,flag,cost);
        if (vm->trace) vm->trace("fam rule suggest skill "+(skill ? std::to_string(propInt(skill,"SkillItemID",0)) : std::string("none"))+
                                 " partner "+(partner ? std::to_string(propInt(partner,"SkillItemID",0)) : std::string("none"))+
                                 " cost "+std::to_string(cost));
        return skill;
    };
    // ApplyFamSkillCombo (x64 0x144DEBAE0): CurrentFamSkill/CurrentFamSkills and ActiveSkills of
    // the Fam skill type (1). Fam abilities are activated below by their own effects.
    auto setBoostUse=setBoost;
    auto applyFamEffects=[this,prop,propNum,setBoostUse,sub](Instance* skill,Instance* bartender) {
        if (!skill) return;
        const Value* map=prop(skill,"SkillDataMap");
        if (!map) return;
        for (const Value& e:map->items) {
            if (e.items.size()!=2 || integer(e.items[0])!=1) continue;
            const Value* ranks=e.items[1].field("RankDataMap");
            if (!ranks) continue;
            for (const Value& r:ranks->items) {
                if (r.items.size()!=2 || integer(r.items[0])!=0) continue;
                const Value* effects=r.items[1].field("SkillEffects");
                if (!effects) continue;
                for (const Value& ev:effects->items) {
                    Instance* fx=vm->instance(ev);
                    if (!fx) continue;
                    const Value* ac=prop(fx,"FamAbilityClass");
                    if (!ac) continue;
                    const std::int64_t mag=std::llround(propNum(fx,"EventMagnitude",0.0));
                    std::string clsName;
                    if (ac->kind==Kind::object && ac->object>=0) clsName=vm->objects.all[std::size_t(ac->object)].name;
                    else if (ac->instance) clsName=ac->instance->cls;
                    else {
                        const std::string& s=ac->s;
                        const auto at=s.find_last_of("./:");
                        clsName=at==std::string::npos ? s : s.substr(at+1);
                    }
                    if (clsName.rfind("BCS_FamSkillAbility",0)==0) {
                        Instance* ability=make(-1,-1,clsName);
                        set(ability,"Multiplier",makeFloat(double(mag)));
                        set(ability,"FamRuleGaugeMultiplier",makeInt(0));
                        if (clsName=="BCS_FamSkillAbility_MultiplyGlassAlcohol") {
                            setBoostUse(ability,std::max<std::int64_t>(1,mag));
                            set(sub(),"@famGlassAlcoholMultiplier",makeInt(mag));
                        } else if (clsName=="BCS_FamSkillAbility_MultiplyCostCoin") {
                            set(sub(),"@famCostCoinMultiplier",makeInt(mag));
                        }
                        if (vm->trace) vm->trace("fam skill ability "+clsName+" x"+std::to_string(mag));
                        activateFamSkillNative(ability,clsName,mag);   // maingame_famskill.cpp
                        continue;
                    }
                    const int cls=vm->resolve(*ac);
                    if (cls>=0) {
                        const int handle=activate(cls,directorAsc(),nullptr,mag);
                        if (vm->trace) vm->trace("fam skill ability "+clsName+" #"+std::to_string(handle));
                    } else if (vm->trace) {
                        vm->trace("fam skill ability "+clsName+" not resolved");
                    }
                }
            }
        }
        (void)bartender;
    };
    auto applyCombo=[this,sub,prop,propInt,getObj,clearPending,callNative,setBoostUse,applyFamEffects](
        Instance* skill,Instance* partner,Instance* bartender) {
        Instance* s=sub();
        if (!s) return;
        clearPending();
        if (!skill) return;
        famSkillsEndAll("new fam rule");   // famskill
        if (partner==skill) partner=nullptr;
        set(s,"CurrentFamSkill",makeObject(skill));
        std::vector<Value> skills;
        skills.push_back(makeObject(skill));
        if (partner) skills.push_back(makeObject(partner));
        Value list;
        list.kind=Kind::array;
        list.name="CurrentFamSkills";
        list.items=skills;
        s->values["CurrentFamSkills"]=std::move(list);
        if (vm->trace) vm->trace("fam rule applied skill "+std::to_string(propInt(skill,"SkillItemID",0))+
                                 (partner ? " partner "+std::to_string(propInt(partner,"SkillItemID",0)) : std::string()));
        for (Instance* item:{skill,partner}) {
            if (!item) continue;
            Value r;
            callNative(item,"BCS_SkillItemDataAsset.ActiveSkills",{makeObject(bartender),makeInt(1)},r);
            applyFamEffects(item,bartender);
        }
        (void)getObj; (void)setBoostUse;
    };
    m.natives["BCS_MainGameSubsystem.SelectRandomFamSkillItem"]=[selectRandom](Call& c) {
        c.result=makeObject(selectRandom());
        c.result.name.clear();
    };
    m.natives["BCS_MainGameSubsystem.GetFamRuleChangeCost"]=[getCost](Call& c) { c.result=makeInt(getCost()); };
    // PayFamRuleChangeCost (x64 0x144DF3400): pays the current cost, increments the change count
    // and generates the next suggestion into Pending and LastSuggested.
    auto payCost=[this,sub,propInt,getCost,progress,getObj,generate,callNative,setLast]() -> std::int64_t {
        Instance* s=sub();
        if (!s) return 0;
        const std::int64_t cost=getCost();
        if (cost>0) {
            if (Instance* p=progress()) {
                Value r;
                callNative(p,"BCS_PlayerProgressSubsystem.AddCoin",{makeInt(-cost)},r);
            }
        }
        set(s,"@famRuleChangeCount",makeInt((s->values.count("@famRuleChangeCount") ? integer(s->values["@famRuleChangeCount"]) : 0)+1));
        const bool allowPair=getObj("LastSuggestedFamSkillPartner")!=nullptr;
        Instance* skill=nullptr;
        Instance* partner=nullptr;
        bool flag=false;
        std::int64_t nextCost=-1;
        skill=generate(allowPair,&partner,&flag,&nextCost);
        set(s,"@famRulePendingSkill",makeObject(skill));
        set(s,"@famRulePendingPartner",makeObject(partner));
        set(s,"@famRulePendingFlag",makeBool(flag));
        set(s,"@famRulePendingCost",makeInt(nextCost));
        set(s,"@famRulePendingTurn",makeInt(propInt(s,"CurrentTurn",0)));
        set(s,"@famRulePendingValid",makeBool(true));
        setLast(skill,partner,flag,nextCost);
        if (vm->trace) vm->trace("fam rule change paid "+std::to_string(cost)+
                                 ", next skill "+(skill ? std::to_string(propInt(skill,"SkillItemID",0)) : std::string("none"))+
                                 " cost "+std::to_string(nextCost));
        return cost;
    };
    m.natives["BCS_MainGameSubsystem.PayFamRuleChangeCost"]=[payCost](Call& c) { c.result=makeInt(payCost()); };
    auto mainBartender=[this,sub]() -> Instance* {
        Instance* s=sub();
        return s ? vm->instance(*vm->get(s,"Bartender")) : nullptr;
    };
    auto applySkill=[this,sub,getObj,applyCombo,mainBartender](Instance* skill) {
        Instance* partner=nullptr;
        if (skill) {
            Instance* last=getObj("LastSuggestedFamSkill");
            if (last==skill) partner=getObj("LastSuggestedFamSkillPartner");
        }
        applyCombo(skill,partner,mainBartender());
    };
    m.natives["BCS_MainGameSubsystem.ApplyFamSkill"]=[this,applySkill](Call& c) {
        applySkill(vm->instance(arg(c,0)));
    };
    m.natives["BCS_MainGameSubsystem.ApplyFamSkillCombo"]=[this,applyCombo,mainBartender](Call& c) {
        applyCombo(vm->instance(arg(c,0)),vm->instance(arg(c,1)),mainBartender());
    };
    m.natives["BCS_MainGameSubsystem.GetCurrentFamSkills"]=[sub](Call& c) {
        Value v;
        Instance* s=sub();
        if (s) {
            auto it=s->values.find("CurrentFamSkills");
            if (it!=s->values.end() && it->second.kind==Kind::array) v=it->second;
        }
        if (v.kind==Kind::unknown) v.kind=Kind::array;
        v.name.clear();
        c.result=std::move(v);
    };
    m.natives["BCS_MainGameSubsystem.GetSuggestedFamSkillPartner"]=[getObj](Call& c) {
        c.result=makeObject(getObj("LastSuggestedFamSkillPartner"));
        c.result.name.clear();
    };
    // BCS_PlayerProgressSubsystem.MarkFamRuleSuggestSeen (x64 0x144E0D400): true only the first
    // time the suggestion is seen (save flag +0x178 in the original, kept here per progress).
    m.natives["BCS_PlayerProgressSubsystem.MarkFamRuleSuggestSeen"]=[this,progress](Call& c) {
        Instance* p=progress();
        if (!p) { c.result=makeBool(false); return; }
        if (p->values.count("@famRuleSuggestSeen") && truth(p->values["@famRuleSuggestSeen"])) {
            c.result=makeBool(false);
            return;
        }
        p->values["@famRuleSuggestSeen"]=makeBool(true);
        if (vm->trace) vm->trace("fam rule suggest seen (first)");
        c.result=makeBool(true);
    };
    // BCS_FamRuleUILibrary: the glow of the skull is in maingame_boardfx.cpp (R087).
    m.natives["BCS_FamRuleUILibrary.GetFamTrickSuggestUIDelay"]=[this](Call& c) {
        c.result=makeFloat((c.args.size()>1 && c.args[1] ? number(*c.args[1]) : 0.0)+boardGlowDelay());
    };
    m.natives["BCS_FamRuleUILibrary.GetSuggestedFamSkillPartnerID"]=[getObj,propInt](Call& c) {
        Instance* partner=getObj("LastSuggestedFamSkillPartner");
        c.result=makeInt(partner ? propInt(partner,"SkillItemID",-1) : -1);
    };
    m.natives["BCS_FamRuleUILibrary.BeginFamTrickSuggestGlow"]=[this](Call&) {
        beginBoardGlow();
        if (vm->trace) vm->trace("fam rule glow begin"+std::string(boardGlow.on ? "" : ": no eye is lit"));
    };
    m.natives["BCS_FamRuleUILibrary.EndFamTrickSuggestGlow"]=[this](Call&) {
        endBoardGlow();
        if (vm->trace) vm->trace("fam rule glow end");
    };
    m.natives["BCS_FamRuleUILibrary.NotifyFamTrickSuggestChanged"]=[this](Call&) {
        if (boardGlow.on) boardGlow.changed=true;
        if (vm->trace) vm->trace("fam rule suggest changed");
    };
    m.natives["BCS_FamRuleUILibrary.PlayFamTrickActivateGlow"]=[this](Call&) {
        activateBoardGlow();
        if (vm->trace) vm->trace("fam rule activate glow");
    };
    m.natives["BCS_FamRuleUILibrary.ShowSuggestPartnerDialog"]=[this](Call&) {
        if (vm->trace) vm->trace("fam rule partner dialog");
        // Engine limitation: Screen::navigate only scans the topmost viewport widget. After
        // Change the suggestion card (WB_MainGame_SuggestFamRule) is added above the still open
        // WB_Choise; the choice moves above the card so UINav can still reach its buttons, but
        // stays under the pause menu and the settings.
        if (!screen) return;
        pv::ui::Widget* choice=nullptr;
        for (auto& [z,w]:screen->viewport) if (w && w->cls=="WB_Choise_C") choice=w;
        if (!choice) return;
        for (auto it=screen->viewport.begin();it!=screen->viewport.end();++it)
            if (it->second==choice) {
                auto entry=*it;
                it=screen->viewport.erase(it);
                while (it!=screen->viewport.end() && it->second->cls!="WB_GameMenu_C" && it->second->cls!="WB_Setting_C") { entry.first=std::max(entry.first,it->first); ++it; }
                screen->viewport.insert(it,entry);
                break;
            }
    };
    m.natives["BCS_FamRuleUILibrary.ApplyCurrentFamSkillsToHud"]=[this,sub,prop](Call&) {
        Instance* s=sub();
        const Value* list=s ? prop(s,"CurrentFamSkills") : nullptr;
        if (vm->trace) vm->trace("fam rule hud skills "+std::to_string(list ? list->items.size() : 0));
    };
    // BCS_MainGameSubsystem.Reset (x64 0x144DF57D0): the gauge and its overflow go to 0,
    // CurrentFamSkill/CurrentFamSkills are cleared and the suggestion cache of the turn is reset.
    // The board's Reset native (attachBoard) does the rest of the state.
    {
        auto prev=m.natives.find("BCS_MainGameSubsystem.Reset");
        if (prev!=m.natives.end()) {
            Native old=prev->second;
            m.natives["BCS_MainGameSubsystem.Reset"]=[this,sub,old,extraKey,setGauge,clearPending,boostKey,boostObjKey](Call& c) {
                old(c);
                Instance* s=sub();
                if (!s) return;
                set(s,extraKey,makeInt(0));
                setGauge(0);
                set(s,"CurrentFamSkill",makeObject(nullptr));
                Value empty;
                empty.kind=Kind::array;
                empty.name="CurrentFamSkills";
                s->values["CurrentFamSkills"]=std::move(empty);
                set(s,"@famRuleChangeTurn",makeInt(-1));
                set(s,"@famRuleChangeCount",makeInt(0));
                set(s,"@famRuleLastCost",makeInt(-1));
                set(s,"@famRulePartnerFlag",makeBool(false));
                clearPending();
                set(s,boostObjKey,makeObject(nullptr));
                set(s,boostKey,makeInt(1));
                famSkillsOnReset();   // famskill
                if (vm->trace) vm->trace("fam rule reset on main game Reset");
            };
        }
    }
    // OnBartenderDrinkedForFamRuleGauge (x64 0x144DF3090): number of non-null drinks x the gauge
    // boost (1 without an active boost ability).
    auto onBartenderDrinked=[this,addGauge,boostValue](const Value& drinks) {
        std::int64_t n=0;
        for (const Value& d:drinks.items) if (vm->instance(d)) ++n;
        if (n<=0) return;
        const std::int64_t mult=boostValue();
        const std::int64_t total=std::max<std::int64_t>(0,std::min<std::int64_t>(2147483647,n*mult));
        if (total>0) addGauge(total);
    };
    m.natives["BCS_MainGameSubsystem.OnBartenderDrinkedForFamRuleGauge"]=[this,onBartenderDrinked](Call& c) {
        onBartenderDrinked(arg(c,0));
    };
    // The native subsystem binds OnBartenderDrinkedForFamRuleGauge to the bartender's OnDrinked
    // delegate (x64 0x144DF4AF0). In the VM the delegate only reaches Blueprint functions, so the
    // Drink native (registered by attachBoard) is wrapped here and the gauge is fed afterwards.
    {
        auto prev=m.natives.find("BCS_DrinkerStatusComponent.Drink");
        if (prev!=m.natives.end()) {
            Native old=prev->second;
            m.natives["BCS_DrinkerStatusComponent.Drink"]=[this,sub,old,onBartenderDrinked](Call& c) {
                Instance* status=c.self;
                Value drinks=arg(c,0);
                old(c);
                if (!status || status->destroyed) return;
                Instance* main=sub();
                Instance* bartender=main ? vm->instance(*vm->get(main,"Bartender")) : nullptr;
                Instance* bstatus=bartender ? vm->instance(*vm->get(bartender,"DrinkerStatus")) : nullptr;
                const bool isBartender=bstatus==status ||
                    (status->outer && vm->isA(status->outer,"BCS_Drinker_Bartender"));
                if (isBartender) onBartenderDrinked(drinks);
            };
        }
    }
    // @ApplyBattleStartBonus (x64 0x144DEB4F0): apart from +1 alcohol to both drinkers it adds
    // +1 to the Fam rule gauge (+0x630/+0x634) exactly like AddFamRuleGauge(1). The command lives
    // in maingame_search.cpp and removes "@startBonus" only when the bonus was applied.
    {
        auto prev=chobiCommands.find("BCS_ChobiCommand_ApplyBattleStartBonus");
        if (prev!=chobiCommands.end()) {
            auto old=prev->second;
            chobiCommands["BCS_ChobiCommand_ApplyBattleStartBonus"]=[this,sub,old,addGauge](int object) {
                Instance* main=sub();
                auto it=main ? main->values.find("@startBonus") : decltype(main->values.end()){};
                const bool pending=main && it!=main->values.end() && truth(it->second);
                old(object);
                if (!pending) return;
                auto after=main->values.find("@startBonus");
                if (after==main->values.end()) {
                    addGauge(1);
                    if (vm->trace) vm->trace("battle start bonus: fam rule gauge +1");
                }
            };
        }
    }
}
}

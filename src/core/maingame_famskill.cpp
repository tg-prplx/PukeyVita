// Native Fam skill abilities (R035): BCS_FamSkillAbility_* (C++ GameplayAbilities of the game,
// no Blueprint): what each rule of Fam changes in the battle and when it ends.
// Semantics are from the x64 code (build/code/agent_fs/*.txt, build/code/r035_famskill.md):
//   vtable slots: +0x4A0 OnSkillAbilityActivated, +0x4A8 OnGameplayEventReceived,
//                 +0x4B0 OnSkillAbilityEnded; +0x440 EndAbility (BCS_SkillGameplayAbility),
//                 +0x418 ActivateAbility, +0x2A0/+0x2A8/+0x2B0 BCS_InstancedObject.
// All behaviour below is measured from those functions unless a comment says otherwise.
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::io::Kind;

namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }
bool given(const Value* v) { return v && v->kind!=Kind::unknown; }
Value& ensureArray(Machine& m,Instance* i,const char* n) {
    static Value none;
    if (!i) return none;
    Value* v=m.get(i,n);
    if (!v) return none;
    if (v->kind!=Kind::array) { v->kind=Kind::array; v->name=n; v->items.clear(); }
    return *v;
}
Instance* wrapSub(Machine& m) { return m.wrap(std::string("BCS_MainGameSubsystem")); }
Instance* wrapProgress(Machine& m) { return m.wrap(std::string("BCS_PlayerProgressSubsystem")); }
Instance* wrapRule(Machine& m) {
    const std::string pkg="/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule";
    if (!m.require(pkg)) return nullptr;
    return m.wrap(m.objects.find(pkg,"DA_MainGameRule"));
}
Instance* drinkerStatus(Machine& m,const char* who) {
    Instance* sub=wrapSub(m);
    if (!sub) return nullptr;
    Instance* d=m.instance(*m.get(sub,who));
    return d ? m.instance(*m.get(d,"DrinkerStatus")) : nullptr;
}
Instance* bartenderStatus(Machine& m) { return drinkerStatus(m,"Bartender"); }
Instance* playerStatus(Machine& m) { return drinkerStatus(m,"Player"); }
bool callNative(Machine& m,Instance* self,const std::string& key,std::vector<Value> values,Value& result) {
    auto it=m.natives.find(key);
    if (it==m.natives.end()) return false;
    std::vector<Value*> refs;
    refs.reserve(values.size());
    for (auto& v:values) refs.push_back(&v);
    const std::string name=key.substr(key.find('.')+1);
    Call c{m,self,refs,result,name,&key};
    it->second(c);
    return true;
}
void broadcastEvent(Machine& m,Instance* o,const char* name,std::vector<Value*> args={}) {
    if (!o) return;
    Value d;
    if (auto it=o->values.find(name); it!=o->values.end()) d=it->second;
    else if (const Value* v=m.get(o,name)) d=*v;
    if (d.kind==Kind::unknown) return;
    m.broadcast(d,args);
}
std::int64_t clampInt(std::int64_t v) {
    return std::max<std::int64_t>(-2147483648LL,std::min<std::int64_t>(2147483647LL,v));
}
std::int64_t clamp99(std::int64_t v) { return std::max<std::int64_t>(-99,std::min<std::int64_t>(99,v)); }
std::int64_t propInt(Machine& m,Instance* i,const char* n,std::int64_t def) {
    const Value* v=i ? m.get(i,n) : nullptr;
    return given(v) ? integer(*v) : def;
}
double propNum(Machine& m,Instance* i,const char* n,double def) {
    const Value* v=i ? m.get(i,n) : nullptr;
    return given(v) ? number(*v) : def;
}
bool propBool(Machine& m,Instance* i,const char* n,bool def) {
    const Value* v=i ? m.get(i,n) : nullptr;
    return given(v) ? truth(*v) : def;
}
Instance* resolveAsset(Machine& m,const Value* v) {
    if (!v) return nullptr;
    if (v->instance) return v->instance;
    if (v->object>=0) return m.wrap(v->object);
    if (v->s.empty() || v->s=="None") return nullptr;
    const int obj=m.resolve(*v);
    if (obj>=0) return m.wrap(obj);
    std::string leaf=v->s;
    const auto at=leaf.find_last_of(".:/");
    if (at!=std::string::npos) leaf=leaf.substr(at+1);
    for (std::size_t i=0;i<m.objects.all.size();++i)
        if (m.objects.all[i].name==leaf) return m.wrap(int(i));
    return nullptr;
}
std::int64_t cardId(Machine& m,Instance* card) { return propInt(m,card,"SkillItemID",0); }
std::int64_t drinkIdOf(Machine& m,Instance* drink) { return propInt(m,drink,"DrinkID",0); }
bool hasUsableTrick(Machine& m,Instance* item) {
    const Value* map=item ? m.get(item,"SkillDataMap") : nullptr;
    if (!map) return false;
    for (const Value& e:map->items) if (e.items.size()==2) {
        const std::int64_t k=integer(e.items[0]);
        if (k==0 || k==1) return true;
    }
    return false;
}
bool selectable(Machine& m,Instance* item) {
    const Value* v=item ? m.get(item,"bCanSelect") : nullptr;
    return !given(v) || truth(*v);
}
Value makeRestriction(bool require,double mult,bool lock,int64_t coin,int64_t add) {
    Value v; v.kind=Kind::structure; v.type="BCS_TrickUseRestriction";
    auto addF=[&](const char* n,Value x) { x.name=n; v.items.push_back(std::move(x)); };
    addF("bRequirePlayerAlcoholAtLeastBartender",makeBool(require));
    addF("RequiredAlcoholMultiplier",makeFloat(mult));
    addF("bLockToFirstUsedSkillItemID",makeBool(lock));
    addF("TrickUseCoinCost",makeInt(coin));
    addF("RequiredAlcoholAddition",makeInt(add));
    return v;
}
Value makeModifier(Machine& m,Instance* ability) {
    const Value* src=ability ? m.get(ability,"Modifier") : nullptr;
    auto field=[&](const char* n)->const Value* { return src && src->kind==Kind::structure ? src->field(n) : nullptr; };
    Value v; v.kind=Kind::structure; v.type="BCS_DrinkDrawModifier";
    auto addF=[&](const char* n,Value x) { x.name=n; v.items.push_back(std::move(x)); };
    addF("SpecialDrinkRateMultiplier",makeFloat(field("SpecialDrinkRateMultiplier") ? number(*field("SpecialDrinkRateMultiplier")) : 1.0));
    addF("bIgnoreBaseDrinkMinRate",makeBool(field("bIgnoreBaseDrinkMinRate") ? truth(*field("bIgnoreBaseDrinkMinRate")) : false));
    for (const char* n:{"AdditionalTransformRules","AllowedAlcohols","TemporarilyDrawableDrinks"}) {
        Value a;
        if (const Value* f=field(n); f && (f->kind==Kind::array || f->kind==Kind::set)) a=*f;
        else a.kind=Kind::array;
        a.name=n;
        v.items.push_back(std::move(a));
    }
    return v;
}
Value defaultRestriction() { return makeRestriction(false,1.0,false,0,0); }
Value defaultModifier() {
    Value v; v.kind=Kind::structure; v.type="BCS_DrinkDrawModifier";
    auto addF=[&](const char* n,Value x) { x.name=n; v.items.push_back(std::move(x)); };
    addF("SpecialDrinkRateMultiplier",makeFloat(1.0));
    addF("bIgnoreBaseDrinkMinRate",makeBool(false));
    for (const char* n:{"AdditionalTransformRules","AllowedAlcohols","TemporarilyDrawableDrinks"}) {
        Value a; a.kind=Kind::array; a.name=n; v.items.push_back(std::move(a));
    }
    return v;
}
std::string pad4(std::int64_t n) {
    std::string s=std::to_string(n);
    while (s.size()<4) s="0"+s;
    return s;
}
}

void MainGame::attachFamSkills() {
    Machine& m=*vm;
    // Drink wrapper/hook: DrinkHistory (x64 0x144DA9EE0, status+0x138), blessing of the
    // bartender's drinks (OnBartenderDrinkedForBlessing 0x144DF3010), PlayerMaxDownUnlessStronger.
    {
        auto it=m.natives.find("BCS_DrinkerStatusComponent.Drink");
        if (it!=m.natives.end()) {
            Native old=it->second;
            m.natives["BCS_DrinkerStatusComponent.Drink"]=[this,old](Call& c) {
                Instance* status=c.self;
                const std::int64_t before=status ? propInt(*vm,status,"AlcoholCurrent",0) : 0;
                Value drinks;
                if (!c.args.empty() && c.args[0]) drinks=*c.args[0];
                old(c);
                if (!status || status->destroyed) return;
                const std::int64_t after=propInt(*vm,status,"AlcoholCurrent",0);
                const std::int64_t delta=after-before;
                Instance* sub=wrapSub(*vm);
                const std::int64_t turn=propInt(*vm,sub,"CurrentTurn",0);
                // DrinkHistory: turn -> DrinkIDs of the Drinks array (records every Drink call).
                if (sub && drinks.kind==Kind::array && !drinks.items.empty()) {
                    Value& hist=ensureArray(*vm,status,"@drinkHistory");
                    for (const Value& dv:drinks.items) if (Instance* d=vm->instance(dv)) {
                        Value e; e.kind=Kind::structure; e.type="BCSFamDrinkHistoryEntry";
                        Value t=makeInt(turn); t.name="Turn"; e.items.push_back(t);
                        Value id=makeInt(drinkIdOf(*vm,d)); id.name="DrinkID"; e.items.push_back(id);
                        hist.items.push_back(std::move(e));
                    }
                    if (hist.items.size()>128) hist.items.erase(hist.items.begin(),hist.items.end()-128);
                }
                // OnBartenderDrinkedForBlessing: only while BlessDrinksFamDrank is active.
                if (sub && famSkillBlessingActive()) {
                    Instance* bs=bartenderStatus(*vm);
                    Instance* ps=playerStatus(*vm);
                    const bool isBartender=status==bs || (status->outer && vm->isA(status->outer,"BCS_Drinker_Bartender"));
                    const bool isPlayer=status==ps || (status->outer && vm->isA(status->outer,"BCS_Drinker_Player"));
                    if (isBartender && !isPlayer && drinks.kind==Kind::array) {
                        for (const Value& dv:drinks.items) if (Instance* d=vm->instance(dv))
                            famSkillBlessDrink(drinkIdOf(*vm,d));
                    }
                }
                famSkillOnDrink(status,delta);
            };
        }
    }
    // Hand changes for LockRandomTrickType (OnCurrentSkillItemsChanged, x64 0x144DD2DB0).
    for (const char* key:{"BCS_PlayerProgressSubsystem.AddCurrentSkillItemAllowOverLimit",
                          "BCS_PlayerProgressSubsystem.RemoveCurrentSkillItem"}) {
        auto it=m.natives.find(key);
        if (it==m.natives.end()) continue;
        Native old=it->second;
        const std::string k=key;
        m.natives[k]=[this,old](Call& c) { old(c); famSkillHandChanged(); };
    }
    // New glasses and deck drinks while MultiplyGlassAlcohol is active.
    {
        auto it=m.natives.find("BCS_MainGameSubsystem.AddGlassToBoard");
        if (it!=m.natives.end()) {
            Native old=it->second;
            m.natives["BCS_MainGameSubsystem.AddGlassToBoard"]=[this,old](Call& c) {
                old(c);
                Instance* glass=vm->instance(c.result);
                if (glass) {
                    Instance* drink=vm->instance(*vm->get(glass,"DrinkData"));
                    if (drink) famSkillApplyDrinkMultiplier(drink);
                }
            };
        }
    }
    for (const char* key:{"BCS_MainGameSubsystem.SetupDrinkDeck","BCS_MainGameSubsystem.AddDrinkToDeckRandom"}) {
        auto it=m.natives.find(key);
        if (it==m.natives.end()) continue;
        Native old=it->second;
        const std::string k=key;
        m.natives[k]=[this,old](Call& c) { old(c); famSkillApplyDeckMultiplier(); };
    }
    // Blessing natives of BCS_MainGameSubsystem (x64 0x144DF1150, 0x144DF0CA0, 0x144DF7220,
    // 0x144DEDE30, 0x144DF3010, 0x144DEC720, 0x144DEC0F0). They are not registered elsewhere.
    m.natives["BCS_MainGameSubsystem.SetFamDrinkBlessing"]=[this](Call& c) {
        Instance* sub=wrapSub(*vm);
        if (!sub) return;
        Instance* a=vm->instance(arg(c,0));
        set(sub,"@famBlessingSource",makeObject(a));
        if (vm->trace) vm->trace("famskill bless source set "+(a ? a->cls : std::string("none")));
    };
    m.natives["BCS_MainGameSubsystem.ClearFamDrinkBlessing"]=[this](Call& c) {
        Instance* sub=wrapSub(*vm);
        if (!sub) return;
        Instance* cur=vm->instance(*vm->get(sub,"@famBlessingSource"));
        Instance* a=vm->instance(arg(c,0));
        if (!cur || !a || cur==a) set(sub,"@famBlessingSource",makeObject(nullptr));
    };
    m.natives["BCS_MainGameSubsystem.IsFamDrinkBlessingActive"]=[this](Call& c) {
        c.result=makeBool(famSkillBlessingActive());
    };
    m.natives["BCS_MainGameSubsystem.OnBartenderDrinkedForBlessing"]=[this](Call& c) {
        if (!famSkillBlessingActive()) return;
        Value drinks=arg(c,0);
        std::int64_t n=0;
        if (drinks.kind==Kind::array) for (const Value& dv:drinks.items) if (Instance* d=vm->instance(dv))
            n+=famSkillBlessDrink(drinkIdOf(*vm,d));
        if (vm->trace) vm->trace("famskill OnBartenderDrinkedForBlessing updated "+std::to_string(n));
    };
    m.natives["BCS_MainGameSubsystem.BlessDrinkByDrinkID"]=[this](Call& c) {
        std::int64_t id=integer(arg(c,0));
        if (Instance* d=vm->instance(arg(c,0))) id=drinkIdOf(*vm,d);
        c.result=makeInt(famSkillBlessDrink(id));
    };
    m.natives["BCS_MainGameSubsystem.GetDrinkBlessingCount"]=[this](Call& c) {
        std::int64_t id=integer(arg(c,0));
        if (Instance* d=vm->instance(arg(c,0))) id=drinkIdOf(*vm,d);
        c.result=makeInt(famSkillBlessCount(id));
    };
    m.natives["BCS_MainGameSubsystem.GetBlessedAlcohol"]=[this](Call& c) {
        Instance* d=vm->instance(arg(c,0));
        std::int64_t val=0;
        if (d) {
            const std::int64_t id=drinkIdOf(*vm,d);
            const std::int64_t cnt=std::min<std::int64_t>(16,std::max<std::int64_t>(0,famSkillBlessCount(id)));
            const std::int64_t applied=std::max<std::int64_t>(0,propInt(*vm,d,"AppliedBlessingCount",0));
            std::int64_t steps=std::min<std::int64_t>(16,std::max<std::int64_t>(0,cnt-applied));
            val=propInt(*vm,d,"Alcohol",0);
            while (steps-->0) val*=2;
        }
        c.result=makeInt(val);
    };
    m.natives["BCS_MainGameSubsystem.BanDrinkFromDeckOptionByDrinkID"]=[this](Call& c) {
        std::int64_t id=integer(arg(c,0));
        if (Instance* d=vm->instance(arg(c,0))) id=drinkIdOf(*vm,d);
        Instance* sub=wrapSub(*vm);
        std::int64_t count=0;
        if (sub) {
            const Value* opts=vm->get(sub,"@options");
            if (opts && opts->kind==Kind::array) for (const Value& dv:opts->items) {
                Instance* d=vm->instance(dv);
                if (!d || drinkIdOf(*vm,d)!=id) continue;
                const Value* en=vm->get(d,"bIsEnabled");
                if (given(en) && !truth(*en)) continue;
                set(d,"bIsEnabled",makeBool(false));
                ++count;
            }
            if (count>0) {
                Value& banned=ensureArray(*vm,sub,"@famBannedDrinkIDs");
                bool have=false;
                for (const Value& v:banned.items) if (integer(v)==id) { have=true; break; }
                if (!have) { Value v=makeInt(id); v.name.clear(); banned.items.push_back(v); }
            }
        }
        c.result=makeInt(count);
    };
    // Wrappers of rule.cpp natives may only be installed after attachRule ran: the first tick
    // wraps SelectRandomFamSkillItem (PV_FAMSKILL) and ApplyFamSkill (PV_FAMSKILL_CLASS).
    m.tickers.push_back([this](double) {
        if (famSkillWrapped) return;
        Machine& vm=*this->vm;
        auto sel=vm.natives.find("BCS_MainGameSubsystem.SelectRandomFamSkillItem");
        auto app=vm.natives.find("BCS_MainGameSubsystem.ApplyFamSkill");
        if (sel==vm.natives.end() || app==vm.natives.end()) return;
        famSkillWrapped=true;
        {
            Native old=sel->second;
            vm.natives["BCS_MainGameSubsystem.SelectRandomFamSkillItem"]=[this,old,&vm](Call& c) {
                old(c);
                if (famSkillForceUsed) return;
                const char* env=std::getenv("PV_FAMSKILL");
                if (!env || !*env) return;
                char* end=nullptr;
                const long id=std::strtol(env,&end,10);
                if (end==env || id<=0) return;
                const std::string name="DA_FamSkillItem_"+pad4(id);
                int obj=-1;
                for (std::size_t i=0;i<vm.objects.all.size();++i)
                    if (vm.objects.all[i].name==name) { obj=int(i); break; }
                if (obj<0) {
                    const std::string pkg="/Game/Bacchus/Gameplay/MainGame/SkillItem/FamSkill/"+name;
                    if (vm.require(pkg)) obj=vm.objects.find(pkg,name);
                }
                if (obj<0) {
                    if (vm.trace) vm.trace("famskill PV_FAMSKILL "+name+" not found");
                    return;
                }
                Instance* asset=vm.wrap(obj);
                Instance* s=wrapSub(vm);
                if (s) {
                    set(s,"LastSuggestedFamSkill",makeObject(asset));
                    set(s,"LastSuggestedFamSkillPartner",makeObject(nullptr));
                    set(s,"@famRulePartnerFlag",makeBool(false));
                    set(s,"@famRuleLastCost",makeInt(-1));
                }
                c.result=makeObject(asset);
                c.result.name.clear();
                famSkillForceUsed=true;
                if (vm.trace) vm.trace("famskill PV_FAMSKILL force "+name);
            };
        }
        {
            Native old=app->second;
            vm.natives["BCS_MainGameSubsystem.ApplyFamSkill"]=[this,old,&vm](Call& c) {
                old(c);
                if (famSkillExtraUsed) return;
                const char* env=std::getenv("PV_FAMSKILL_CLASS");
                if (!env || !*env) return;
                famSkillExtraUsed=true;
                std::string spec=env;
                std::size_t pos=0;
                while (pos<=spec.size()) {
                    auto comma=spec.find(',',pos);
                    std::string cls=spec.substr(pos,comma==std::string::npos ? std::string::npos : comma-pos);
                    auto notSpace=cls.find_first_not_of(" \t");
                    auto lastSpace=cls.find_last_not_of(" \t");
                    if (notSpace!=std::string::npos) cls=cls.substr(notSpace,lastSpace-notSpace+1);
                    if (!cls.empty()) {
                        if (cls.rfind("BCS_FamSkillAbility_",0)!=0) cls="BCS_FamSkillAbility_"+cls;
                        Instance* ab=make(-1,-1,cls);
                        set(ab,"Multiplier",makeFloat(2.0));
                        set(ab,"FamRuleGaugeMultiplier",makeInt(0));
                        activateFamSkillNative(ab,cls,2);
                    }
                    if (comma==std::string::npos) break;
                    pos=comma+1;
                }
            };
        }
    });
}

// ---- hooks called from maingame_board.cpp / maingame_rule.cpp (each with // famskill) ----------
std::int64_t MainGame::famSkillAdjustRequiredAlcohol(Instance* sub,std::int64_t base) {
    if (!sub) return base;
    const double mult=propNum(*vm,sub,"@famTrickRequiredAlcoholMultiplier",1.0);
    const std::int64_t add=propInt(*vm,sub,"@famTrickRequiredAlcoholAddition",0);
    const double m=std::isfinite(mult) && mult>=0 ? mult : 1.0;
    const double v=double(std::max<std::int64_t>(0,base))*m;
    return std::max<std::int64_t>(0,add+std::int64_t(std::ceil(v)));
}
std::int64_t MainGame::famSkillRestrictionRefusal(Instance* sub,Instance* card) {
    if (!sub || !card) return 0;
    if (propBool(*vm,sub,"@famTrickRequireAlcoholAtLeast",false)) {
        Instance* ps=playerStatus(*vm);
        Instance* bs=bartenderStatus(*vm);
        if (ps && bs && propInt(*vm,ps,"AlcoholCurrent",0)<propInt(*vm,bs,"AlcoholCurrent",0))
            return 4;
    }
    if (propBool(*vm,sub,"@famTrickLockFirst",false)) {
        const std::int64_t first=propInt(*vm,sub,"FirstUsedTrickSkillItemID",-1);
        if (first!=-1 && cardId(*vm,card)!=first) return 5;
    }
    return 0;
}
std::int64_t MainGame::famSkillTrickUseCoinCost(Instance* sub) {
    if (!sub) return 0;
    const std::int64_t cost=propInt(*vm,sub,"@famTrickCoinCost",0);
    if (cost<=0) return 0;
    double mul=propNum(*vm,sub,"CoinUsedMultiplier",1.0);
    if (!std::isfinite(mul) || mul<0) mul=1.0;
    const double v=double(cost)*mul*hardModifier("TrickUseCoinCostMultiplier");
    if (!std::isfinite(v) || v<=0) return 0;
    return std::min<std::int64_t>(2147483647,std::int64_t(std::floor(v)));
}
bool MainGame::famSkillDrinkDrawable(Instance* drink) {
    if (!drink) return false;
    const Value* en=vm->get(drink,"bIsEnabled");
    return !given(en) || truth(*en);
}

bool MainGame::famSkillDrinkBanned(std::int64_t id) {
    const Value* banned=vm->get(wrapSub(*vm),"@famBannedDrinkIDs");
    return banned && std::any_of(banned->items.begin(),banned->items.end(),[id](const Value& v) { return integer(v)==id; });
}

// ---- blessing helpers ---------------------------------------------------------------------------
std::int64_t MainGame::famSkillBlessCount(std::int64_t id) {
    Instance* sub=wrapSub(*vm);
    const Value* arr=sub ? vm->get(sub,"@famBlessingCounts") : nullptr;
    if (arr && arr->kind==Kind::array) for (const Value& e:arr->items) {
        const Value* k=e.field("DrinkID"); const Value* c=e.field("Count");
        if (k && integer(*k)==id) return c ? integer(*c) : 0;
    }
    return 0;
}
void MainGame::famSkillApplyBlessingToDrink(Instance* d,std::int64_t count) {
    if (!d || d->destroyed) return;
    const std::int64_t want=std::min<std::int64_t>(16,std::max<std::int64_t>(0,count));
    std::int64_t applied=std::max<std::int64_t>(0,propInt(*vm,d,"AppliedBlessingCount",0));
    if (applied>=want) return;
    std::int64_t alcohol=propInt(*vm,d,"Alcohol",0);
    const std::int64_t old=alcohol;
    while (applied<want) {
        alcohol=clamp99(alcohol*2);
        ++applied;
    }
    set(d,"Alcohol",makeInt(alcohol));
    set(d,"AppliedBlessingCount",makeInt(want));
    if (vm->trace && old!=alcohol)
        vm->trace("famskill bless drink "+std::to_string(drinkIdOf(*vm,d))+" "+std::to_string(old)+" -> "+std::to_string(alcohol)+" (count "+std::to_string(want)+")");
}
std::int64_t MainGame::famSkillBlessDrink(std::int64_t id) {
    Instance* sub=wrapSub(*vm);
    if (!sub || id<=0) return 0;
    Value& counts=ensureArray(*vm,sub,"@famBlessingCounts");
    std::int64_t old=0;
    Value* entry=nullptr;
    for (Value& e:counts.items) {
        const Value* k=e.field("DrinkID");
        if (k && integer(*k)==id) { entry=&e; const Value* c=e.field("Count"); old=c ? integer(*c) : 0; break; }
    }
    if (old>=16) return 0;
    const std::int64_t countNow=old+1;
    if (!entry) {
        Value e; e.kind=Kind::structure; e.type="BCSFamBlessingEntry";
        Value k=makeInt(id); k.name="DrinkID"; e.items.push_back(k);
        Value c=makeInt(countNow); c.name="Count"; e.items.push_back(c);
        counts.items.push_back(std::move(e));
    } else {
        bool has=false;
        for (Value& f:entry->items) if (f.name=="Count") { f=makeInt(countNow); f.name="Count"; has=true; }
        if (!has) { Value c=makeInt(countNow); c.name="Count"; entry->items.push_back(c); }
    }
    std::int64_t updated=0;
    std::vector<Instance*> seen;
    auto visit=[&](Instance* d) {
        if (!d || d->destroyed || drinkIdOf(*vm,d)!=id) return;
        if (std::find(seen.begin(),seen.end(),d)!=seen.end()) return;
        seen.push_back(d);
        famSkillApplyBlessingToDrink(d,countNow);
        ++updated;
    };
    for (const char* arrName:{"DrinkDeck","PlayerDrinkHand","PlayerDrinksPlayedThisRound","TemporarilyDrawableDrinkCache","@options"}) {
        const Value* a=vm->get(sub,arrName);
        if (!a || (a->kind!=Kind::array && a->kind!=Kind::set)) continue;
        for (const Value& dv:a->items) visit(vm->instance(dv));
    }
    Instance* h=vm->instance(*vm->get(sub,"GlassPlacementHandler"));
    const Value* gl=h ? vm->get(h,"GlassesOnBoard") : nullptr;
    if (gl && gl->kind==Kind::array) for (const Value& gv:gl->items) {
        Instance* g=vm->instance(gv);
        if (g) visit(vm->instance(*vm->get(g,"DrinkData")));
    }
    if (vm->trace) vm->trace("famskill bless count drink "+std::to_string(id)+" -> "+std::to_string(countNow)+" (drinks updated "+std::to_string(updated)+")");
    return updated;
}
bool MainGame::famSkillBlessingActive() {
    Instance* sub=wrapSub(*vm);
    Instance* src=sub ? vm->instance(*vm->get(sub,"@famBlessingSource")) : nullptr;
    if (!src || src->destroyed) return false;
    return true;
}

// ---- drink multipliers (MultiplyGlassAlcohol) ---------------------------------------------------
void MainGame::famSkillApplyDrinkMultiplier(Instance* drink) {
    if (!drink || drink->destroyed) return;
    for (FamSkillState& st:famSkillStates) {
        if (!st.active || st.cls!="BCS_FamSkillAbility_MultiplyGlassAlcohol") continue;
        if (st.savedAlcohol.count(drink)) continue;
        double mult=propNum(*vm,st.ability,"Multiplier",double(st.magnitude));
        if (!std::isfinite(mult) || mult<=0) mult=double(std::max<std::int64_t>(1,st.magnitude));
        const std::int64_t orig=propInt(*vm,drink,"Alcohol",0);
        st.savedAlcohol[drink]=orig;
        const std::int64_t value=clamp99(std::int64_t(std::floor((2.0*double(orig)*mult+0.5)/2.0)));
        set(drink,"Alcohol",makeInt(value));
        if (vm->trace) vm->trace("famskill "+st.cls+" multiply drink "+std::to_string(drinkIdOf(*vm,drink))+
                                 " "+std::to_string(orig)+" -> "+std::to_string(value)+" (x"+std::to_string(mult)+")");
    }
}
void MainGame::famSkillApplyDeckMultiplier() {
    Instance* sub=wrapSub(*vm);
    if (!sub) return;
    const Value* deck=vm->get(sub,"DrinkDeck");
    if (deck && deck->kind==Kind::array) for (const Value& dv:deck->items) {
        Instance* d=vm->instance(dv);
        if (d) famSkillApplyDrinkMultiplier(d);
    }
    Instance* h=vm->instance(*vm->get(sub,"GlassPlacementHandler"));
    const Value* gl=h ? vm->get(h,"GlassesOnBoard") : nullptr;
    if (gl && gl->kind==Kind::array) for (const Value& gv:gl->items) {
        Instance* g=vm->instance(gv);
        if (!g) continue;
        Instance* d=vm->instance(*vm->get(g,"DrinkData"));
        if (d) famSkillApplyDrinkMultiplier(d);
    }
}

// ---- PlayerMaxDownUnlessStronger (x64 0x144DD5440 / 0x144DD5980 / 0x144DEB350 / 0x144DA9BF0) -----
void MainGame::famSkillOnDrink(Instance* status,std::int64_t delta) {
    if (!status) return;
    Instance* sub=wrapSub(*vm);
    Instance* ps=playerStatus(*vm);
    Instance* bs=bartenderStatus(*vm);
    const bool isPlayer=status==ps || (status->outer && vm->isA(status->outer,"BCS_Drinker_Player"));
    const bool isFam=status==bs || (status->outer && vm->isA(status->outer,"BCS_Drinker_Bartender"));
    if (!isPlayer && !isFam) return;
    for (FamSkillState& st:famSkillStates) {
        if (!st.active || st.cls!="BCS_FamSkillAbility_PlayerMaxDownUnlessStronger") continue;
        if (!sub || !ps || !bs) continue;
        const std::int64_t turn=propInt(*vm,sub,"CurrentTurn",0);
        if (st.seenTurn!=turn) {
            st.seenTurn=turn;
            st.playerGain=0; st.famGain=0;
            st.playerSeen=false; st.famSeen=false; st.triggered=false;
        }
        if (st.triggered) continue;
        const std::int64_t add=std::max<std::int64_t>(-2147483648LL,std::min<std::int64_t>(2147483647LL,delta));
        if (isPlayer) { st.playerGain=clampInt(st.playerGain+add); st.playerSeen=true; }
        else { st.famGain=clampInt(st.famGain+add); st.famSeen=true; }
        if (!st.playerSeen || !st.famSeen) continue;
        st.triggered=true;
        if (st.playerGain>st.famGain) {
            if (vm->trace) vm->trace("famskill "+st.cls+" player stronger ("+std::to_string(st.playerGain)+" > "+std::to_string(st.famGain)+"), no max down");
            continue;
        }
        const std::int64_t maxDown=std::max<std::int64_t>(0,propInt(*vm,st.ability,"MaxDownPerTurn",st.maxDown));
        if (maxDown<=0) continue;
        std::int64_t penalty=0;
        if (auto it=sub->values.find("@alcoholMaxPenalty"); it!=sub->values.end()) penalty=integer(it->second);
        penalty=clampInt(std::max<std::int64_t>(0,penalty)+maxDown);
        set(sub,"@alcoholMaxPenalty",makeInt(penalty));
        Instance* p=wrapProgress(*vm);
        Value r;
        std::int64_t baseMax=0;
        if (!callNative(*vm,p,"BCS_PlayerProgressSubsystem.GetAlcoholMax",{},r)) baseMax=propInt(*vm,ps,"AlcoholMax",0);
        else baseMax=integer(r);
        const std::int64_t newMax=std::max<std::int64_t>(0,baseMax-penalty);
        const std::int64_t oldMax=propInt(*vm,ps,"AlcoholMax",0);
        Value res;
        callNative(*vm,ps,"BCS_DrinkerStatusComponent.SetAlcoholMax",{makeInt(newMax)},res);
        if (vm->trace) vm->trace("famskill "+st.cls+" max down +"+std::to_string(maxDown)+
                                 " (player "+std::to_string(st.playerGain)+" <= fam "+std::to_string(st.famGain)+
                                 "), penalty "+std::to_string(penalty)+", alcohol max "+std::to_string(oldMax)+" -> "+std::to_string(newMax));
        if (!isPlayer) {
            const bool busted=propBool(*vm,ps,"bBusted",false);
            const std::int64_t cur=propInt(*vm,ps,"AlcoholCurrent",0);
            const std::int64_t mx=propInt(*vm,ps,"AlcoholMax",0);
            if (!busted && cur>=mx) {
                set(ps,"bBusted",makeBool(true));
                Value owner=makeObject(ps->outer);
                broadcastEvent(*vm,ps,"OnBusted",{&owner});
                if (vm->trace) vm->trace("famskill "+st.cls+" bust player ("+std::to_string(cur)+"/"+std::to_string(mx)+")");
            }
        }
    }
}

// ---- hand helpers (LockRandomTrickType 0x144DD2DB0, Seal/Blind, ChangeAll 0x144E08360) -------------
void MainGame::famSkillHandChanged() {
    Machine& m=*vm;
    Instance* progress=wrapProgress(m);
    if (!progress) return;
    const Value* hand=m.get(progress,"CurrentSkillItems");
    if (!hand || hand->kind!=Kind::array) return;
    for (FamSkillState& st:famSkillStates) {
        if (!st.active || st.cls!="BCS_FamSkillAbility_LockRandomTrickType" || st.lockedSkillId==-1) continue;
        std::int64_t sealed=0;
        for (const Value& v:hand->items) {
            Instance* card=m.instance(v);
            if (!card || card->destroyed) continue;
            if (!selectable(m,card) || truth(*m.get(card,"bIsSealed")) || !hasUsableTrick(m,card)) continue;
            if (cardId(m,card)==st.lockedSkillId) continue;
            set(card,"bIsSealed",makeBool(true));
            if (std::find(st.cards.begin(),st.cards.end(),card)==st.cards.end()) st.cards.push_back(card);
            ++sealed;
        }
        if (sealed>0) {
            broadcastEvent(m,wrapSub(m),"OnTrickUseConditionChanged");
            if (m.trace) m.trace("famskill "+st.cls+" re-sealed "+std::to_string(sealed)+" new tricks (locked "+std::to_string(st.lockedSkillId)+")");
        }
    }
}

// ---- end of an ability --------------------------------------------------------------------------
void MainGame::famSkillBanDrinksUsedThisTurn() {
    Machine& m=*vm;
    Instance* sub=wrapSub(m);
    if (!sub) return;
    const std::int64_t turn=propInt(m,sub,"CurrentTurn",0);
    std::vector<std::int64_t> ids;
    for (Instance* status:{playerStatus(m),bartenderStatus(m)}) {
        if (!status) continue;
        const Value* hist=m.get(status,"@drinkHistory");
        if (!hist || hist->kind!=Kind::array) continue;
        for (const Value& e:hist->items) {
            const Value* t=e.field("Turn"); const Value* id=e.field("DrinkID");
            if (!t || !id || integer(*t)!=turn) continue;
            const std::int64_t idv=integer(*id);
            if (std::find(ids.begin(),ids.end(),idv)==ids.end()) ids.push_back(idv);
        }
    }
    std::int64_t banned=0;
    for (std::int64_t id:ids) {
        Value r;
        callNative(m,sub,"BCS_MainGameSubsystem.BanDrinkFromDeckOptionByDrinkID",{makeInt(id)},r);
        banned+=integer(r);
    }
    std::string idList;
    for (std::int64_t id:ids) idList+=(idList.empty() ? "" : ",")+std::to_string(id);
    if (m.trace) m.trace("famskill BCS_FamSkillAbility_BanDrinksUsedThisTurn banned drinks used on turn "+
                         std::to_string(turn)+" ["+idList+"] options "+std::to_string(banned));
}
void MainGame::famSkillEndState(FamSkillState& st,const char* reason) {
    if (!st.active) return;
    Machine& m=*vm;
    Instance* sub=wrapSub(m);
    const std::string cls=st.cls;
    if (cls=="BCS_FamSkillAbility_MultiplyGlassAlcohol") {
        std::int64_t restored=0;
        for (auto& [d,orig]:st.savedAlcohol) if (d && !d->destroyed) { set(d,"Alcohol",makeInt(orig)); ++restored; }
        st.savedAlcohol.clear();
        if (sub) {
            Instance* boostObj=m.instance(*m.get(sub,"@famRuleGaugeBoostObj"));
            if (boostObj==st.ability) {
                set(sub,"@famRuleGaugeBoostObj",makeObject(nullptr));
                set(sub,"@famRuleGaugeBoost",makeInt(1));
            }
            if (propInt(m,sub,"@famGlassAlcoholMultiplier",1)==1 || boostObj==st.ability)
                set(sub,"@famGlassAlcoholMultiplier",makeInt(1));
        }
        if (m.trace) m.trace("famskill "+cls+" end ("+reason+"): restored "+std::to_string(restored)+" drinks");
    } else if (cls=="BCS_FamSkillAbility_MultiplyCostCoin") {
        if (sub) {
            set(sub,"CoinUsedMultiplier",makeFloat(1.0));
            set(sub,"@famCostCoinMultiplier",makeInt(1));
            const bool gained=propBool(m,st.ability,"bMultiplyGainedCoin",false);
            if (gained) set(sub,"FamCoinGainedMultiplier",makeFloat(1.0));
            if (m.trace) m.trace("famskill "+cls+" end ("+reason+"): coin multipliers reset");
        }
    } else if (cls=="BCS_FamSkillAbility_OverkillOnlyFinish" || cls=="BCS_FamSkillAbility_FamDrinkReducesAlcohol") {
        Instance* status=st.attachedStatus;
        Instance* effect=st.attachedEffect;
        if (status && !status->destroyed && effect) {
            Value* arr=m.get(status,"DrinkResultEffects");
            if (arr && arr->kind==Kind::array) {
                auto& items=arr->items;
                items.erase(std::remove_if(items.begin(),items.end(),[&](const Value& v) { return m.instance(v)==effect; }),items.end());
            }
        }
        if (m.trace) m.trace("famskill "+cls+" end ("+reason+"): effect removed");
        st.attachedStatus=nullptr; st.attachedEffect=nullptr;
    } else if (cls=="BCS_FamSkillAbility_RestrictTrickUse") {
        if (sub) {
            Instance* src=m.instance(*m.get(sub,"@famTrickRestrictionSource"));
            if (!src || src==st.ability) {
                set(sub,"@famTrickRequireAlcoholAtLeast",makeBool(false));
                set(sub,"@famTrickRequiredAlcoholMultiplier",makeFloat(1.0));
                set(sub,"@famTrickLockFirst",makeBool(false));
                set(sub,"@famTrickCoinCost",makeInt(0));
                set(sub,"@famTrickRequiredAlcoholAddition",makeInt(0));
                set(sub,"TrickUseRestriction",defaultRestriction());
                set(sub,"@famTrickRestrictionSource",makeObject(nullptr));
                broadcastEvent(m,sub,"OnTrickUseConditionChanged");
                if (m.trace) m.trace("famskill "+cls+" end ("+reason+"): restriction cleared");
            }
        }
    } else if (cls=="BCS_FamSkillAbility_ModifyDrinkDraw" || cls=="BCS_FamSkillAbility_HalveFamAlcoholAstequila") {
        if (sub) {
            Instance* src=m.instance(*m.get(sub,"@famDrinkDrawSource"));
            if (!src || src==st.ability) {
                set(sub,"DrinkDrawModifier",defaultModifier());
                set(sub,"@famDrinkDrawSource",makeObject(nullptr));
                set(sub,"@famHalveSource",makeObject(nullptr));
                set(sub,"@famHalveValue",makeInt(0));
                if (m.trace) m.trace("famskill "+cls+" end ("+reason+"): drink draw modifier cleared");
            }
        }
    } else if (cls=="BCS_FamSkillAbility_SealRandomTricks" || cls=="BCS_FamSkillAbility_BlindShuffleTricks" ||
               cls=="BCS_FamSkillAbility_LockRandomTrickType") {
        std::int64_t n=0;
        for (Instance* c:st.cards) {
            if (!c || c->destroyed) continue;
            if (cls=="BCS_FamSkillAbility_BlindShuffleTricks") set(c,"bIsFaceDown",makeBool(false));
            else set(c,"bIsSealed",makeBool(false));
            ++n;
        }
        st.cards.clear();
        if (cls=="BCS_FamSkillAbility_LockRandomTrickType") {
            st.lockedSkillId=-1;
            if (sub) set(sub,"@famLockedTrickId",makeInt(-1));
        }
        if (n>0) broadcastEvent(m,sub,"OnTrickUseConditionChanged");
        if (m.trace) m.trace("famskill "+cls+" end ("+reason+"): restored "+std::to_string(n)+" tricks");
    } else if (cls=="BCS_FamSkillAbility_BlessDrinksFamDrank") {
        if (sub) {
            Instance* src=m.instance(*m.get(sub,"@famBlessingSource"));
            if (!src || src==st.ability) set(sub,"@famBlessingSource",makeObject(nullptr));
        }
        if (m.trace) m.trace("famskill "+cls+" end ("+reason+"): blessing off");
    } else if (cls=="BCS_FamSkillAbility_BanDrinksUsedThisTurn") {
        // x64 runs this in slot +0x4B0 (OnSkillAbilityEnded).
        famSkillBanDrinksUsedThisTurn();
        if (m.trace) m.trace("famskill "+cls+" end ("+reason+")");
    } else {
        if (m.trace) m.trace("famskill "+cls+" end ("+reason+")");
    }
    st.active=false;
}
void MainGame::famSkillsEndAll(const char* reason) {
    for (FamSkillState& st:famSkillStates) if (st.active) famSkillEndState(st,reason);
    famSkillStates.erase(std::remove_if(famSkillStates.begin(),famSkillStates.end(),[](const FamSkillState& s) { return !s.active; }),famSkillStates.end());
}
void MainGame::famSkillsOnReset() {
    famSkillsEndAll("main game reset");
    Machine& m=*vm;
    if (Instance* sub=wrapSub(m)) {
        set(sub,"@famTrickRequireAlcoholAtLeast",makeBool(false));
        set(sub,"@famTrickRequiredAlcoholMultiplier",makeFloat(1.0));
        set(sub,"@famTrickLockFirst",makeBool(false));
        set(sub,"@famTrickCoinCost",makeInt(0));
        set(sub,"@famTrickRequiredAlcoholAddition",makeInt(0));
        set(sub,"TrickUseRestriction",defaultRestriction());
        set(sub,"@famTrickRestrictionSource",makeObject(nullptr));
        set(sub,"DrinkDrawModifier",defaultModifier());
        set(sub,"@famDrinkDrawSource",makeObject(nullptr));
        set(sub,"@famHalveSource",makeObject(nullptr));
        set(sub,"@famHalveValue",makeInt(0));
        set(sub,"@famLockedTrickId",makeInt(-1));
        set(sub,"@famBlessingSource",makeObject(nullptr));
    }
    for (Instance* status:{playerStatus(m),bartenderStatus(m)}) if (status) status->values.erase("@drinkHistory");
}
// ChangeAllCurrentSkillItemsByRandom (0x144E082F0): every trick of the hand that can be chosen and
// used becomes a copy of a random other one. The candidates, one of each type: UnlockedSkillItems
// with a RandomDrawRate and the special trick of each special drink among the options of the deck,
// of the unlocked drinks outside a match. The old cards go to RetiredSkillItems, 64 at most.
std::int64_t MainGame::changeTricksRandom() {
    Machine& m=*vm;
    Instance* progress=soulProgress();
    if (!progress) return 0;
    std::vector<std::pair<std::int64_t,Instance*>> pool;
    auto candidate=[&](Instance* c,bool rated) {
        if (!c || c->destroyed) return;
        const std::int64_t id=cardId(m,c);
        for (auto& [known,card]:pool) if (known==id) return;
        if (id>0 && (!rated || propInt(m,c,"RandomDrawRate",0)>0) && selectable(m,c) && hasUsableTrick(m,c)) pool.push_back({id,c});
    };
    if (const Value* un=m.get(progress,"UnlockedSkillItems")) { const Value list=*un; for (auto& v:list.items) candidate(m.instance(v),true); }
    const Value* options=m.get(m.wrap(std::string("BCS_MainGameSubsystem")),"@options");
    if (!options || options->items.empty()) options=m.get(progress,"UnlockedDrinks");
    if (options) {
        const Value list=*options;
        for (auto& v:list.items) {
            Instance* drink=m.instance(v);
            if (!drink || !truth(*m.get(drink,"bIsSpecial")) || truth(*m.get(drink,"bDrawOnlyByTransform"))) continue;
            candidate(m.instance(*m.get(drink,"AdditionalSpecialSkill")),false);
        }
    }
    if (pool.empty()) for (Instance* c:trickItems()) if (trickUnlocked(c)) candidate(c,false);
    std::int64_t replaced=0;
    Value& handArr=ensureArray(m,progress,"CurrentSkillItems");
    Value& retired=ensureArray(m,progress,"RetiredSkillItems");
    if (!pool.empty()) for (std::size_t i=0;i<handArr.items.size();++i) {
        Instance* c=m.instance(handArr.items[i]);
        if (!c || c->destroyed || !selectable(m,c) || !hasUsableTrick(m,c)) continue;
        Value r;
        if (!callNative(m,progress,"BCS_PlayerProgressSubsystem.MakeSkillItemInstance",
                        {makeObject(pool[this->random(std::uint32_t(pool.size()))].second),makeObject(nullptr)},r)) break;
        Instance* copy=m.instance(r);
        if (!copy) continue;
        Instance* evicted=retired.items.size()>=64 ? m.instance(retired.items.front()) : nullptr;
        set(progress,"LastRemovedTrick",makeObject(c));
        set(progress,"LastRemovedTrickRetiredEvicted",makeObject(evicted));
        retired.items.push_back(makeObject(c));
        while (retired.items.size()>64) retired.items.erase(retired.items.begin());
        if (m.trace) m.trace("hand "+std::to_string(cardId(m,c))+" -> "+std::to_string(cardId(m,copy)));
        handArr.items[i]=makeObject(copy);
        ++replaced;
    }
    if (replaced>0) for (const char* n:{"OnCurrentSkillItemsChanged","OnCurrentSkillItemsRearranged","OnDirtyStateChanged"}) broadcastEvent(m,progress,n);
    return replaced;
}

// ---- activation (x64 OnSkillAbilityActivated, slot +0x4A0) ---------------------------------------
void MainGame::activateFamSkillNative(Instance* ability,const std::string& cls,std::int64_t magnitude) {
    if (!ability) return;
    for (FamSkillState& old:famSkillStates) if (old.active && old.ability==ability && old.cls==cls) return;
    FamSkillState st;
    st.ability=ability;
    st.cls=cls;
    st.magnitude=magnitude;
    st.active=true;
    famSkillStates.push_back(st);
    FamSkillState& cur=famSkillStates.back();
    Machine& m=*vm;
    auto trace=[&](const std::string& s) { if (m.trace) m.trace("famskill "+cls+" "+s); };
    trace("activate (magnitude "+std::to_string(magnitude)+")");
    Instance* sub=wrapSub(m);
    Instance* progress=wrapProgress(m);
    Instance* bst=bartenderStatus(m);
    auto valNum=[&](const char* n,double def) {
        const Value* v=m.get(ability,n);
        return given(v) ? number(*v) : def;
    };
    auto valInt=[&](const char* n,std::int64_t def) {
        const Value* v=m.get(ability,n);
        return given(v) ? integer(*v) : def;
    };
    auto valBool=[&](const char* n,bool def) {
        const Value* v=m.get(ability,n);
        return given(v) ? truth(*v) : def;
    };
    auto statusArr=[&](Instance* status)->Value* {
        return status ? &ensureArray(m,status,"DrinkResultEffects") : nullptr;
    };
    auto attachEffect=[&](Instance* status,Instance* effect) {
        Value* arr=statusArr(status);
        if (!arr) return;
        Value ev=makeObject(effect); ev.name.clear();
        arr->items.push_back(std::move(ev));
    };
    auto removeAttached=[&](FamSkillState& s) {
        if (s.attachedStatus && !s.attachedStatus->destroyed && s.attachedEffect) {
            Value* arr=m.get(s.attachedStatus,"DrinkResultEffects");
            if (arr && arr->kind==Kind::array) {
                auto& items=arr->items;
                items.erase(std::remove_if(items.begin(),items.end(),[&](const Value& v) { return m.instance(v)==s.attachedEffect; }),items.end());
            }
        }
        s.attachedStatus=nullptr; s.attachedEffect=nullptr;
    };

    if (cls=="BCS_FamSkillAbility_MultiplyGlassAlcohol") {
        // +0x4A0 (0x144DD49C0): Multiplier, gauge boost via 144DF72D0, then all glasses and
        // deck drinks (144DD4810/144DD46F0 -> 144DD45E0). Saved originals are restored in +0x4B0.
        const double mag=valNum("Multiplier",double(magnitude));
        if (std::isfinite(mag) && mag>0) set(ability,"Multiplier",makeFloat(mag));
        if (sub) {
            const std::int64_t boost=propInt(m,sub,"@famRuleGaugeBoost",1);
            const bool ours=m.instance(*m.get(sub,"@famRuleGaugeBoostObj"))==ability;
            if (!ours) {
                const std::int64_t want=std::max<std::int64_t>(1,std::int64_t(std::floor((2.0*double(std::max<std::int64_t>(1,magnitude))+0.5)/2.0)));
                if (boost<want) {
                    set(sub,"@famRuleGaugeBoostObj",makeObject(ability));
                    set(sub,"@famRuleGaugeBoost",makeInt(want));
                }
            }
            set(sub,"@famGlassAlcoholMultiplier",makeInt(std::max<std::int64_t>(1,magnitude)));
        }
        // Deck drinks first, then glasses (same order as 0x4A0: 144DD46F0 over the deck in the
        // event handler, 144DD4810 over GlassPlacementHandler.Glasses).
        const Value* deck=sub ? m.get(sub,"DrinkDeck") : nullptr;
        if (deck && deck->kind==Kind::array) for (const Value& dv:deck->items) {
            Instance* d=m.instance(dv);
            if (d) famSkillApplyDrinkMultiplier(d);
        }
        if (sub) {
            Instance* h=m.instance(*m.get(sub,"GlassPlacementHandler"));
            const Value* gl=h ? m.get(h,"GlassesOnBoard") : nullptr;
            if (gl && gl->kind==Kind::array) for (const Value& gv:gl->items) {
                Instance* g=m.instance(gv);
                if (!g) continue;
                Instance* d=m.instance(*m.get(g,"DrinkData"));
                if (d) famSkillApplyDrinkMultiplier(d);
            }
        }
        trace("glass alcohol x"+std::to_string(magnitude)+", drinks changed "+std::to_string(cur.savedAlcohol.size()));
    } else if (cls=="BCS_FamSkillAbility_MultiplyCostCoin") {
        // +0x4A0 (0x144DD4030): CoinUsedMultiplier (+0x39C) = Multiplier; when bMultiplyGainedCoin
        // also FamCoinGainedMultiplier (+0x3A0). +0x4B0 (0x144DD4120) resets them to 1.
        double mag=valNum("Multiplier",double(magnitude));
        if (!std::isfinite(mag) || mag<=0) mag=double(std::max<std::int64_t>(1,magnitude));
        const bool gained=valBool("bMultiplyGainedCoin",false);
        if (sub) {
            set(sub,"CoinUsedMultiplier",makeFloat(mag));
            set(sub,"@famCostCoinMultiplier",makeInt(magnitude));
            if (gained) set(sub,"FamCoinGainedMultiplier",makeFloat(mag));
        }
        trace("coin used x"+std::to_string(mag)+(gained ? " and gained x"+std::to_string(mag) : std::string()));
    } else if (cls=="BCS_FamSkillAbility_OverkillOnlyFinish") {
        // +0x4A0 (0x144DD4FA0): NewObject BCS_DrinkResultEffect_OverkillOnly, its keep value
        // (+0x78) = max(ResetBelowMax,0), attached to the bartender's DrinkResultEffects; +0x4B0
        // (0x144DD52F0) removes it.
        const std::int64_t keep=std::max<std::int64_t>(0,valInt("ResetBelowMax",6));
        if (bst) {
            removeAttached(cur);
            Instance* fx=make(-1,-1,"BCS_DrinkResultEffect_OverkillOnly");
            fx->outer=bst;
            fx->values["@status"]=makeObject(bst);
            fx->values["@keep"]=makeInt(keep);
            Value ds=makeObject(bst); ds.name="DrinkerStatus";
            fx->values["DrinkerStatus"]=std::move(ds);
            attachEffect(bst,fx);
            cur.attachedStatus=bst; cur.attachedEffect=fx;
            trace("installed OverkillOnly keep "+std::to_string(keep)+" on bartender");
        }
    } else if (cls=="BCS_FamSkillAbility_FamDrinkReducesAlcohol") {
        // +0x4A0 (0x144DD2650): NewObject BCS_DrinkResultEffect_InvertAlcohol with DrinkerStatus =
        // bartender status, applied in its DrinkResultEffects; +0x4B0 (0x144DD2A20) removes it.
        if (bst) {
            removeAttached(cur);
            Instance* fx=make(-1,-1,"BCS_DrinkResultEffect_InvertAlcohol");
            fx->outer=bst;
            fx->values["@status"]=makeObject(bst);
            Value ds=makeObject(bst); ds.name="DrinkerStatus";
            fx->values["DrinkerStatus"]=std::move(ds);
            attachEffect(bst,fx);
            cur.attachedStatus=bst; cur.attachedEffect=fx;
            trace("installed InvertAlcohol on bartender");
        }
    } else if (cls=="BCS_FamSkillAbility_ModifyDrinkDraw" || cls=="BCS_FamSkillAbility_HalveFamAlcoholAstequila") {
        // ModifyDrinkDraw +0x4A0 (0x144DD3EE0) -> SetDrinkDrawModifier (0x144DF6E50);
        // +0x4B0 (0x144DD3F60) -> ClearDrinkDrawModifier (0x144DEDC80).
        // HalveFamAlcoholAstequila +0x4A0 (0x144DD2B20): half of the bartender's AlcoholCurrent
        // (144DAB3A0), stores the value at subsystem+0x3F0 (144DF6DB0), then installs its
        // DrinkDrawModifier. +0x4B0 (0x144DD2CA0): clears modifier, 144DEDBC0 clears +0x3E8/+0x3F0.
        if (cls=="BCS_FamSkillAbility_HalveFamAlcoholAstequila" && bst) {
            const std::int64_t old=propInt(m,bst,"AlcoholCurrent",0);
            const std::int64_t half=old/2;
            Value r;
            callNative(m,bst,"BCS_DrinkerStatusComponent.SetCurrentAlcohol",{makeInt(half),makeBool(false)},r);
            cur.halvedTo=half;
            if (sub) set(sub,"@famHalveValue",makeInt(half));
            trace("halved bartender alcohol "+std::to_string(old)+" -> "+std::to_string(half));
        }
        if (sub) {
            set(sub,"DrinkDrawModifier",makeModifier(m,ability));
            set(sub,"@famDrinkDrawSource",makeObject(ability));
            if (cls=="BCS_FamSkillAbility_HalveFamAlcoholAstequila") set(sub,"@famHalveSource",makeObject(ability));
        }
        trace("installed DrinkDrawModifier");
    } else if (cls=="BCS_FamSkillAbility_PlayerMaxDownUnlessStronger") {
        // +0x4A0 (0x144DD5440) binds OnPlayer/FamAlcoholUpdatedByDrink handlers; the handlers
        // (0x144CF9600/0x144CF9A20 -> 144DD5420/144DD5430 -> 144DD5980) count the alcohol gained
        // this turn by each side; when both drank and player<=fam, 144DEB350 lowers the player's
        // AlcoholMax by MaxDownPerTurn (own +0x4E8, default 10) and a Fam event may bust them.
        // +0x4B0 (0x144DD5790) unbinds the handlers.
        cur.maxDown=valInt("MaxDownPerTurn",10);
        trace("armed, MaxDownPerTurn "+std::to_string(cur.maxDown));
    } else if (cls=="BCS_FamSkillAbility_ReplaceRandomTrick") {
        // +0x4A0 (0x144DD5E0): a random current trick (excluding the replacement candidates'
        // SkillItemIDs when bExcludeReplacementFromTargets, default true) is replaced by a random
        // enabled item of ReplacementCandidates via ReplaceSkillItem (0x144E0F5E0), then EndAbility.
        bool exclude=valBool("bExcludeReplacementFromTargets",true);
        std::vector<Instance*> candidates;
        std::vector<std::int64_t> candidateIds;
        if (const Value* arr=m.get(ability,"ReplacementCandidates"); arr && arr->kind==Kind::array) {
            for (const Value& v:arr->items) {
                Instance* a=resolveAsset(m,&v);
                if (!a || !m.isA(a,"BCS_SkillItemDataAsset")) continue;
                if (!propBool(m,a,"bIsEnabled",true)) continue;
                if (std::find(candidates.begin(),candidates.end(),a)!=candidates.end()) continue;
                candidates.push_back(a);
                candidateIds.push_back(cardId(m,a));
            }
        }
        std::vector<Instance*> targets;
        const Value* hand=progress ? m.get(progress,"CurrentSkillItems") : nullptr;
        if (hand && hand->kind==Kind::array) for (const Value& v:hand->items) {
            Instance* c=m.instance(v);
            if (!c || c->destroyed) continue;
            if (exclude && std::find(candidateIds.begin(),candidateIds.end(),cardId(m,c))!=candidateIds.end()) continue;
            targets.push_back(c);
        }
        if (candidates.empty() || targets.empty()) {
            trace("no replacement candidates or targets, ends");
            famSkillEndState(cur,"no targets");
            return;
        }
        Instance* target=targets[this->random(std::uint32_t(targets.size()))];
        Instance* repl=candidates[this->random(std::uint32_t(candidates.size()))];
        // ReplaceSkillItem (0x144E0F5E0): copy replacement via MakeSkillItemInstance (0x144E0CC40),
        // retire target (144E122F0), remove target, append copy, broadcast changes, then EndAbility.
        Value r;
        Instance* copy=nullptr;
        if (callNative(m,progress,"BCS_PlayerProgressSubsystem.MakeSkillItemInstance",
                       {makeObject(repl),makeObject(nullptr)},r)) copy=m.instance(r);
        if (!copy) {
            copy=make(repl->object,repl->classObject,repl->cls);
            copy->values=repl->values;
            copy->outer=progress;
        }
        Value& retired=ensureArray(m,progress,"RetiredSkillItems");
        Instance* evicted=retired.items.size()>=64 ? m.instance(retired.items.front()) : nullptr;
        set(progress,"LastRemovedTrick",makeObject(target));
        set(progress,"LastRemovedTrickRetiredEvicted",makeObject(evicted));
        { Value tv=makeObject(target); tv.name.clear(); retired.items.push_back(std::move(tv)); }
        while (retired.items.size()>64) retired.items.erase(retired.items.begin());
        Value& handArr=ensureArray(m,progress,"CurrentSkillItems");
        for (auto it=handArr.items.begin();it!=handArr.items.end();++it) if (m.instance(*it)==target) { handArr.items.erase(it); break; }
        { Value cv=makeObject(copy); cv.name.clear(); handArr.items.push_back(std::move(cv)); }
        broadcastEvent(m,progress,"OnCurrentSkillItemsChanged");
        broadcastEvent(m,progress,"OnCurrentSkillItemsRearranged");
        broadcastEvent(m,progress,"OnDirtyStateChanged");
        trace("replaced trick "+std::to_string(cardId(m,target))+" -> "+std::to_string(cardId(m,repl)));
        famSkillHandChanged();
        famSkillEndState(cur,"one shot");
        return;
    } else if (cls=="BCS_FamSkillAbility_RestrictTrickUse") {
        // +0x4A0 (0x144DD61F0) -> SetTrickUseRestriction (0x144DF7710): subsystem TrickUseRestriction
        // (+0x478) = ability Restriction (+0x4E8), broadcasts OnTrickUseConditionChanged;
        // +0x4B0 (0x144DD6270) -> ClearTrickUseRestriction (0x144DEE1E0) with defaults.
        bool req=false, lock=false;
        double mult=1.0; std::int64_t cost=0, add=0;
        if (const Value* rs=m.get(ability,"Restriction"); rs && rs->kind==Kind::structure) {
            if (const Value* f=rs->field("bRequirePlayerAlcoholAtLeastBartender")) req=truth(*f);
            if (const Value* f=rs->field("RequiredAlcoholMultiplier")) mult=number(*f);
            if (const Value* f=rs->field("bLockToFirstUsedSkillItemID")) lock=truth(*f);
            if (const Value* f=rs->field("TrickUseCoinCost")) cost=integer(*f);
            if (const Value* f=rs->field("RequiredAlcoholAddition")) add=integer(*f);
        }
        if (!std::isfinite(mult) || mult<0) mult=1.0;
        if (sub) {
            set(sub,"@famTrickRequireAlcoholAtLeast",makeBool(req));
            set(sub,"@famTrickRequiredAlcoholMultiplier",makeFloat(mult));
            set(sub,"@famTrickLockFirst",makeBool(lock));
            set(sub,"@famTrickCoinCost",makeInt(cost));
            set(sub,"@famTrickRequiredAlcoholAddition",makeInt(add));
            set(sub,"TrickUseRestriction",makeRestriction(req,mult,lock,cost,add));
            set(sub,"@famTrickRestrictionSource",makeObject(ability));
            broadcastEvent(m,sub,"OnTrickUseConditionChanged");
        }
        trace("restriction require>="+std::to_string(req)+" mult "+std::to_string(mult)+" lockFirst "+std::to_string(lock)+
              " coinCost "+std::to_string(cost)+" add "+std::to_string(add));
    } else if (cls=="BCS_FamSkillAbility_SealRandomTricks") {
        // +0x4A0 (0x144DD6380): SealChance (+0x4E8, default 1/3) seals unsealed usable tricks; the
        // CheckCard's SkillItemID uses CheckSealChance (+0x518, default 0.25), 1.0 always seals;
        // falls back to one random trick; seals via 144DF7520; stores the list (+0x520).
        // +0x4B0 (0x144DD6A20) unseals the stored list.
        const double sealChance=valNum("SealChance",0.33333334);
        const double checkChance=valNum("CheckSealChance",0.25);
        std::int64_t checkId=-1;
        Instance* cc=resolveAsset(m,m.get(ability,"CheckCard"));
        if (cc) checkId=cardId(m,cc);
        if (checkId<0) if (Instance* r=wrapRule(m)) {
            Instance* rc=resolveAsset(m,m.get(r,"CheckSkillItem"));
            if (rc) checkId=cardId(m,rc);
        }
        std::vector<Instance*> cands;
        const Value* hand=progress ? m.get(progress,"CurrentSkillItems") : nullptr;
        if (hand && hand->kind==Kind::array) for (const Value& v:hand->items) {
            Instance* c=m.instance(v);
            if (!c || c->destroyed) continue;
            if (!selectable(m,c) || truth(*m.get(c,"bIsSealed")) || !hasUsableTrick(m,c)) continue;
            cands.push_back(c);
        }
        if (cands.empty()) {
            trace("no tricks to seal, ends");
            famSkillEndState(cur,"no tricks");
            return;
        }
        std::vector<Instance*> sealed;
        std::vector<std::int64_t> ids;
        for (Instance* c:cands) {
            const double chance=(checkId>=0 && cardId(m,c)==checkId) ? checkChance : sealChance;
            const double roll=double(m.random()&0x7fff)/32768.0;
            if (chance>=1.0 || (chance>0.0 && roll<chance)) {
                sealed.push_back(c);
                ids.push_back(cardId(m,c));
            }
        }
        if (sealed.empty()) {
            Instance* pick=cands[this->random(std::uint32_t(cands.size()))];
            sealed.push_back(pick);
            ids.push_back(cardId(m,pick));
        }
        for (Instance* c:sealed) {
            set(c,"bIsSealed",makeBool(true));
            cur.cards.push_back(c);
        }
        broadcastEvent(m,sub,"OnTrickUseConditionChanged");
        std::string idList;
        for (std::int64_t id:ids) idList+=(idList.empty() ? "" : ",")+std::to_string(id);
        trace("sealed "+std::to_string(sealed.size())+"/"+std::to_string(cands.size())+" tricks ["+idList+"] chance "+std::to_string(sealChance));
    } else if (cls=="BCS_FamSkillAbility_BlindShuffleTricks") {
        // +0x4A0 (0x144DD1F20): usable current tricks get bIsFaceDown (+0x131) via 144DF7330 and
        // are shuffled in CurrentSkillItems via 144E12D20; +0x4B0 (0x144DD22A0) turns them face up.
        std::vector<Instance*> cards;
        const Value* hand=progress ? m.get(progress,"CurrentSkillItems") : nullptr;
        if (hand && hand->kind==Kind::array) for (const Value& v:hand->items) {
            Instance* c=m.instance(v);
            if (!c || c->destroyed) continue;
            if (!selectable(m,c) || !hasUsableTrick(m,c)) continue;
            cards.push_back(c);
        }
        if (cards.empty()) {
            trace("no tricks to shuffle, ends");
            famSkillEndState(cur,"no tricks");
            return;
        }
        for (Instance* c:cards) {
            set(c,"bIsFaceDown",makeBool(true));
            cur.cards.push_back(c);
        }
        broadcastEvent(m,sub,"OnTrickUseConditionChanged");
        // Shuffle their positions in CurrentSkillItems (144E12D20, up to 9 tries until changed).
        Value& handArr=ensureArray(m,progress,"CurrentSkillItems");
        std::vector<std::size_t> pos;
        for (std::size_t i=0;i<handArr.items.size();++i) {
            Instance* c=m.instance(handArr.items[i]);
            if (std::find(cards.begin(),cards.end(),c)!=cards.end()) pos.push_back(i);
        }
        if (pos.size()>1) {
            std::vector<Value> orig;
            for (std::size_t i:pos) orig.push_back(handArr.items[i]);
            for (int attempt=0;attempt<9;++attempt) {
                std::vector<Value> order=orig;
                for (std::size_t i=order.size();i>1;--i) {
                    const std::size_t j=this->random(std::uint32_t(i));
                    std::swap(order[i-1],order[j]);
                }
                bool changed=false;
                for (std::size_t k=0;k<order.size();++k) {
                    const Instance* a=m.instance(order[k]), *b=m.instance(orig[k]);
                    if (a!=b) { changed=true; break; }
                }
                if (changed || attempt==8) {
                    for (std::size_t k=0;k<pos.size();++k) handArr.items[pos[k]]=order[k];
                    break;
                }
            }
            broadcastEvent(m,progress,"OnCurrentSkillItemsChanged");
            broadcastEvent(m,progress,"OnCurrentSkillItemsRearranged");
            broadcastEvent(m,progress,"OnDirtyStateChanged");
        }
        trace("face down and shuffled "+std::to_string(cards.size())+" tricks");
    } else if (cls=="BCS_FamSkillAbility_ChangeAllTricksRandom") {
        // +0x4A0 (0x144DD2480 -> 0x144E082F0), then EndAbility (+0x440).
        trace("changed all tricks random ("+std::to_string(changeTricksRandom())+" replaced), ends");
        famSkillHandChanged();
        famSkillEndState(cur,"one shot");
        return;
    } else if (cls=="BCS_FamSkillAbility_LockRandomTrickType") {
        // +0x4A0 (0x144DD31E0): picks a random playable trick type (CanUseTrick) with a reroll
        // when it is CheckCard's SkillItemID (CheckRerollChance +0x510, default 1/3), stores the
        // SkillItemID (+0x528), binds OnCurrentSkillItemsChanged (0x144DD2DB0 re-seals new cards)
        // and seals all other usable tricks via 144DF7520; +0x4B0 (0x144DD3B90) unseals and unbinds.
        const double reroll=valNum("CheckRerollChance",0.33333334);
        std::int64_t checkId=-1;
        Instance* cc=resolveAsset(m,m.get(ability,"CheckCard"));
        if (cc) checkId=cardId(m,cc);
        if (checkId<0) if (Instance* r=wrapRule(m)) {
            Instance* rc=resolveAsset(m,m.get(r,"CheckSkillItem"));
            if (rc) checkId=cardId(m,rc);
        }
        std::vector<Instance*> playable;
        const Value* hand=progress ? m.get(progress,"CurrentSkillItems") : nullptr;
        if (hand && hand->kind==Kind::array) for (const Value& v:hand->items) {
            Instance* c=m.instance(v);
            if (!c || c->destroyed) continue;
            if (!selectable(m,c) || truth(*m.get(c,"bIsSealed")) || !hasUsableTrick(m,c)) continue;
            // 144DED770 CanUseTrick: keep only tricks playable now.
            bool ok=true;
            if (sub) if (auto it=m.natives.find("BCS_MainGameSubsystem.CanUseTrick"); it!=m.natives.end()) {
                Value cardVal=makeObject(c);
                Value why; why.kind=Kind::byte;
                Value res;
                std::vector<Value*> args{&cardVal,&why};
                const std::string key="BCS_MainGameSubsystem.CanUseTrick";
                Call call{m,sub,args,res,"CanUseTrick",&key};
                it->second(call);
                ok=truth(res);
            }
            if (ok) playable.push_back(c);
        }
        if (playable.empty()) {
            trace("no playable tricks, ends");
            famSkillEndState(cur,"no targets");
            return;
        }
        std::vector<std::pair<std::int64_t,Instance*>> types;
        for (Instance* c:playable) {
            const std::int64_t id=cardId(m,c);
            bool have=false;
            for (auto& [pid,pc]:types) if (pid==id) { have=true; break; }
            if (!have) types.push_back({id,c});
        }
        std::size_t pick=this->random(std::uint32_t(types.size()));
        if (types[pick].first==checkId && types.size()>1) {
            if (reroll>=1.0 || (reroll>0.0 && double(m.random()&0x7fff)/32768.0<reroll))
                pick=this->random(std::uint32_t(types.size()));
        }
        cur.lockedSkillId=types[pick].first;
        if (sub) set(sub,"@famLockedTrickId",makeInt(cur.lockedSkillId));
        std::int64_t sealed=0;
        std::string sealedIds;
        for (Instance* c:playable) {
            if (cardId(m,c)==cur.lockedSkillId) continue;
            set(c,"bIsSealed",makeBool(true));
            cur.cards.push_back(c);
            sealedIds+=(sealedIds.empty() ? "" : ",")+std::to_string(cardId(m,c));
            ++sealed;
        }
        if (sealed>0) broadcastEvent(m,sub,"OnTrickUseConditionChanged");
        trace("locked trick type "+std::to_string(cur.lockedSkillId)+
              " (check "+std::to_string(checkId)+"), sealed "+std::to_string(sealed)+" ["+sealedIds+"]");
    } else if (cls=="BCS_FamSkillAbility_BanDrinksUsedThisTurn") {
        // x64 slot +0x4B0 (0x144DD1AF0, OnSkillAbilityEnded): collects the DrinkIDs of the drinks
        // in the Player and Bartender DrinkHistory (+0x138) of CurrentTurn (144DD19E0) and calls
        // BanDrinkFromDeckOptionByDrinkID (144DEC0F0) for each: bIsEnabled (+0x30) = false on
        // matching drinks of DrinkDeckOptionMap (+0xD8) and the ID is added to +0x128.
        // Applied on activation (so the rule is visible at once) and again on end (x64 slot).
        famSkillBanDrinksUsedThisTurn();
    } else if (cls=="BCS_FamSkillAbility_BlessDrinksFamDrank") {
        // +0x4A0 (0x144DD1DE0) -> SetFamDrinkBlessing (0x144DF7220) stores the weak ability in
        // subsystem+0x460; +0x4B0 (0x144DD1E60) -> ClearFamDrinkBlessing (0x144DEDE30) clears it.
        // While set, OnBartenderDrinkedForBlessing blesses every drink the bartender drank.
        if (sub) set(sub,"@famBlessingSource",makeObject(ability));
        trace("blessing of Fam's drinks enabled");
    } else {
        // Any other native ability: keep the trace but no state.
        trace("no implementation");
    }
}
}

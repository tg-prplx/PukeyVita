// Late effects of the drinker status (R035): BCS_DrinkerStatusComponent.DrinkResultEffects
// (BCS_DrinkResultEffect_AddAlcohol, _GiveDeltaAlcohol, _InvertAlcohol, _OverkillOnly, bDoOnce) and
// DrawCardEffects (BCS_DrawCardEffect_Random, _ReplaceHand), and the drinker status natives the
// board does not register. Semantics from the x64 code (build/code/r035_effects.md):
//   0x144DA9EE0 ApplyDrink / 0x144DAAC00 PreviewAlcoholDelta,
//   0x144DABF70 AddAlcohol::GetApplyResultToAlcohol (in + Value),
//   0x144DABFA0 AddAlcohol::PostApply (AutoRemoveRemainTurn--, remove the card at 0),
//   0x144DABF80 GiveDeltaAlcohol::GetApplyResultToAlcohol (DeltaAlcohol = max(in, 0), return 0),
//   0x144DAC070 GiveDeltaAlcohol::PostApply (give DeltaAlcohol to the bartender),
//   0x144DAC1A0 InvertAlcohol::GetApplyResultToAlcohol (negate, not below current),
//   0x144DD6C10 OverkillOnly::GetApplyResultToAlcohol (keep 6 below max inside the margin),
//   0x144CF5B00 base GetApplyResultToAlcohol (identity), 0x144DABD10 give delta to bartender,
//   0x144CF59E0 DrawCardEffect::GetAdditionalSkillItemDataAssets, 0x144DAB890
//   ApplyReplaceHandOnDraw, 0x144DABB40 QueueReplaceHandOnNextDraw.
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::io::Kind;
namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }
std::int64_t clamp99(std::int64_t v) { return std::max<std::int64_t>(-99,std::min<std::int64_t>(99,v)); }
Value& arrayAt(Instance* i,const char* n) {
    Value& v=i->values[n];
    if (v.kind!=Kind::array) { v.kind=Kind::array; v.name=n; }
    return v;
}
// 144D9CCA0 / 144DD6D90: the first OverkillOnly effect is moved to the end of the list.
std::vector<Instance*> moveOverkillLast(Machine& vm,const std::vector<Instance*>& in) {
    std::vector<Instance*> l=in;
    for (std::size_t i=0;i<l.size();++i) if (vm.isA(l[i],"BCS_DrinkResultEffect_OverkillOnly")) {
        Instance* e=l[i];
        l.erase(l.begin()+std::ptrdiff_t(i));
        l.push_back(e);
        break;
    }
    return l;
}
}

// The player's DrinkerStatusComponent through BCS_MainGameSubsystem.Player (0x144DABA90).
Instance* MainGame::playerDrinkerStatus() {
    Instance* s=vm->wrap(std::string("BCS_MainGameSubsystem"));
    Instance* p=s ? vm->instance(*vm->get(s,"Player")) : nullptr;
    return p ? vm->instance(*vm->get(p,"DrinkerStatus")) : nullptr;
}

// Native implementations of BCS_DrinkResultEffect::GetApplyResultToAlcohol (vtable +0x2B8).
std::int64_t MainGame::applyDrinkEffectNative(Instance* e,std::int64_t in) {
    if (!e) return in;
    // 0x144DABF80: DeltaAlcohol = max(in, 0); the alcohol result becomes 0.
    if (vm->isA(e,"BCS_DrinkResultEffect_GiveDeltaAlcohol")) {
        set(e,"DeltaAlcohol",makeInt(std::max<std::int64_t>(0,in)));
        return 0;
    }
    // 0x144DAC1A0: positive becomes -min(in, max(0, AlcoholCurrent)); negative is negated.
    if (vm->isA(e,"BCS_DrinkResultEffect_InvertAlcohol")) {
        if (in==0) return 0;
        Instance* st=vm->instance(*vm->get(e,"DrinkerStatus"));
        if (!st && e->outer && vm->isA(e->outer,"BCS_DrinkerStatusComponent")) st=e->outer;
        if (!st) return in;
        const std::int64_t cur=integer(*vm->get(st,"AlcoholCurrent"));
        if (in>0) return -std::min<std::int64_t>(in,std::max<std::int64_t>(0,cur));
        return std::max<std::int64_t>(-99,std::min<std::int64_t>(99,-in));
    }
    // 0x144DD6C10: with AlcoholCurrent + in between AlcoholMax and AlcoholMax + margin, the
    // result is lowered so the total becomes AlcoholMax - 6 (never below 0); above the margin
    // the drink result is left alone (bust).
    if (vm->isA(e,"BCS_DrinkResultEffect_OverkillOnly")) {
        Instance* st=nullptr;
        if (auto it=e->values.find("@status"); it!=e->values.end()) st=vm->instance(it->second);
        if (!st && e->outer && vm->isA(e->outer,"BCS_DrinkerStatusComponent")) st=e->outer;
        if (!st) st=vm->instance(*vm->get(e,"DrinkerStatus"));
        if (!st) return in;
        const std::int64_t cur=integer(*vm->get(st,"AlcoholCurrent"));
        const std::int64_t mx=integer(*vm->get(st,"AlcoholMax"));
        const std::int64_t total=cur+in;
        std::int64_t margin=10;
        Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
        Instance* rule=sub ? vm->instance(*vm->get(sub,"MainGameRule")) : nullptr;
        if (rule) margin=std::max<std::int64_t>(1,integer(*vm->get(rule,"OverkillAlcoholMargin")));
        if (total>=mx+margin) return in;
        if (total<mx) return in;
        std::int64_t keep=6;
        if (auto it=e->values.find("@keep"); it!=e->values.end()) keep=integer(it->second);
        std::int64_t base=mx-keep;
        if (base<0) base=0;
        return base-cur;
    }
    // 0x144DABF70: AddAlcohol returns Value + in.
    if (vm->isA(e,"BCS_DrinkResultEffect_AddAlcohol")) return in+integer(*vm->get(e,"Value"));
    // 0x144CF5B00: base implementation is the identity.
    return in;
}

// 144CF5A70: BP override of GetApplyResultToAlcohol if the class has one, else the native one.
std::int64_t MainGame::applyDrinkEffect(Instance* e,std::int64_t in) {
    if (!e) return in;
    std::int64_t out=in;
    const Function* f=e->classObject>=0 ? vm->find(e->classObject,"GetApplyResultToAlcohol") : nullptr;
    if (f) {
        Value a=makeInt(in), r;
        std::vector<Value*> args{&a};
        if (vm->call(e,*f,args,&r) && r.kind!=Kind::unknown) out=integer(r);
        else out=applyDrinkEffectNative(e,in);
    } else out=applyDrinkEffectNative(e,in);
    if (vm->trace) vm->trace("drink effect "+e->cls+" "+std::to_string(in)+" -> "+std::to_string(out));
    return out;
}

// Native PostApply implementations (vtable +0x2C0). OverkillOnly/InvertAlcohol/base are empty.
void MainGame::postDrinkEffectNative(Instance* e) {
    if (!e) return;
    // 0x144DABFA0: decrement OwnerSkillItem.AutoRemoveRemainTurn; at <= 0 remove the card from
    // the hand (144E0F410: LastRemovedTrick, RetiredSkillItems, CurrentSkillItems, delegates).
    if (vm->isA(e,"BCS_DrinkResultEffect_AddAlcohol")) {
        Instance* owner=vm->instance(*vm->get(e,"OwnerSkillItem"));
        if (!owner) return;
        const std::int64_t remain=integer(*vm->get(owner,"AutoRemoveRemainTurn"))-1;
        set(owner,"AutoRemoveRemainTurn",makeInt(remain));
        if (vm->trace) vm->trace("drink effect post "+e->cls+" auto-remove remain "+std::to_string(remain));
        if (remain>0) return;
        Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
        if (!p) return;
        Value& cur=arrayAt(p,"CurrentSkillItems");
        auto it=std::find_if(cur.items.begin(),cur.items.end(),[&](const Value& v) { return vm->instance(v)==owner; });
        if (it==cur.items.end()) return;
        Value ov=makeObject(owner); ov.name="LastRemovedTrick"; p->values["LastRemovedTrick"]=ov;
        Value& retired=arrayAt(p,"RetiredSkillItems");
        Value rv=makeObject(owner); rv.name.clear(); retired.items.push_back(rv);
        cur.items.erase(it);
        for (const char* n:{"OnCurrentSkillItemsChanged","OnDirtyStateChanged"})
            if (auto d=p->values.find(n); d!=p->values.end()) vm->broadcast(d->second);
        if (vm->trace) vm->trace("drink effect auto-remove skill item, hand "+std::to_string(cur.items.size()));
        return;
    }
    // 0x144DAC070: transfer DeltaAlcohol to the bartender (144DABD10): InvertAlcohol and
    // OverkillOnly of the bartender apply to the delta, then 144DA9A90 updates the alcohol and
    // Bust runs when AlcoholCurrent >= AlcoholMax.
    if (vm->isA(e,"BCS_DrinkResultEffect_GiveDeltaAlcohol")) {
        Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
        if (!sub) return;
        Instance* ownerSkill=vm->instance(*vm->get(e,"OwnerSkillItem"));
        // 144DF4AD0: note the skill item in MainGameSubsystem +0x2E0 when SkillItemID != 0.
        if (ownerSkill && integer(*vm->get(ownerSkill,"SkillItemID"))!=0) {
            Value& used=arrayAt(sub,"@usedSkillItems");
            Value uv=makeObject(ownerSkill); uv.name.clear(); used.items.push_back(uv);
        }
        Instance* bartender=vm->instance(*vm->get(sub,"Bartender"));
        Instance* bst=bartender ? vm->instance(*vm->get(bartender,"DrinkerStatus")) : nullptr;
        if (!bst) return;
        std::int64_t in=integer(*vm->get(e,"DeltaAlcohol"));
        Instance* inv=nullptr; Instance* ovk=nullptr;
        if (Value* beff=vm->get(bst,"DrinkResultEffects")) for (auto& v:beff->items) {
            Instance* x=vm->instance(v);
            if (!x) continue;
            if (!inv && vm->isA(x,"BCS_DrinkResultEffect_InvertAlcohol")) inv=x;
            if (!ovk && vm->isA(x,"BCS_DrinkResultEffect_OverkillOnly")) ovk=x;
        }
        if (inv) in=applyDrinkEffect(inv,in);
        const std::int64_t out=ovk ? applyDrinkEffect(ovk,in) : in;
        const std::int64_t oldCur=integer(*vm->get(bst,"AlcoholCurrent"));
        const std::int64_t mx=integer(*vm->get(bst,"AlcoholMax"));
        // 144DA9A90 -> 144DAB3A0(bst, oldCur + out, true).
        set(bst,"AlcoholPrevious",makeInt(oldCur));
        const std::int64_t newCur=std::max<std::int64_t>(0,oldCur+out);
        set(bst,"AlcoholCurrent",makeInt(newCur));
        const double pct=mx>0 ? std::min(1.0,double(newCur)/double(mx)) : 0.0;
        set(bst,"AlcoholCurrentPercent",makeFloat(pct));
        Value state=makeInt(pct>0.6 ? 2 : pct>0.2 ? 1 : 0);
        state.kind=Kind::byte;
        set(bst,"AlcoholState",state);
        if (out>0) set(bst,"TotalAlcoholConsumed",makeInt(integer(*vm->get(bst,"TotalAlcoholConsumed"))+out));
        if (auto d=bst->values.find("OnUpdatedAlcohol"); d!=bst->values.end()) {
            Value o=makeObject(bst->outer);
            vm->broadcast(d->second,{&o});
        }
        if (vm->trace) vm->trace("drink effect GiveDeltaAlcohol post bartender "+std::to_string(oldCur)+" -> "+std::to_string(newCur)+"/"+std::to_string(mx));
        if (newCur>=mx) {
            const bool was=truth(*vm->get(bst,"bBusted"));
            std::int64_t margin=10;
            Instance* rule=vm->instance(*vm->get(sub,"MainGameRule"));
            if (rule) margin=std::max<std::int64_t>(1,integer(*vm->get(rule,"OverkillAlcoholMargin")));
            const bool special=out>0 && ovk && oldCur<mx+margin;
            if (!was && special && ownerSkill) {
                // 144DF2C60: remember the skill item id of the overkill (MainGameSubsystem +0x2D8).
                const std::int64_t id=integer(*vm->get(ownerSkill,"SkillItemID"));
                if (id!=0) sub->values["@overkillSkillItemID"]=makeInt(id);
            }
            bustDrinker(bst);
        }
    }
}

// 144CF5CE0: BP override of PostApply if present, else the native one.
void MainGame::postDrinkEffect(Instance* e) {
    if (!e) return;
    const Function* f=e->classObject>=0 ? vm->find(e->classObject,"PostApply") : nullptr;
    if (f) { std::vector<Value*> none; Value r; vm->call(e,*f,none,&r); return; }
    postDrinkEffectNative(e);
}

// BCS_DrinkerStatusComponent.Bust (0x144DA9BF0): bBusted = true; on the player the main game's
// flag +0x66B (Overflow >= OverkillAlcoholMargin, 144DF4A10) is refreshed; OnBusted(owner).
void MainGame::bustDrinker(Instance* s) {
    if (!s) return;
    set(s,"bBusted",makeBool(true));
    Instance* owner=s->outer;
    if (!owner) owner=vm->instance(*vm->get(s,"OwnerDrinker"));
    if (owner && vm->isA(owner,"BCS_Drinker_Player")) {
        Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
        if (sub) {
            const std::int64_t overflow=std::max<std::int64_t>(0,integer(*vm->get(s,"AlcoholCurrent"))-integer(*vm->get(s,"AlcoholMax")));
            std::int64_t margin=10;
            Instance* rule=vm->instance(*vm->get(sub,"MainGameRule"));
            if (rule) margin=std::max<std::int64_t>(1,integer(*vm->get(rule,"OverkillAlcoholMargin")));
            set(sub,"@playerOverkilled",makeBool(overflow>=margin));
        }
    }
    if (auto it=s->values.find("OnBusted"); it!=s->values.end()) {
        Value o=makeObject(owner ? s->outer : nullptr);
        vm->broadcast(it->second,{&o});
    }
    if (vm->trace) vm->trace("bust "+(s->outer ? s->outer->cls : s->cls));
}

// SpawnObject of an effect class (native /Script/Bacchus.BCS_* or BP /Game/.../BP_*).
Instance* MainGame::spawnEffectInstance(const Value& classArg,const Value& outerArg) {
    std::string cls;
    int clsObj=-1, cdo=-1;
    int obj=vm->resolve(classArg);
    if (obj>=0) {
        const auto& k=vm->objects.all[std::size_t(obj)];
        const std::string pkg=k.package;
        std::string name=k.name;
        const std::string leaf=pkg.substr(pkg.rfind('/')==std::string::npos ? 0 : pkg.rfind('/')+1);
        if (name.size()>2 && name.compare(name.size()-2,2,"_C")==0) {
            cls=name; clsObj=obj;
        } else {
            const int c=vm->objects.find(pkg,leaf+"_C");
            if (c>=0) { clsObj=c; cls=vm->objects.all[std::size_t(c)].name; }
            else { clsObj=obj; cls=name; }
        }
        cdo=vm->objects.find(pkg,"Default__"+cls);
    } else if (!classArg.s.empty()) {
        std::string p=classArg.s;
        const auto dot=p.rfind('.');
        const auto slash=p.rfind('/');
        cls=p.substr(std::max(dot,slash)==std::string::npos ? 0 : std::max(dot,slash)+1);
        if (p.compare(0,6,"/Game/")==0) {
            const std::string pkg=p.substr(0,dot==std::string::npos ? p.size() : dot);
            if (vm->require(pkg)) {
                const std::string leaf=pkg.substr(pkg.rfind('/')==std::string::npos ? 0 : pkg.rfind('/')+1);
                int c=vm->objects.find(pkg,leaf+"_C");
                if (c<0) c=vm->objects.find(pkg,cls);
                if (c>=0) {
                    clsObj=c;
                    cls=vm->objects.all[std::size_t(c)].name;
                    cdo=vm->objects.find(pkg,"Default__"+cls);
                }
            }
        }
    }
    std::string nativeName=cls;
    if (nativeName.size()>2 && nativeName.compare(nativeName.size()-2,2,"_C")==0) nativeName.resize(nativeName.size()-2);
    if (nativeName.find("DrinkResultEffect")==std::string::npos && nativeName.find("DrawCardEffect")==std::string::npos) return nullptr;
    Instance* fx=make(cdo,clsObj,cls);
    fx->outer=vm->instance(outerArg);
    if (cdo<0) {
        if (nativeName=="BCS_DrinkResultEffect_GiveDeltaAlcohol") { set(fx,"bDoOnce",makeBool(true)); set(fx,"DeltaAlcohol",makeInt(0)); }
        else if (nativeName=="BCS_DrinkResultEffect_AddAlcohol") { set(fx,"bDoOnce",makeBool(false)); set(fx,"Value",makeInt(0)); }
        else if (nativeName=="BCS_DrinkResultEffect_InvertAlcohol") { set(fx,"bDoOnce",makeBool(false)); set(fx,"DrinkerStatus",makeObject(fx->outer)); }
        else if (nativeName=="BCS_DrinkResultEffect_OverkillOnly") {
            set(fx,"bDoOnce",makeBool(false));
            fx->values["@keep"]=makeInt(6);
            fx->values["@status"]=makeObject(fx->outer);
        } else if (nativeName=="BCS_DrawCardEffect_Random") arrayAt(fx,"AdditionalSkillItemDataAssets");
        else if (nativeName=="BCS_DrawCardEffect_ReplaceHand") arrayAt(fx,"ReplacementSkillItems");
    }
    if (vm->trace) vm->trace("spawn effect "+cls+(cdo>=0 ? " cdo "+std::to_string(cdo) : std::string()));
    return fx;
}

void MainGame::attachEffects() {
    Machine& m=*vm;

    // The board calls drinkResultEffects without the per-glass multipliers; keep them on the
    // status for the duration of its Drink / WouldBustOnDrink.
    for (const char* n:{"BCS_DrinkerStatusComponent.Drink","BCS_DrinkerStatusComponent.WouldBustOnDrink"}) {
        auto it=m.natives.find(n);
        if (it==m.natives.end()) continue;
        auto old=it->second;
        m.natives[n]=[old](Call& c) {
            Instance* self=c.self;
            if (self && c.args.size()>1 && c.args[1]) {
                Value v=*c.args[1];
                v.name="@fxMultipliers";
                self->values["@fxMultipliers"]=std::move(v);
            }
            old(c);
            if (self) self->values.erase("@fxMultipliers");
        };
    }

    // The native parent implementations that BP effect classes call (GetApplyResultToAlcohol /
    // PostApply); they dispatch on the native class of the object.
    m.natives["BCS_DrinkResultEffect.GetApplyResultToAlcohol"]=[this](Call& c) {
        c.result=makeInt(applyDrinkEffectNative(c.self,integer(arg(c,0))));
    };
    m.natives["BCS_DrinkResultEffect.PostApply"]=[this](Call& c) { postDrinkEffectNative(c.self); };

    // Drinker status natives missing in maingame_board.cpp.
    // Bust (exec 0x144CF7060 -> 0x144DA9BF0).
    m.natives["BCS_DrinkerStatusComponent.Bust"]=[this](Call& c) { bustDrinker(c.self); };
    // CanDrink (0x144CF7080): AlcoholCurrent < AlcoholMax.
    m.natives["BCS_DrinkerStatusComponent.CanDrink"]=[this](Call& c) {
        Instance* s=c.self;
        c.result=makeBool(s && integer(*vm->get(s,"AlcoholCurrent"))<integer(*vm->get(s,"AlcoholMax")));
    };
    // IsBustable (0x144CF9050): AlcoholCurrent > AlcoholMax (strict, as in x64).
    m.natives["BCS_DrinkerStatusComponent.IsBustable"]=[this](Call& c) {
        Instance* s=c.self;
        c.result=makeBool(s && integer(*vm->get(s,"AlcoholCurrent"))>integer(*vm->get(s,"AlcoholMax")));
    };
    // IsBusted (0x144CF9080): bBusted (+0x120).
    m.natives["BCS_DrinkerStatusComponent.IsBusted"]=[this](Call& c) {
        c.result=makeBool(c.self && truth(*vm->get(c.self,"bBusted")));
    };
    // GetAlcoholOverflow (0x144DAA860): max(0, AlcoholCurrent - AlcoholMax).
    m.natives["BCS_DrinkerStatusComponent.GetAlcoholOverflow"]=[this](Call& c) {
        Instance* s=c.self;
        std::int64_t v=0;
        if (s) v=std::max<std::int64_t>(0,integer(*vm->get(s,"AlcoholCurrent"))-integer(*vm->get(s,"AlcoholMax")));
        c.result=makeInt(v);
    };
    // GetLastDrinkAlcoholSum (0x144DAA9E0): raw Alcohol of the drinks of the current turn in
    // DrinkHistory. Kept as the turn and the sum of the last Drink.
    m.natives["BCS_DrinkerStatusComponent.GetLastDrinkAlcoholSum"]=[this](Call& c) {
        std::int64_t v=0;
        Instance* s=c.self;
        Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
        if (s && sub) {
            auto t=s->values.find("@drinkHistoryTurn");
            auto d=s->values.find("@drinkHistorySum");
            if (t!=s->values.end() && d!=s->values.end() && integer(t->second)==integer(*vm->get(sub,"CurrentTurn"))) v=integer(d->second);
        }
        c.result=makeInt(v);
    };
    // LevelUp (0x144DAABD0): ++Level (+0x188).
    m.natives["BCS_DrinkerStatusComponent.LevelUp"]=[this](Call& c) {
        if (!c.self) return;
        set(c.self,"Level",makeInt(integer(*vm->get(c.self,"Level"))+1));
    };
    // Init (0x144DAAB80): max/threshold/offset, LevelUpThreshold += RandRange(Min, Max) with the
    // game's generator (0x141EA8890: (rand()&0x7fff)*(Max-Min+1)/32768, inclusive).
    m.natives["BCS_DrinkerStatusComponent.Init"]=[this](Call& c) {
        Instance* s=c.self;
        if (!s) return;
        const std::int64_t mx=integer(arg(c,0)), th=integer(arg(c,1));
        Value off=arg(c,2);
        if (off.kind!=Kind::structure) { off=Value{}; off.kind=Kind::structure; off.type="Int32Interval"; }
        std::int64_t mn=0, hi=0;
        if (const Value* f=off.field("Min")) mn=integer(*f);
        else if (!off.items.empty()) mn=integer(off.items[0]);
        if (const Value* f=off.field("Max")) hi=integer(*f);
        else if (off.items.size()>1) hi=integer(off.items[1]);
        std::int64_t rnd=mn;
        const std::int64_t span=hi-mn;
        if (span>=0) rnd=mn+std::int64_t(double(vm->random()&0x7fff)*double(span+1)/32768.0);
        set(s,"AlcoholMax",makeInt(mx));
        set(s,"DefaultAlcoholMax",makeInt(mx));
        set(s,"LevelUpThreshold",makeInt(th+rnd));
        set(s,"DefaultLevelUpThreshold",makeInt(th));
        off.name="LevelUpThresholdOffset";
        s->values["LevelUpThresholdOffset"]=off;
    };
    // PreviewAlcoholDelta(Drinks, Multipliers) (0x144CF9F10 -> 0x144DAABE0): the total delta
    // after the result effects, without side effects on the drinker.
    m.natives["BCS_DrinkerStatusComponent.PreviewAlcoholDelta"]=[this](Call& c) {
        Instance* s=c.self;
        if (!s) { c.result=makeInt(0); return; }
        Value mult=arg(c,1);
        mult.name="@fxMultipliers";
        s->values["@fxMultipliers"]=std::move(mult);
        const std::int64_t d=drinkResultEffects(s,arg(c,0),0,false);
        s->values.erase("@fxMultipliers");
        c.result=makeInt(d);
    };

    // DrawCardEffect: GetAdditionalSkillItemDataAssets (0x144CF59E0 / base 0x1444865D0)
    // returns the array at +0x60 (AdditionalSkillItemDataAssets of _Random, ReplacementSkillItems
    // of _ReplaceHand); the base class returns an empty array.
    m.natives["BCS_DrawCardEffect.GetAdditionalSkillItemDataAssets"]=[this](Call& c) {
        Value out;
        if (c.self) {
            const char* prop=vm->isA(c.self,"BCS_DrawCardEffect_ReplaceHand") ? "ReplacementSkillItems" : "AdditionalSkillItemDataAssets";
            const Value* a=vm->get(c.self,prop);
            if (a && a->kind==Kind::array) out=*a;
        }
        out.name.clear();
        if (out.kind!=Kind::array) { out=Value{}; out.kind=Kind::array; }
        for (auto& e:out.items) e.name.clear();
        c.result=out;
    };
    // ApplyReplaceHandOnDraw (0x144DAB890): the ReplaceHand effect with the most replacement
    // cards wins; DrawCardEffects is cleared and gets that effect once; the hand is cleared
    // (144E08A50: CurrentSkillItems/RetiredSkillItems, OnCurrentSkillItemsChanged/Dirty).
    m.natives["BCS_DrawCardEffectLibrary.ApplyReplaceHandOnDraw"]=[this](Call& c) {
        c.result=makeBool(false);
        Instance* status=playerDrinkerStatus();
        if (!status) return;
        Value* eff=vm->get(status,"DrawCardEffects");
        if (!eff) return;
        if (eff->kind!=Kind::array) { eff->kind=Kind::array; eff->name="DrawCardEffects"; }
        Instance* best=nullptr;
        std::size_t bestCount=0;
        for (auto& v:eff->items) {
            Instance* e=vm->instance(v);
            if (!e || !vm->isA(e,"BCS_DrawCardEffect_ReplaceHand")) continue;
            const Value* items=vm->get(e,"ReplacementSkillItems");
            const std::size_t n=items && items->kind==Kind::array ? items->items.size() : 0;
            if (!best || n>bestCount) { best=e; bestCount=n; }
        }
        if (!best) return;
        eff->items.clear();
        if (bestCount>0) { Value v=makeObject(best); v.name.clear(); eff->items.push_back(v); }
        Instance* prog=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
        if (prog) {
            if (Value* cur=vm->get(prog,"CurrentSkillItems")) if (cur->kind==Kind::array) cur->items.clear();
            if (Value* old=vm->get(prog,"RetiredSkillItems")) if (old->kind==Kind::array) old->items.clear();
            for (const char* n:{"OnCurrentSkillItemsChanged","OnDirtyStateChanged"})
                if (auto d=prog->values.find(n); d!=prog->values.end()) vm->broadcast(d->second);
        }
        if (vm->trace) vm->trace("draw effect ReplaceHand applied ("+std::to_string(bestCount)+" cards)");
        c.result=makeBool(true);
    };
    // QueueReplaceHandOnNextDraw(WorldContext, Items) (0x144DABB40): a new ReplaceHand effect
    // with ReplacementSkillItems = Items, appended to the player's DrawCardEffects.
    m.natives["BCS_DrawCardEffectLibrary.QueueReplaceHandOnNextDraw"]=[this](Call& c) {
        Instance* status=playerDrinkerStatus();
        if (!status) return;
        Instance* fx=make(-1,-1,"BCS_DrawCardEffect_ReplaceHand");
        fx->outer=status;
        Value items=arg(c,1);
        items.name="ReplacementSkillItems";
        if (items.kind!=Kind::array) { items=Value{}; items.kind=Kind::array; items.name="ReplacementSkillItems"; }
        for (auto& e:items.items) e.name.clear();
        fx->values["ReplacementSkillItems"]=std::move(items);
        Value& arr=arrayAt(status,"DrawCardEffects");
        Value v=makeObject(fx); v.name.clear(); arr.items.push_back(v);
        if (vm->trace) vm->trace("draw effect ReplaceHand queued ("+std::to_string(arr.items.size())+")");
    };

    // The effects of the trick cards on the hand (R087). AddCurrentSkillItem(Asset) (0x144E05910): a
    // copy of the card joins the hand while there is room under the limit, else nothing happens.
    m.natives["BCS_PlayerProgressSubsystem.AddCurrentSkillItem"]=[this](Call& c) {
        Instance* progress=soulProgress();
        Value& hand=arrayAt(progress,"CurrentSkillItems");
        auto call=[this,progress](const char* key,std::vector<Value*> args) {
            Value r;
            const auto it=vm->natives.find(key);
            if (it==vm->natives.end()) return r;
            const std::string name=it->first.substr(it->first.find('.')+1);
            Call n{*vm,progress,args,r,name,&it->first};
            it->second(n);
            return r;
        };
        const std::int64_t limit=integer(call("BCS_PlayerProgressSubsystem.GetHandLimit",{}));
        Value asset=arg(c,0), none;
        if (!vm->instance(asset)) return;
        if (std::int64_t(hand.items.size())>=limit) { if (vm->trace) vm->trace("hand is full ("+std::to_string(limit)+")"); return; }
        const Value copy=call("BCS_PlayerProgressSubsystem.MakeSkillItemInstance",{&asset,&none});
        Instance* card=vm->instance(copy);
        if (!card) return;
        arrayAt(progress,"CurrentSkillItems").items.push_back(makeObject(card));
        if (vm->trace) vm->trace("hand + "+(card->object>=0 ? vm->objects.all[std::size_t(card->object)].name : card->cls)+" by a trick");
        for (const char* n:{"OnDirtyStateChanged","OnCurrentSkillItemsChanged"})
            if (auto d=progress->values.find(n); d!=progress->values.end()) { const Value delegate=d->second; vm->broadcast(delegate); }
    };
    m.natives["BCS_PlayerProgressSubsystem.ChangeAllCurrentSkillItemsByRandom"]=[this](Call&) {
        const std::int64_t n=changeTricksRandom();
        if (vm->trace) vm->trace("tricks of the hand changed: "+std::to_string(n));
        famSkillHandChanged();
    };
    m.natives["BCS_PlayerProgressSubsystem.GetCurrentRoundIndex"]=[this](Call& c) { c.result=makeInt(integer(*vm->get(soulProgress(),"CurrentRound"))); };
    // ResetToDefault: the alcohol of the asset, DefaultAlcohol (+0xB0).
    m.natives["BCS_DrinkDataAsset.ResetToDefault"]=[this](Call& c) {
        const Value* own=c.self && c.self->object>=0 ? vm->objects.property(c.self->object,"Alcohol") : nullptr;
        if (own) set(c.self,"Alcohol",*own);
    };

    // GameplayStatics.SpawnObject of the effect classes: keep the widget path of umg_natives and
    // create native/BP effect objects otherwise.
    auto spawnIt=m.natives.find("GameplayStatics.SpawnObject");
    if (spawnIt!=m.natives.end()) {
        auto base=spawnIt->second;
        m.natives["GameplayStatics.SpawnObject"]=[this,base](Call& c) {
            base(c);
            if (c.result.instance || c.result.object>=0) return;
            Instance* fx=spawnEffectInstance(arg(c,0),arg(c,1));
            if (fx) { c.result=makeObject(fx); c.result.name.clear(); }
        };
    }
}

// Drink / WouldBustOnDrink (maingame_board.cpp): sum = the drinks' FinalAlcohol sum; returns the
// alcohol delta after the result effects. apply=false: a preview without side effects.
std::int64_t MainGame::drinkResultEffects(Instance* status,const Value& drinks,std::int64_t sum,bool apply) {
    if (!status) return sum;
    (void)sum;
    const Value* mults=nullptr;
    if (auto mitt=status->values.find("@fxMultipliers"); mitt!=status->values.end()) mults=&mitt->second;
    Value* effArr=vm->get(status,"DrinkResultEffects");
    if (effArr && effArr->kind!=Kind::array) { effArr->kind=Kind::array; effArr->name="DrinkResultEffects"; }

    Instance* progress=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
    auto inHand=[&](Instance* item)->bool {
        if (!progress || !item) return false;
        const Value* cur=progress->values.count("CurrentSkillItems") ? &progress->values["CurrentSkillItems"] : nullptr;
        if (!cur || cur->kind!=Kind::array) return false;
        for (auto& v:cur->items) if (vm->instance(v)==item) return true;
        return false;
    };
    auto autoRemoveMissing=[&](Instance* e)->bool {
        Instance* owner=vm->instance(*vm->get(e,"OwnerSkillItem"));
        if (!owner) return false;
        if (!truth(*vm->get(owner,"bAutoRemove"))) return false;
        return !inHand(owner);
    };
    auto isPlayerStatus=[&] {
        if (status->outer && vm->isA(status->outer,"BCS_Drinker_Player")) return true;
        Instance* ps=playerDrinkerStatus();
        return ps && ps==status;
    };

    // Diagnostics: PV_FX=<class>[:value] installs one effect on the player's first Drink.
    if (apply && !status->values.count("@pvFxDone")) {
        status->values["@pvFxDone"]=makeBool(true);
        if (const char* env=std::getenv("PV_FX")) {
            std::string spec=env, val;
            if (auto pos=spec.find(':'); pos!=std::string::npos) { val=spec.substr(pos+1); spec.resize(pos); }
            if (!spec.empty() && isPlayerStatus()) {
                std::string full=spec;
                if (full.rfind("BCS_",0)!=0 && full.rfind("BP_",0)!=0) {
                    if (full=="MultiplyAlco") full="BP_DrinkResultEffect_MultiplyAlco";
                    else if (full=="AddAlcohol") full="BCS_DrinkResultEffect_AddAlcohol";
                    else if (full=="GiveDeltaAlcohol") full="BCS_DrinkResultEffect_GiveDeltaAlcohol";
                    else if (full=="InvertAlcohol") full="BCS_DrinkResultEffect_InvertAlcohol";
                    else if (full=="OverkillOnly") full="BCS_DrinkResultEffect_OverkillOnly";
                    else if (full=="DrawCardEffect_Random") full="BCS_DrawCardEffect_Random";
                    else if (full=="DrawCardEffect_ReplaceHand") full="BCS_DrawCardEffect_ReplaceHand";
                    else full="BCS_DrinkResultEffect_"+full;
                }
                Value clsVal;
                if (full.rfind("BP_",0)==0) {
                    const std::string pkg="/Game/Bacchus/Gameplay/MainGame/Drink/DrinkResultEffect/"+full;
                    if (vm->require(pkg)) { clsVal.kind=Kind::str; clsVal.s=pkg+"."+full+"_C"; }
                } else { clsVal.kind=Kind::str; clsVal.s="/Script/Bacchus."+full; }
                Value outerv; outerv.kind=Kind::object; outerv.instance=status;
                // Diagnostics for DrawCardEffects: a fresh skill card asset as the effect payload.
                auto testCard=[&]() -> Value {
                    const std::string pkg="/Game/Bacchus/Gameplay/MainGame/SkillItem/DA_SkillItemV2_0001";
                    if (!vm->require(pkg)) return Value{};
                    return makeObject(vm->wrap(vm->objects.find(pkg,"DA_SkillItemV2_0001")));
                };
                if (full=="BCS_DrawCardEffect_ReplaceHand") {
                    Value items;
                    items.kind=Kind::array;
                    Value card=testCard();
                    if (card.instance || card.object>=0) { card.name.clear(); items.items.push_back(card); }
                    auto it=vm->natives.find("BCS_DrawCardEffectLibrary.QueueReplaceHandOnNextDraw");
                    if (it!=vm->natives.end()) {
                        Value wc, r;
                        std::vector<Value*> args{&wc,&items};
                        const std::string key=it->first;
                        Call call{*vm,nullptr,args,r,"QueueReplaceHandOnNextDraw",&key};
                        it->second(call);
                    }
                    if (vm->trace) vm->trace("pv_fx BCS_DrawCardEffect_ReplaceHand");
                } else {
                Instance* fx=spawnEffectInstance(clsVal,outerv);
                if (fx) {
                    const std::int64_t v=val.empty() ? 0 : std::atoi(val.c_str());
                    if (vm->isA(fx,"BCS_DrinkResultEffect_AddAlcohol")) set(fx,"Value",makeInt(val.empty() ? 3 : v));
                    else if (vm->isA(fx,"BCS_DrinkResultEffect_GiveDeltaAlcohol")) { set(fx,"DeltaAlcohol",makeInt(v)); set(fx,"bDoOnce",makeBool(true)); }
                    else if (vm->isA(fx,"BCS_DrinkResultEffect_InvertAlcohol")) set(fx,"DrinkerStatus",makeObject(status));
                    else if (vm->isA(fx,"BCS_DrinkResultEffect_OverkillOnly")) fx->values["@status"]=makeObject(status);
                    else if (vm->isA(fx,"BCS_DrinkResultEffect")) set(fx,"Multiplier",makeFloat(val.empty() ? 2.0 : std::atof(val.c_str())));
                    if (vm->isA(fx,"BCS_DrawCardEffect_Random")) {
                        Value arr; arr.kind=Kind::array; arr.name="AdditionalSkillItemDataAssets";
                        Value card=testCard();
                        if (card.instance || card.object>=0) { card.name.clear(); arr.items.push_back(card); }
                        fx->values["AdditionalSkillItemDataAssets"]=std::move(arr);
                        if (Value* de=vm->get(status,"DrawCardEffects")) {
                            if (de->kind!=Kind::array) { de->kind=Kind::array; de->name="DrawCardEffects"; }
                            Value ev=makeObject(fx); ev.name.clear(); de->items.push_back(ev);
                        }
                    } else if (effArr) { Value ev=makeObject(fx); ev.name.clear(); effArr->items.push_back(ev); }
                    if (vm->trace) vm->trace("pv_fx "+full+(val.empty() ? std::string() : " value "+val));
                }
                }
            }
        }
    }

    // 144DA9230: effects owned by an auto-remove skill item that is no longer in the player's
    // hand are removed before use (on the status array when applying, on the copy in a preview).
    if (apply && effArr && isPlayerStatus()) {
        auto& items=effArr->items;
        items.erase(std::remove_if(items.begin(),items.end(),[&](const Value& v) {
            Instance* e=vm->instance(v);
            return !e || autoRemoveMissing(e);
        }),items.end());
    }
    std::vector<Instance*> fx;
    if (effArr) for (auto& v:effArr->items) if (Instance* e=vm->instance(v)) fx.push_back(e);
    if (!apply && isPlayerStatus())
        fx.erase(std::remove_if(fx.begin(),fx.end(),[&](Instance* e) { return autoRemoveMissing(e); }),fx.end());

    // Per-drink clamped Alcohol x Multiplier (FinalAlcohol) and the drinks of this Drink.
    std::vector<Instance*> rows;
    std::vector<std::int64_t> raw;
    for (std::size_t k=0;k<drinks.items.size();++k) {
        Instance* d=vm->instance(drinks.items[k]);
        if (!d) continue;
        double mult=1.0;
        if (mults && k<mults->items.size()) {
            const Value& m=mults->items[k];
            if (const Value* f=m.field("Multiplier")) mult=number(*f);
            else mult=number(m);
        }
        const std::int64_t v=clamp99(std::int64_t(std::trunc(double(integer(*vm->get(d,"Alcohol")))*mult)));
        if (apply) set(d,"FinalAlcohol",makeInt(v));
        rows.push_back(d);
        raw.push_back(v);
    }

    // AddAlcohol effects apply to each drink (144DA9CA0): sequentially, or with
    // bIgnorePerGlassAlcoholEffects as the max of the results of the individual effects.
    std::vector<Instance*> addFx;
    for (Instance* e:fx) if (vm->isA(e,"BCS_DrinkResultEffect_AddAlcohol")) addFx.push_back(e);
    std::int64_t total=0;
    for (std::size_t k=0;k<rows.size();++k) {
        std::int64_t cur=raw[k];
        if (!addFx.empty()) {
            const bool ignore=truth(*vm->get(rows[k],"bIgnorePerGlassAlcoholEffects"));
            if (ignore) {
                std::int64_t best=cur;
                for (Instance* e:addFx) {
                    const std::int64_t v=clamp99(best);
                    const std::int64_t r=applyDrinkEffect(e,v);
                    if (r>v) best=r;
                }
                cur=clamp99(best);
            } else {
                for (Instance* e:addFx) cur=applyDrinkEffect(e,clamp99(cur));
                if (cur<0) cur=0;
                cur=clamp99(cur);
            }
        }
        if (apply) set(rows[k],"ResultAlcohol",makeInt(cur));
        total+=cur;
    }

    // All other effects apply to the total in order, the OverkillOnly marker last (144DD6D90).
    const std::vector<Instance*> ordered=moveOverkillLast(*vm, fx);
    for (Instance* e:ordered) {
        if (vm->isA(e,"BCS_DrinkResultEffect_AddAlcohol")) continue;
        total=applyDrinkEffect(e,total);
    }

    if (apply) {
        // PostApply of every effect, then remove bDoOnce and expired auto-remove effects.
        if (effArr) {
            std::vector<Instance*> all;
            for (auto& v:effArr->items) if (Instance* e=vm->instance(v)) all.push_back(e);
            for (Instance* e:all) postDrinkEffect(e);
            auto& items=effArr->items;
            items.erase(std::remove_if(items.begin(),items.end(),[&](const Value& v) {
                Instance* e=vm->instance(v);
                if (!e) return true;
                if (truth(*vm->get(e,"bDoOnce"))) {
                    if (vm->trace) vm->trace("drink effect removed (bDoOnce) "+e->cls);
                    return true;
                }
                Instance* owner=vm->instance(*vm->get(e,"OwnerSkillItem"));
                if (owner && truth(*vm->get(owner,"bAutoRemove")) && integer(*vm->get(owner,"AutoRemoveRemainTurn"))<=0) {
                    if (vm->trace) vm->trace("drink effect removed (auto-remove) "+e->cls);
                    return true;
                }
                return false;
            }),items.end());
        }
        // DrinkHistory for GetLastDrinkAlcoholSum: raw Alcohol of the drinks of the current turn.
        Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
        if (sub) {
            std::int64_t rawSum=0;
            for (auto& v:drinks.items) if (Instance* d=vm->instance(v)) rawSum+=integer(*vm->get(d,"Alcohol"));
            status->values["@drinkHistoryTurn"]=makeInt(integer(*vm->get(sub,"CurrentTurn")));
            status->values["@drinkHistorySum"]=makeInt(rawSum);
        }
    }
    return total;
}
}

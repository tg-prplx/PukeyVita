// Which drinks come in the deck of a round (R083). Behaviour of the x64 code: SetupDrinkDeck
// 0x144DF7780, the drinks that can come and their chances 0x144DEE180, one draw 0x144DEF8D0, what
// the drawn drink turns into 0x144DEB6C0, drinks as strong as Fam 0x144DEB320.
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>

namespace pv::game {
using namespace pv::vm;
using pv::io::Kind;
using pv::io::Value;
namespace {
constexpr std::int64_t kStrong=4;                       // Alcohol of a strong drink
std::int64_t num(const Value* v,std::int64_t otherwise=0) { return v && v->kind!=Kind::unknown ? integer(*v) : otherwise; }
// The game takes any rate that is not a number or below 0 for the other value.
double rate(const Value* v,double otherwise) {
    const double x=v && v->kind!=Kind::unknown ? number(*v) : otherwise;
    return std::isfinite(x) && x>=0 ? x : otherwise;
}
}
bool MainGame::DrinkDraw::allows(std::int64_t alcohol) const { return allowed.empty() || std::find(allowed.begin(),allowed.end(),alcohol)!=allowed.end(); }
// The options of the round, the DrinkDrawModifier of a skill of Fam, and the rules by which a drink
// turns into another: those of the modifier come first.
MainGame::DrinkDraw MainGame::drinkDraw() {
    DrinkDraw d;
    Instance* s=vm->wrap(std::string("BCS_MainGameSubsystem"));
    d.rule=mainRule();
    if (const Value* options=vm->get(s,"@options")) for (auto& o:options->items)
        if (Instance* drink=vm->instance(o); drink && famSkillDrinkDrawable(drink)) d.options.push_back(drink);
    if (const Value* m=vm->get(s,"DrinkDrawModifier"); m && m->kind==Kind::structure) {
        d.specialRate=rate(m->field("SpecialDrinkRateMultiplier"),1);
        d.noCommonMinimum=m->field("bIgnoreBaseDrinkMinRate") && truth(*m->field("bIgnoreBaseDrinkMinRate"));
        if (const Value* a=m->field("AllowedAlcohols")) for (auto& v:a->items) d.allowed.push_back(integer(v));
        if (const Value* a=m->field("TemporarilyDrawableDrinks")) for (auto& v:a->items)
            if (Instance* drink=vm->instance(v); drink && famSkillDrinkDrawable(drink)) d.extra.push_back(drink);
        if (const Value* a=m->field("AdditionalTransformRules")) d.turns=a->items;
    }
    if (const Value* a=vm->get(d.rule,"DrinkTransformRules")) d.turns.insert(d.turns.end(),a->items.begin(),a->items.end());
    return d;
}
MainGame::DrinkPool MainGame::drinkPool(const DrinkDraw& d,bool strong) {
    DrinkPool pool;
    auto fits=[&](Instance* drink) {
        const std::int64_t alcohol=num(vm->get(drink,"Alcohol"));
        return d.allowed.empty() ? (alcohol>=kStrong)==strong : d.allows(alcohol);
    };
    auto id=[this](Instance* drink) { return num(vm->get(drink,"DrinkID")); };
    auto has=[&](const std::vector<Instance*>& list,Instance* drink) { return std::any_of(list.begin(),list.end(),[&](Instance* o) { return id(o)==id(drink); }); };
    for (Instance* drink:d.options) {
        if (!fits(drink) || truth(*vm->get(drink,"bDrawOnlyByTransform"))) continue;
        if (!truth(*vm->get(drink,"bIsSpecial"))) pool.common.push_back(drink);
        else if (!has(pool.special,drink)) pool.special.push_back(drink);
    }
    for (Instance* drink:d.extra) {
        if (!fits(drink)) continue;
        for (Instance* o:d.options) if (id(o)==id(drink)) { drink=o; break; }
        if (!has(pool.common,drink) && !has(pool.special,drink)) (truth(*vm->get(drink,"bIsSpecial")) ? pool.special : pool.common).push_back(drink);
    }
    // 100 less SpecialDrinkRatePerKind for each special drink, not below BaseDrinkMinRate; then all
    // the weights are brought to 100 together.
    double common=0;
    if (!pool.common.empty()) {
        const double least=d.noCommonMinimum ? 0 : double(num(vm->get(d.rule,"BaseDrinkMinRate"),60));
        common=std::max(0.0,std::max(std::min(100.0,100.0-double(pool.special.size())*double(num(vm->get(d.rule,"SpecialDrinkRatePerKind"),10))),least));
    }
    const double hard=hardModifier("SpecialDrinkRateMultiplier");
    const Value* totals=vm->get(vm->wrap(std::string("BCS_SoulSubsystem")),"ActiveRoundTotals");
    const Value* souls=totals ? totals->field("SpecialDrinkRateMultipliers") : nullptr;
    double all=common;
    for (Instance* drink:pool.special) {
        double soul=1;
        if (souls) for (auto& e:souls->items) if (e.items.size()==2 && integer(e.items[0])==id(drink)) soul=rate(&e.items[1],1);
        const bool isStrong=num(vm->get(drink,"Alcohol"))>=kStrong;
        const double weight=double(num(vm->get(d.rule,isStrong ? "StrongSpecialDrinkWeight" : "WeakSpecialDrinkWeight"),50))*d.specialRate*soul*hard;
        pool.weight.push_back(std::isfinite(weight) && weight>=0 ? weight : 0);
        all+=pool.weight.back();
    }
    pool.commonShare=all>0 ? 100*common/all : 0;
    return pool;
}
Instance* MainGame::drawDrink(const DrinkDraw& d,bool strong) {
    const DrinkPool pool=drinkPool(d,strong);
    auto roll=[this](double to) { return to*(random(32768)/32767.0); };
    auto any=[this](const std::vector<Instance*>& list) { return list[random(std::uint32_t(list.size()))]; };
    Instance* drink=nullptr;
    if (pool.common.empty() && pool.special.empty()) return nullptr;
    if (pool.special.empty() || (!pool.common.empty() && roll(100)<pool.commonShare)) drink=any(pool.common);
    else {
        double total=0;
        for (double w:pool.weight) total+=w;
        if (total<=0) drink=any(pool.special);
        else {
            double at=roll(total);
            for (std::size_t i=0;i<pool.special.size();++i) {
                if (pool.weight[i]<=0) continue;
                drink=pool.special[i];
                if (at<pool.weight[i]) break;
                at-=pool.weight[i];
            }
        }
    }
    // The first rule that matches the drink and wins its Rate %.
    const std::int64_t id=num(vm->get(drink,"DrinkID"));
    for (const Value& turn:d.turns) {
        Instance* to=turn.field("TargetDrink") ? vm->instance(*turn.field("TargetDrink")) : nullptr;
        if (!to || num(vm->get(to,"DrinkID"))==id || !famSkillDrinkDrawable(to) || famSkillDrinkBanned(num(vm->get(to,"DrinkID")))) continue;
        if (!d.allowed.empty()) {
            std::int64_t alcohol=num(vm->get(to,"Alcohol"));
            for (std::int64_t n=std::min<std::int64_t>(16,famSkillBlessCount(num(vm->get(to,"DrinkID"))))-num(vm->get(to,"AppliedBlessingCount"));n>0;--n) alcohol*=2;
            if (!d.allows(alcohol)) continue;
        }
        const std::int64_t source=num(turn.field("SourceType"));
        if (source==0) {
            Instance* from=turn.field("SourceDrink") ? vm->instance(*turn.field("SourceDrink")) : nullptr;
            if (!from || num(vm->get(from,"DrinkID"))!=id) continue;
        } else if (source==1) {
            const bool isStrong=d.allowed.empty() ? strong : num(vm->get(drink,"Alcohol"))>=kStrong;
            if ((num(turn.field("SourceAlcoholType"))!=0)!=isStrong) continue;
        } else if (source!=2) continue;
        auto same=[&](Instance* o) { return num(vm->get(o,"DrinkID"))==num(vm->get(to,"DrinkID")); };
        if (auto open=std::find_if(d.options.begin(),d.options.end(),same); open!=d.options.end()) to=*open;
        else if ((!turn.field("bRequireTargetUnlocked") || truth(*turn.field("bRequireTargetUnlocked"))) && std::none_of(d.extra.begin(),d.extra.end(),same)) continue;
        if (std::int64_t(random(100))<num(turn.field("Rate"),20)) return to;
    }
    return drink;
}
// The drinks of a new deck: a pattern of DrinkDeckPatterns by Weight, or three of any kind.
std::vector<Instance*> MainGame::drawDeck() {
    const DrinkDraw d=drinkDraw();
    std::vector<Instance*> out;
    if (d.options.empty()) return out;
    std::int64_t total=0, strong=0, weak=0;
    std::vector<const Value*> patterns;
    if (const Value* list=vm->get(d.rule,"DrinkDeckPatterns")) for (auto& p:list->items)
        if (num(p.field("StrongDrinkCount"))+num(p.field("WeakDrinkCount"))>0 && num(p.field("Weight"))>0) { patterns.push_back(&p); total+=num(p.field("Weight")); }
    if (patterns.empty()) for (int k=0;k<3;++k) ++(random(2) ? weak : strong);
    else {
        std::int64_t at=random(std::uint32_t(total));
        const Value* chosen=patterns.back();
        for (const Value* p:patterns) { if (at<num(p->field("Weight"))) { chosen=p; break; } at-=num(p->field("Weight")); }
        strong=num(chosen->field("StrongDrinkCount"));
        weak=num(chosen->field("WeakDrinkCount"));
    }
    if (vm->trace) for (bool kind:{true,false}) {
        const DrinkPool pool=drinkPool(d,kind);
        double all=0;
        for (double w:pool.weight) all+=w;
        std::string line=std::string("drink pool ")+(kind ? "strong" : "weak")+": common "+std::to_string(pool.common.size())+" "+std::to_string(int(pool.commonShare))+"%";
        for (std::size_t i=0;i<pool.special.size();++i) line+=", "+std::to_string(num(vm->get(pool.special[i],"DrinkID")))+" "+std::to_string(int(all>0 ? (100-pool.commonShare)*pool.weight[i]/all : 0))+"%";
        vm->trace(line);
    }
    for (std::int64_t k=0;k<strong+weak;++k) if (Instance* drink=drawDrink(d,k<strong)) out.push_back(drink);
    return out;
}
// bAlcoholFollowsBartender: as strong as Fam is drunk, or as she was when her skill halved it.
void MainGame::followBartender(Instance* drink) {
    if (!drink || !truth(*vm->get(drink,"bAlcoholFollowsBartender"))) return;
    Instance* s=vm->wrap(std::string("BCS_MainGameSubsystem"));
    Instance* status=drinkerStatus("Bartender");
    if (!status) return;
    std::int64_t alcohol=vm->instance(*vm->get(s,"@famHalveSource")) ? num(vm->get(s,"@famHalveValue")) : num(vm->get(status,"AlcoholCurrent"));
    alcohol<<=std::max<std::int64_t>(0,std::min<std::int64_t>(16,num(vm->get(drink,"AppliedBlessingCount"))));
    Value v=makeInt(std::max<std::int64_t>(-99,std::min<std::int64_t>(99,alcohol)));
    v.name="Alcohol";
    drink->values["Alcohol"]=std::move(v);
}
}
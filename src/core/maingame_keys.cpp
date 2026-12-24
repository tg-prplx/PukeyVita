// Key items of the search mode (R035): grant, hold and the key item displays, reproduced from the
// x64 code (build/code/r035_keys.md). The keys live in
// BCS_SoulSubsystem (OwnedKeyItemIDs +0xC8, EverAcquiredKeyItemIDs +0xD8, OnKeyItemsChanged +0x58);
// the search points 16/17/18 show a key and can be checked only while the key is owned
// (RefreshKeyItemDisplays). Save data, the returns on a win of game level 3, the item fade and the
// statistics/achievements are not reproduced.
#include "core/maingame.hpp"
#include <algorithm>
#include <cstdlib>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::io::Kind;
namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }
Value list(std::vector<Value> items) { Value v; v.kind=Kind::array; for (auto& e:items) e.name.clear(); v.items=std::move(items); return v; }
Value nameValue(const std::string& s) { Value v; v.kind=Kind::name; v.s=s; return v; }
const char* const keyDir="/Game/Bacchus/Gameplay/MainGame/KeyItem/";
const char* const keyAssets[]={"DA_KeyItem_Silver","DA_KeyItem_Gold","DA_KeyItem_GoddessFragment"};
const char* const ruleFor="/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule";
}

void MainGame::attachKeys() {
    Machine& m=*vm;
    // AActor::SetActorHiddenInGame (0x14240A440): kept as bHidden; the scene draws the level as
    // loaded and does not hide actors yet.
    m.natives["Actor.SetActorHiddenInGame"]=[this](Call& c) {
        if (!c.self) return;
        Value v=arg(c,0); v.name="bHidden"; c.self->values["bHidden"]=v;
        if (c.self->object>=0) { if (v.i) hiddenActors.insert(c.self->object); else hiddenActors.erase(c.self->object); }
        if (vm->trace) vm->trace("actor hidden "+c.self->cls+(c.self->object>=0 ? " "+vm->objects.all[std::size_t(c.self->object)].name : std::string())+" = "+(v.i ? "true" : "false"));
    };
    auto soul=[this] { return vm->wrap(std::string("BCS_SoulSubsystem")); };
    auto assets=[this] {
        std::vector<Instance*> out;
        for (const char* n:keyAssets) {
            const std::string pkg=std::string(keyDir)+n;
            if (!vm->require(pkg)) continue;
            if (Instance* a=vm->wrap(vm->objects.find(pkg,n))) out.push_back(a);
        }
        return out;
    };
    auto idOf=[this](Instance* a) { const Value* v=vm->get(a,"KeyItemID"); return v ? v->s : std::string(); };
    auto find=[assets,idOf](const std::string& id)->Instance* { for (Instance* a:assets()) if (idOf(a)==id) return a; return nullptr; };
    auto ids=[this,soul](const char* field) {
        std::vector<std::string> out;
        if (const Value* v=vm->get(soul(),field)) for (auto& e:v->items) out.push_back(e.s);
        return out;
    };
    auto store=[soul](const char* field,const std::vector<std::string>& v) {
        std::vector<Value> items;
        for (auto& s:v) items.push_back(nameValue(s));
        set(soul(),field,list(items));
    };
    auto has=[ids](const char* field,const std::string& id) { auto v=ids(field); return std::find(v.begin(),v.end(),id)!=v.end(); };
    auto changed=[this,soul] {
        const Value d=*vm->get(soul(),"OnKeyItemsChanged");
        vm->broadcast(d);
        refreshKeyItems();                       // HandleKeyItemsChanged
    };
    // IsAtLastGameLevel (0x144E0C5B0): GameLevelDatas of the rule > 1 and CurrentGameLevel equal.
    auto lastLevel=[this] {
        vm->require(ruleFor);
        Instance* rule=vm->wrap(vm->objects.find(ruleFor,"DA_MainGameRule"));
        const Value* levels=rule ? vm->get(rule,"GameLevelDatas") : nullptr;
        const std::int64_t n=levels ? std::int64_t(levels->items.size()) : 0;
        const Value* cur=vm->get(vm->wrap(std::string("BCS_PlayerProgressSubsystem")),"CurrentGameLevel");
        return n>1 && cur && cur->kind!=Kind::unknown && integer(*cur)==n;
    };
    // GrantKeyItem: refused on the last game level or for an unknown key; into Owned (once); the
    // first grant ever also unlocks UnlockDrinksOnFirstGrant; OnKeyItemsChanged when changed.
    auto grant=[this,find,has,ids,store,changed,lastLevel](const std::string& id) {
        Instance* a=find(id);
        if (!a || lastLevel()) return false;
        bool any=false;
        if (!has("OwnedKeyItemIDs",id)) { auto v=ids("OwnedKeyItemIDs"); v.push_back(id); store("OwnedKeyItemIDs",v); any=true; }
        if (!has("EverAcquiredKeyItemIDs",id)) {
            auto v=ids("EverAcquiredKeyItemIDs"); v.push_back(id); store("EverAcquiredKeyItemIDs",v); any=true;
            Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
            auto init=vm->natives.find("BCS_PlayerProgressSubsystem.GetUnlockedDrinks");
            if (init!=vm->natives.end()) {
                Value r;
                std::vector<Value*> none;
                const std::string key=init->first;
                Call c{*vm,p,none,r,"GetUnlockedDrinks",&key};
                init->second(c);
            }
            Value drinks=*vm->get(p,"UnlockedDrinks");
            if (const Value* add=vm->get(a,"UnlockDrinksOnFirstGrant")) for (auto& d:add->items) {
                Instance* di=vm->instance(d);
                bool known=false;
                for (auto& e:drinks.items) known|=vm->instance(e)==di;
                if (di && !known) { drinks.items.push_back(makeObject(di)); drinks.items.back().name.clear(); }
            }
            set(p,"UnlockedDrinks",drinks);
        }
        if (vm->trace) vm->trace("key item granted "+id);
        if (any) changed();
        return true;
    };
    auto remove=[this,ids,store,changed](const std::string& id) {
        auto v=ids("OwnedKeyItemIDs");
        const auto before=v.size();
        v.erase(std::remove(v.begin(),v.end(),id),v.end());
        if (v.size()==before) return false;
        store("OwnedKeyItemIDs",v);
        if (vm->trace) vm->trace("key item removed "+id);
        changed();
        return true;
    };
    m.natives["BCS_SoulSubsystem.GrantKeyItem"]=[grant](Call& c) { c.result=makeBool(grant(arg(c,0).s)); };
    m.natives["BCS_SoulSubsystem.RemoveKeyItem"]=[remove](Call& c) { c.result=makeBool(remove(arg(c,0).s)); };
    m.natives["BCS_SoulSubsystem.HasKeyItem"]=[has](Call& c) { c.result=makeBool(has("OwnedKeyItemIDs",arg(c,0).s)); };
    m.natives["BCS_SoulSubsystem.HasEverAcquiredKeyItem"]=[has](Call& c) { c.result=makeBool(has("EverAcquiredKeyItemIDs",arg(c,0).s)); };
    m.natives["BCS_SoulSubsystem.FindKeyItemByID"]=[find](Call& c) { Instance* a=find(arg(c,0).s); c.result=a ? makeObject(a) : Value{}; };
    m.natives["BCS_SoulSubsystem.GetAllKeyItems"]=[assets](Call& c) {
        std::vector<Value> out;
        for (Instance* a:assets()) out.push_back(makeObject(a));
        c.result=list(out);
    };
    m.natives["BCS_SoulSubsystem.GetOwnedKeyItems"]=[find,ids](Call& c) {
        std::vector<Value> out;
        for (auto& id:ids("OwnedKeyItemIDs")) if (Instance* a=find(id)) out.push_back(makeObject(a));
        c.result=list(out);
    };
    // ReturnKeyItemOnCurrentWin: simplified (the list of keys returned on this win of the game level
    // is not checked): granted when missing, noted in KeyItemsReturnedThisWin.
    m.natives["BCS_SoulSubsystem.ReturnKeyItemOnCurrentWin"]=[grant,has,ids,store](Call& c) {
        const std::string id=arg(c,0).s;
        if (!has("OwnedKeyItemIDs",id)) grant(id);
        auto v=ids("KeyItemsReturnedThisWin");
        v.push_back(id);
        store("KeyItemsReturnedThisWin",v);
        c.result=makeBool(true);
    };
    // NotifyFamDefeatedBySkillItem: keys whose GrantOnFamDefeatedBy names the skill item's SkillItemID
    // (the Goddess fragment for skill 9) are granted.
    m.natives["BCS_SoulSubsystem.NotifyFamDefeatedBySkillItem"]=[this,assets,idOf,grant](Call& c) {
        Instance* skill=vm->instance(arg(c,0));
        const Value* sid=skill ? vm->get(skill,"SkillItemID") : nullptr;
        bool any=false;
        for (Instance* a:assets()) {
            const Value* by=vm->get(a,"GrantOnFamDefeatedBy");
            if (!by || by->kind==Kind::unknown || !sid) continue;
            bool match=false;
            for (auto& e:by->items) { Instance* s=vm->instance(e); const Value* v=s ? vm->get(s,"SkillItemID") : &e; match|=v && integer(*v)==integer(*sid); }
            if (by->items.empty()) if (const Value* v=by->field("SkillItemID")) match=integer(*v)==integer(*sid);
            if (match) any|=grant(idOf(a));
        }
        c.result=makeBool(any);
    };
    // A new game (ResetRunState via ResetProgressForNewGame): the keys are cleared.
    auto reset=m.natives["BCS_PlayerProgressSubsystem.ResetProgressForNewGame"];
    m.natives["BCS_PlayerProgressSubsystem.ResetProgressForNewGame"]=[this,reset,soul](Call& c) {
        if (reset) reset(c);
        for (const char* f:{"OwnedKeyItemIDs","EverAcquiredKeyItemIDs","KeyItemsReturnedThisWin","KeyItemsSpitThisWin"}) soul()->values.erase(f);
        const Value d=*vm->get(soul(),"OnKeyItemsChanged");
        vm->broadcast(d);
    };
    // Commands: SetKeyItemDisplayHidden (bHidden default true; the fade is not reproduced, the
    // displays change at once), SetGoddessFragmentDisplayHidden (+0x228, read nowhere known),
    // RemoveKeyItem (KeyItemID).
    chobiCommands["BCS_ChobiCommand_SetKeyItemDisplayHidden"]=[this](int object) {
        const Value* h=vm->objects.property(object,"bHidden");
        searchSubsystem()->values["@keysHidden"]=makeBool(!h || h->kind==Kind::unknown || truth(*h));
        refreshKeyItems();
    };
    chobiCommands["BCS_ChobiCommand_SetGoddessFragmentDisplayHidden"]=[this](int object) {
        const Value* h=vm->objects.property(object,"Hidden");
        searchSubsystem()->values["@goddessHidden"]=makeBool(!h || h->kind==Kind::unknown || truth(*h));
    };
    chobiCommands["BCS_ChobiCommand_RemoveKeyItem"]=[this,remove](int object) {
        const Value* id=vm->objects.property(object,"KeyItemID");
        if (id && remove(id->s)) autosave();            // 0x144D7356E
    };
}

// RefreshKeyItemDisplays: for each key's DisplaySpotID whether the key is owned; the object of that
// point is shown and can be checked only when it is active in this search, the displays are not
// force-hidden, it is not the last game level and the key is owned.
void MainGame::refreshKeyItems() {
    Instance* s=searchSubsystem();
    // Diagnostics: PV_KEYS=KEY_SILVER,KEY_GOLD grants keys at the first refresh (for tests).
    if (!s->values.count("@debugKeys")) {
        s->values["@debugKeys"]=makeBool(true);
        if (const char* env=std::getenv("PV_KEYS")) {
            auto grant=vm->natives.find("BCS_SoulSubsystem.GrantKeyItem");
            std::string all=env;
            for (std::size_t at=0; at<=all.size();) {
                const std::size_t end=std::min(all.find(',',at),all.size());
                Value id;
                id.kind=Kind::name;
                id.s=all.substr(at,end-at);
                at=end+1;
                if (id.s.empty() || grant==vm->natives.end()) continue;
                Value r;
                std::vector<Value*> args{&id};
                const std::string key=grant->first;
                Call c{*vm,vm->wrap(std::string("BCS_SoulSubsystem")),args,r,"GrantKeyItem",&key};
                grant->second(c);
            }
        }
    }
    auto flag=[s](const char* k) { auto it=s->values.find(k); return it!=s->values.end() && truth(it->second); };
    const bool forceHidden=flag("@keysHidden");
    vm->require(ruleFor);
    Instance* rule=vm->wrap(vm->objects.find(ruleFor,"DA_MainGameRule"));
    const Value* levels=rule ? vm->get(rule,"GameLevelDatas") : nullptr;
    const Value* cur=vm->get(vm->wrap(std::string("BCS_PlayerProgressSubsystem")),"CurrentGameLevel");
    const bool last=levels && levels->items.size()>1 && cur && cur->kind!=Kind::unknown && integer(*cur)==std::int64_t(levels->items.size());
    const Value* keys=vm->get(vm->wrap(std::string("BCS_SoulSubsystem")),"OwnedKeyItemIDs");
    std::map<std::int64_t,bool> spots;
    for (const char* n:keyAssets) {
        const std::string pkg=std::string(keyDir)+n;
        if (!vm->require(pkg)) continue;
        Instance* a=vm->wrap(vm->objects.find(pkg,n));
        const Value* spot=a ? vm->get(a,"DisplaySpotID") : nullptr;
        const Value* id=a ? vm->get(a,"KeyItemID") : nullptr;
        if (!spot || spot->kind==Kind::unknown || integer(*spot)==0) continue;
        bool hasKey=false;
        if (keys && id) for (auto& e:keys->items) hasKey|=e.s==id->s;
        spots[integer(*spot)]|=hasKey;
    }
    for (Instance* a:actors) {
        if (a->destroyed || !vm->isA(a,"BCS_InteractObject")) continue;
        auto it=spots.find(integer(*vm->get(a,"InteractPointID")));
        if (it==spots.end()) continue;
        const bool hidden=forceHidden || last;
        const bool show=!hidden && it->second;
        a->values["bHidden"]=makeBool(!show);
        if (a->object>=0) { if (show) hiddenActors.erase(a->object); else hiddenActors.insert(a->object); }
        const bool active=a->values.count("@pointActive") && truth(a->values["@pointActive"]);
        a->values["@enabled"]=makeBool(show && active);
        if (vm->trace) vm->trace("key display point "+std::to_string(it->first)+(show ? " shown" : " hidden")+(show && active ? ", can be checked" : ""));
    }
}
}

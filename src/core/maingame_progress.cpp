// Progression beyond the first matches (R036): ending progress and presentation, the growth/ending
// screen, and the retry-from-search snapshot used by endings (END_060). Sources: BCS_PlayerProgress
// Subsystem.AchieveEnding / IsEndingAchieved / GetAchievedEndingCount / GetAchievedEndingIDs (x64
// 0x144E05210 / 0x144E0C4F0 / 0x144E0A0E0 / 0x144E0A110, build/code/agent_pg/dis_ending_progress.txt),
// BCS_ChobiCommand_{AchieveEnding,ShowEnding,HideEnding,ShowGrowthScreen,RetryFromSearchOnRetry}
// (scripts CS_Battle_GameOver, CS_EVENT_END07_01; build/code/r035_levelup.md 2.5), and the retry
// from search snapshot of BCS_PlayerProgressSubsystem.ResetProgressForNewGame (+0x1B6; r031_reset.md
// 2.1/2.6) with BCS_SearchModeSubsystem.ResumeFromSave (0x144E1E0B0; r033_search_x64.md 1.4).
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::io::Kind;
using pv::ui::Widget;
namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }
Value list(std::vector<Value> items) { Value v; v.kind=Kind::array; for (auto& e:items) e.name.clear(); v.items=std::move(items); return v; }
// polish: names of EBCS_SearchModeInteractPointID (schema.txt) for SearchState.RabbitSpotName and
// BCS_SearchSaved*Assignment.SpotName, as the original stores enum names.
Value nameOf(const std::string& s) { Value v; v.kind=Kind::name; v.s=s; return v; }
const char* spotName(int id) {
    static const char* const names[]={"None","BarEntrance","BackRoomDoor","Gramophone","GramophoneBox","BookPile",
        "WallMirror","PaintingRight","PaintingLeft","Armor","CounterShelf","FamWallet","ToiletMirror","Stool",
        "DoorToToilet","DoorToBar","KeyItemSpot00","KeyItemSpot01","SpecialPoint00","ToiletPainting",
        "RabbitBarTable","RabbitBox","RabbitFamRoomSide","RabbitUnderFamTable","RabbitToilet","RabbitTreasureBox",
        "FamRoomDoorInside","FamRoomDocuments","RabbitFamRoomChair","FamRoomMemo","RabbitArmorStool",
        "BarPainting","FamRoomPainting","ToiletPaintingDoorSide"};
    return id>=0 && id<int(sizeof(names)/sizeof(names[0])) ? names[id] : "None";
}
void invoke(Machine& m,Instance* self,const std::string& key,std::vector<Value> values) {
    auto it=m.natives.find(key);
    if (it==m.natives.end()) return;
    std::vector<Value*> refs;
    for (auto& v:values) refs.push_back(&v);
    Value result;
    const std::string name=key.substr(key.find('.')+1);
    Call c{m,self,refs,result,name,&key};
    it->second(c);
}
}

void MainGame::attachProgress() {
    Machine& m=*vm;
    auto progress=[this] { return vm->wrap(std::string("BCS_PlayerProgressSubsystem")); };
    auto flag=[this](Instance* p,const char* n) { auto it=p->values.find(n); return it!=p->values.end() && truth(it->second); };
    auto ensureArray=[this](Instance* p,const char* name)->Value& {
        auto it=p->values.find(name);
        if (it==p->values.end() || it->second.kind!=Kind::array) {
            Value v=list({});
            v.name=name;
            if (it==p->values.end()) return p->values[name]=std::move(v);
            it->second=std::move(v);
            return it->second;
        }
        return it->second;
    };
    auto arrayOf=[this](Instance* p,const char* name)->const Value* {
        if (!p) return nullptr;
        auto it=p->values.find(name);
        return it!=p->values.end() && it->second.kind==Kind::array ? &it->second : nullptr;
    };
    auto arrayHas=[](const Value& arr,std::int64_t id) {
        if (id<=0) return false;
        for (auto& v:arr.items) if (integer(v)==id) return true;
        return false;
    };
    auto addEnding=[this,progress,ensureArray](std::int64_t id) {
        if (id<=0) return;
        Instance* p=progress();
        Value& achieved=ensureArray(p,"AchievedEndingIDs");
        Value& reached=ensureArray(p,"EndingIDsReachedThisRun");
        auto add=[id](Value& arr) {
            for (auto& v:arr.items) if (integer(v)==id) return;
            Value x=makeInt(id);
            x.name.clear();
            arr.items.push_back(std::move(x));
        };
        add(achieved);
        add(reached);
        if (vm->trace) vm->trace("ending achieved "+std::to_string(id));
        auto it=p->values.find("OnEndingAchieved");
        if (it!=p->values.end()) { Value a=makeInt(id); vm->broadcast(it->second,{&a}); }
    };

    // ---- Ending progress (BCS_PlayerProgressSubsystem) -----------------------------------------
    // AchieveEnding (0x144E05210): EndingID <= 0 is ignored; the id is appended once to
    // SaveData.AchievedEndingIDs (+0x158) and EndingIDsReachedThisRun (+0x168); OnEndingAchieved
    // is broadcast with the id.
    m.natives["BCS_PlayerProgressSubsystem.AchieveEnding"]=[addEnding](Call& call) {
        addEnding(integer(arg(call,0)));
    };
    // IsEndingAchieved (0x144E0C4F0): the id is in AchievedEndingIDs (false for 0).
    m.natives["BCS_PlayerProgressSubsystem.IsEndingAchieved"]=[this,progress,arrayOf,arrayHas](Call& call) {
        const Value* arr=arrayOf(progress(),"AchievedEndingIDs");
        call.result=makeBool(arr && arrayHas(*arr,integer(arg(call,0))));
    };
    // GetAchievedEndingCount (0x144E0A0E0): number of entries of AchievedEndingIDs.
    m.natives["BCS_PlayerProgressSubsystem.GetAchievedEndingCount"]=[this,progress,arrayOf](Call& call) {
        const Value* arr=arrayOf(progress(),"AchievedEndingIDs");
        call.result=makeInt(arr ? std::int64_t(arr->items.size()) : 0);
    };
    // GetAchievedEndingIDs (0x144E0A110): a copy of AchievedEndingIDs.
    m.natives["BCS_PlayerProgressSubsystem.GetAchievedEndingIDs"]=[this,progress,arrayOf](Call& call) {
        const Value* arr=arrayOf(progress(),"AchievedEndingIDs");
        call.result=arr ? *arr : list({});
        call.result.name.clear();
    };
    chobiConditions["BCS_ChobiCondition_EndingAchieved"]=[this,progress,arrayOf,arrayHas](int object) {
        const Value* id=vm->objects.property(object,"EndingID");
        const std::int64_t ending=id ? integer(*id) : 0;
        const Value* arr=arrayOf(progress(),"AchievedEndingIDs");
        return arr && arrayHas(*arr,ending);
    };
    chobiConditions["BCS_ChobiCondition_EndingReachedThisRun"]=[this,progress,arrayOf,arrayHas](int object) {
        const Value* id=vm->objects.property(object,"EndingID");
        const std::int64_t ending=id ? integer(*id) : 0;
        const Value* arr=arrayOf(progress(),"EndingIDsReachedThisRun");
        return arr && arrayHas(*arr,ending);
    };

    // ---- Game level progression (R036) ----------------------------------------------------------
    // TryAdvanceGameLevelOnRoundStart (x64 0x144E35B90), CanAdvanceGameLevel (0x144E2E890),
    // SetCurrentGameLevel (0x144E129B0), GetCurrentGameLevel (0x144CF81C0), GetMaxGameLevel
    // (0x144E0B6B0), WasLevelAdvancedOnThisStart (0x144D2AFC0), GetPreviousFamAlcoholMaxBefore-
    // LevelAdvance (0x144D20990); StartGamePhase calls TryAdvance at 0x144DF8498 and stores
    // bLevelAdvancedOnThisStart (+0x45A) / previous Fam AlcoholMax (+0x45C).
    auto gameLevels=[this]()->const Value* {
        const char* pkg="/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule";
        vm->require(pkg);
        Instance* rule=vm->wrap(vm->objects.find(pkg,"DA_MainGameRule"));
        return rule ? vm->get(rule,"GameLevelDatas") : nullptr;
    };
    auto maxGameLevel=[gameLevels]() -> std::int64_t {
        const Value* levels=gameLevels();
        return std::max<std::int64_t>(1,levels ? std::int64_t(levels->items.size()) : 1);
    };
    auto gameLevelAt=[this,gameLevels](std::int64_t level)->Instance* {
        const Value* levels=gameLevels();
        if (!levels || levels->items.empty()) return nullptr;
        const std::int64_t idx=std::max<std::int64_t>(0,std::min<std::int64_t>(level-1,std::int64_t(levels->items.size())-1));
        return vm->instance(levels->items[std::size_t(idx)]);
    };
    auto currentGameLevel=[progress]() -> std::int64_t {
        Instance* p=progress();
        if (!p) return 1;
        auto it=p->values.find("CurrentGameLevel");
        if (it==p->values.end() || it->second.kind==Kind::unknown) return 1;
        return std::max<std::int64_t>(1,integer(it->second));
    };
    auto keyIdOf=[this](const Value& v)->std::string {
        Instance* asset=vm->instance(v);
        if (!asset) return {};
        const Value* id=vm->get(asset,"KeyItemID");
        return id ? id->s : std::string();
    };
    auto ownedKey=[this](const std::string& id)->bool {
        if (id.empty()) return false;
        Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"));
        const Value* arr=soul ? vm->get(soul,"OwnedKeyItemIDs") : nullptr;
        if (arr && arr->kind==Kind::array) for (auto& e:arr->items) if (e.s==id) return true;
        return false;
    };
    auto canAdvance=[this,progress,gameLevelAt,currentGameLevel,keyIdOf,ownedKey](std::int64_t addWin)->bool {
        Instance* p=progress();
        if (!p) return false;
        Instance* level=gameLevelAt(currentGameLevel());
        if (!level) return false;
        const Value* cond=vm->get(level,"AdvanceCondition");
        if (!cond || cond->kind!=Kind::structure) return false;
        const Value* enabled=cond->field("bEnabled");
        if (!enabled || enabled->kind==Kind::unknown || !truth(*enabled)) return false;
        const Value* approvalReq=cond->field("bRequireScriptApproval");
        const bool needApproval=approvalReq && approvalReq->kind!=Kind::unknown && truth(*approvalReq);
        Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"));
        if (needApproval) {
            if (!soul || !truth(*vm->get(soul,"@approval"))) return false;
        } else {
            const Value* reqWins=cond->field("RequiredLevelWinCount");
            const std::int64_t need=reqWins && reqWins->kind!=Kind::unknown ? integer(*reqWins) : 0;
            std::int64_t wins=0;
            if (const Value* w=vm->get(p,"CurrentLevelWinCount")) if (w->kind!=Kind::unknown) wins=integer(*w);
            if (wins+addWin < need) return false;
        }
        if (const Value* req=cond->field("RequiredKeyItems")) {
            for (auto& k:req->items) {
                const std::string id=keyIdOf(k);
                if (!id.empty() && !ownedKey(id)) return false;
            }
        }
        return true;
    };
    auto setGameLevel=[this,progress,currentGameLevel,maxGameLevel](std::int64_t requested)->bool {
        Instance* p=progress();
        if (!p) return false;
        const std::int64_t before=currentGameLevel();
        const std::int64_t target=std::max<std::int64_t>(1,std::min<std::int64_t>(maxGameLevel(),requested));
        if (before==target) return false;
        set(p,"CurrentGameLevel",makeInt(target));
        set(p,"CurrentLevelWinCount",makeInt(0));
        Value a=makeInt(before), b=makeInt(target);
        auto it=p->values.find("OnGameLevelChanged");
        if (it!=p->values.end() && it->second.kind!=Kind::unknown) vm->broadcast(it->second,{&a,&b});
        if (vm->trace) vm->trace("game level "+std::to_string(before)+" -> "+std::to_string(target));
        return true;
    };
    auto tryAdvance=[this,progress,currentGameLevel,maxGameLevel,canAdvance,setGameLevel,gameLevelAt,keyIdOf](bool force)->bool {
        Instance* p=progress();
        if (!p) return false;
        Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"));
        auto approval=[soul](bool on) { if (soul) set(soul,"@approval",makeBool(on)); };
        if (!force && soul && soul->values.count("@disableAutoAdvance") && truth(soul->values["@disableAutoAdvance"])) {
            approval(false);
            return false;
        }
        const std::int64_t oldLevel=currentGameLevel();
        if (oldLevel>=maxGameLevel() || !canAdvance(0)) {
            approval(false);
            return false;
        }
        setGameLevel(oldLevel+1);
        const std::int64_t newLevel=currentGameLevel();
        if (newLevel==oldLevel) { approval(false); return false; }
        Instance* level=gameLevelAt(newLevel);
        if (level) {
            const Value* lost=vm->get(level,"KeyItemsLostOnLevelStart");
            if (lost && lost->kind==Kind::array && !lost->items.empty() && soul) {
                std::vector<std::string> ids;
                for (auto& k:lost->items) { const std::string id=keyIdOf(k); if (!id.empty()) ids.push_back(id); }
                if (!ids.empty()) {
                    const Value* owned=vm->get(soul,"OwnedKeyItemIDs");
                    Value kept;
                    kept.kind=Kind::array;
                    kept.name="OwnedKeyItemIDs";
                    bool changed=false;
                    if (owned && owned->kind==Kind::array) for (auto& e:owned->items) {
                        bool drop=false;
                        for (auto& id:ids) drop|=e.s==id;
                        if (drop) changed=true;
                        else kept.items.push_back(e);
                    }
                    if (changed) {
                        set(soul,"OwnedKeyItemIDs",std::move(kept));
                        if (vm->trace) vm->trace("key items lost on level start");
                        const Value d=*vm->get(soul,"OnKeyItemsChanged");
                        vm->broadcast(d);
                        refreshKeyItems();
                    }
                }
            }
        }
        approval(false);
        if (vm->trace) vm->trace("game level advanced "+std::to_string(oldLevel)+" -> "+std::to_string(newLevel));
        return true;
    };
    progressAdvanceLevel=[tryAdvance] { return tryAdvance(false); };
    m.natives["BCS_PlayerProgressSubsystem.GetCurrentGameLevel"]=[currentGameLevel](Call& call) {
        call.result=makeInt(currentGameLevel());
    };
    m.natives["BCS_PlayerProgressSubsystem.GetMaxGameLevel"]=[maxGameLevel](Call& call) {
        call.result=makeInt(maxGameLevel());
    };
    m.natives["BCS_PlayerProgressSubsystem.GetCurrentGameLevelData"]=[gameLevelAt,currentGameLevel](Call& call) {
        Instance* level=gameLevelAt(currentGameLevel());
        call.result=level ? makeObject(level) : Value{};
    };
    m.natives["BCS_MainGameSubsystem.GetCurrentGameLevelData"]=[gameLevelAt,currentGameLevel](Call& call) {
        Instance* level=gameLevelAt(currentGameLevel());
        call.result=level ? makeObject(level) : Value{};
    };
    m.natives["BCS_PlayerProgressSubsystem.SetCurrentGameLevel"]=[setGameLevel](Call& call) {
        setGameLevel(integer(arg(call,0)));
    };
    m.natives["BCS_SoulSubsystem.TryAdvanceGameLevelOnRoundStart"]=[tryAdvance](Call& call) {
        call.result=makeBool(tryAdvance(false));
    };
    m.natives["BCS_SoulSubsystem.GetDisableAutoLevelAdvance"]=[this](Call& call) {
        Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"));
        const Value* v=soul ? vm->get(soul,"@disableAutoAdvance") : nullptr;
        call.result=makeBool(v && truth(*v));
    };
    m.natives["BCS_SoulSubsystem.SetDisableAutoLevelAdvance"]=[this](Call& call) {
        Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"));
        if (soul) set(soul,"@disableAutoAdvance",makeBool(truth(arg(call,0))));
    };
    m.natives["BCS_MainGameSubsystem.WasLevelAdvancedOnThisStart"]=[this](Call& call) {
        Instance* s=vm->wrap(std::string("BCS_MainGameSubsystem"));
        const Value* v=s ? vm->get(s,"bLevelAdvancedOnThisStart") : nullptr;
        call.result=makeBool(v && v->kind!=Kind::unknown && truth(*v));
    };
    m.natives["BCS_MainGameSubsystem.GetPreviousFamAlcoholMaxBeforeLevelAdvance"]=[this](Call& call) {
        Instance* s=vm->wrap(std::string("BCS_MainGameSubsystem"));
        const Value* v=s ? vm->get(s,"@prevFamAlcoholMax") : nullptr;
        call.result=makeInt(v && v->kind!=Kind::unknown ? integer(*v) : -1);
    };
    auto compareOp=[](std::int64_t a,std::int64_t op,std::int64_t b)->bool {
        switch (op) {
        case 0: return a==b;
        case 1: return a!=b;
        case 2: return a<b;
        case 3: return a<=b;
        case 4: return a>b;
        case 5: return a>=b;
        default: return false;
        }
    };
    chobiConditions["BCS_ChobiCondition_GameLevel"]=[this,currentGameLevel,compareOp](int object) {
        const Value* value=vm->objects.property(object,"Value");
        const Value* op=vm->objects.property(object,"Op");
        const std::int64_t target=value && value->kind!=Kind::unknown ? integer(*value) : 0;
        const std::int64_t code=op && op->kind!=Kind::unknown ? integer(*op) : 0;
        return compareOp(currentGameLevel(),code,target);
    };
    chobiConditions["BCS_ChobiCondition_LevelAdvanced"]=[this](int) {
        Instance* s=vm->wrap(std::string("BCS_MainGameSubsystem"));
        const Value* v=s ? vm->get(s,"bLevelAdvancedOnThisStart") : nullptr;
        return v && v->kind!=Kind::unknown && truth(*v);
    };
    chobiConditions["BCS_ChobiCondition_AdvanceConditionMetOnWin"]=[canAdvance](int) { return canAdvance(1); };
    chobiConditions["BCS_ChobiCondition_HasKey"]=[this,ownedKey](int object) {
        const Value* id=vm->objects.property(object,"KeyItemID");
        return id && ownedKey(id->s);
    };
    chobiConditions["BCS_ChobiCondition_EverAcquiredKey"]=[this](int object) {
        const Value* id=vm->objects.property(object,"KeyItemID");
        if (!id || id->s.empty()) return false;
        Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"));
        const Value* arr=soul ? vm->get(soul,"EverAcquiredKeyItemIDs") : nullptr;
        if (arr && arr->kind==Kind::array) for (auto& e:arr->items) if (e.s==id->s) return true;
        return false;
    };
    auto soulSub=[this] { return vm->wrap(std::string("BCS_SoulSubsystem")); };
    auto addSoulName=[this,soulSub](const char* field,const std::string& id) {
        Instance* soul=soulSub();
        if (!soul || id.empty()) return;
        Value arr;
        arr.kind=Kind::array;
        arr.name=field;
        const Value* old=vm->get(soul,field);
        if (old && old->kind==Kind::array) arr.items=old->items;
        Value n;
        n.kind=Kind::name;
        n.s=id;
        arr.items.push_back(n);
        set(soul,field,std::move(arr));
    };
    auto usedSkill=[this](std::int64_t id)->bool {
        Instance* s=vm->wrap(std::string("BCS_MainGameSubsystem"));
        if (!s) return false;
        if (const Value* arr=vm->get(s,"@usedTrickSkillIDs"))
            if (arr->kind==Kind::array) for (auto& e:arr->items) if (integer(e)==id) return true;
        const Value* first=vm->get(s,"FirstUsedTrickSkillItemID");
        return first && first->kind!=Kind::unknown && integer(*first)==id;
    };
    auto keyGrantSkill=[this](Instance* asset)->std::int64_t {
        if (!asset) return 0;
        const Value* soft=vm->get(asset,"GrantOnFamDefeatedBy");
        if (!soft || (soft->object<0 && soft->s.empty())) return 0;
        Instance* skill=vm->instance(*soft);
        if (!skill) return 0;
        const Value* id=vm->get(skill,"SkillItemID");
        return id && id->kind!=Kind::unknown ? integer(*id) : 0;
    };
    auto eachKeyAsset=[this](const std::function<void(const char*,Instance*)>& fn) {
        for (const char* name:{"DA_KeyItem_Silver","DA_KeyItem_Gold","DA_KeyItem_GoddessFragment"}) {
            const std::string pkg=std::string("/Game/Bacchus/Gameplay/MainGame/KeyItem/")+name;
            if (!vm->require(pkg)) continue;
            if (Instance* asset=vm->wrap(vm->objects.find(pkg,name))) fn(name,asset);
        }
    };
    auto keySpitAvailable=[this,progress,soulSub,usedSkill,keyGrantSkill,eachKeyAsset,ownedKey]()->bool {
        if (Instance* soul=soulSub()) {
            if (const Value* arr=vm->get(soul,"KeyItemsSpitThisWin"))
                if (arr->kind==Kind::array && !arr->items.empty()) return true;
        }
        bool found=false;
        eachKeyAsset([&](const char*,Instance* asset) {
            if (found) return;
            const Value* id=vm->get(asset,"KeyItemID");
            if (!id || id->s.empty() || ownedKey(id->s)) return;
            const std::int64_t skill=keyGrantSkill(asset);
            if (skill>0 && usedSkill(skill)) found=true;
        });
        return found;
    };
    chobiConditions["BCS_ChobiCondition_KeyItemsReturnOnWin"]=[this,progress,gameLevelAt,currentGameLevel,keyIdOf,ownedKey,soulSub](int) {
        Instance* soul=soulSub();
        if (soul) if (const Value* arr=vm->get(soul,"KeyItemsReturnedThisWin"))
            if (arr->kind==Kind::array && !arr->items.empty()) return true;
        Instance* p=progress();
        Instance* level=gameLevelAt(currentGameLevel());
        if (!p || !level) return false;
        std::int64_t wins=0;
        if (const Value* w=vm->get(p,"CurrentLevelWinCount")) if (w->kind!=Kind::unknown) wins=integer(*w);
        ++wins;
        const Value* entries=vm->get(level,"KeyItemsReturnedOnWin");
        if (!entries || entries->kind!=Kind::array) return false;
        for (auto& entry:entries->items) {
            const Value* lwc=entry.field("LevelWinCount");
            if (!lwc || integer(*lwc)!=wins) continue;
            const Value* keys=entry.field("KeyItems");
            if (!keys || keys->kind!=Kind::array) continue;
            for (auto& k:keys->items) {
                const std::string id=keyIdOf(k);
                if (!id.empty() && !ownedKey(id)) return true;
            }
        }
        return false;
    };
    chobiConditions["BCS_ChobiCondition_KeyItemSpitOnWin"]=[keySpitAvailable](int) { return keySpitAvailable(); };
    chobiConditions["BCS_ChobiCondition_SoulEnduresRecall"]=[ownedKey](int) { return ownedKey("KEY_GODDESS_FRAGMENT"); };
    chobiCommands["BCS_ChobiCommand_ApproveLevelAdvance"]=[this](int) {
        Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"));
        if (soul) set(soul,"@approval",makeBool(true));
        if (vm->trace) vm->trace("level advance approved");
    };
    // WaitPickKeyItems (r035_keys.md 2.5, 7.3): the picked key is granted at once; a key whose
    // GrantOnFamDefeatedBy skill was used this round goes to KeyItemsSpitThisWin, otherwise to
    // KeyItemsReturnedThisWin (ReturnKeyItemOnCurrentWin). The 3D pick animation is not reproduced.
    chobiCommands["BCS_ChobiCommand_WaitPickKeyItems"]=[this,ownedKey,addSoulName,usedSkill,keyGrantSkill,eachKeyAsset,keyIdOf](int object) {
        const Value* items=vm->objects.property(object,"Items");
        if (!items || items->kind!=Kind::array) return;
        for (auto& entry:items->items) {
            const Value* id=entry.field("KeyItemID");
            if (!id || id->s.empty()) continue;
            const std::string keyId=id->s;
            bool spit=false;
            eachKeyAsset([&](const char*,Instance* asset) {
                const Value* aid=vm->get(asset,"KeyItemID");
                if (!aid || aid->s!=keyId) return;
                const std::int64_t skill=keyGrantSkill(asset);
                if (skill>0 && usedSkill(skill)) spit=true;
            });
            if (!ownedKey(keyId)) soulGrantKeyItem(keyId);
            addSoulName(spit ? "KeyItemsSpitThisWin" : "KeyItemsReturnedThisWin",keyId);
            if (vm->trace) vm->trace(std::string("key picked ")+keyId+(spit ? " (spit)" : " (return)"));
        }
    };

    // ---- PV_PG test driver: forced win (PV_PG_FORCE_WIN) ----------------------------------------
    // Diagnostic acceleration only (no effect without the env var): the Bartender always busts on
    // Drink and the player never busts, so long runs reach later levels deterministically.
    if (const char* env=std::getenv("PV_PG_FORCE_WIN"); env && env[0] && env[0]!='0') {
        auto previousDrink=m.natives["BCS_DrinkerStatusComponent.Drink"];
        const std::int64_t above=env[0]=='2' ? 15 : 0;            // 2: every win is an overkill
        m.natives["BCS_DrinkerStatusComponent.Drink"]=[this,previousDrink,above](Call& call) {
            Instance* s=call.self;
            if (!s) { if (previousDrink) previousDrink(call); return; }
            const bool bartender=s->outer && vm->isA(s->outer,"BCS_Drinker_Bartender");
            const bool player=s->outer && vm->isA(s->outer,"BCS_Drinker_Player");
            if (bartender) {
                const std::int64_t mx=integer(*vm->get(s,"AlcoholMax"));
                set(s,"AlcoholCurrent",makeInt(mx+1000));
                if (previousDrink) previousDrink(call);
                set(s,"AlcoholCurrent",makeInt(mx+above));   // pg: keep the reward/overkill close to normal
                set(s,"AlcoholCurrentPercent",makeFloat(mx>0 ? 1.0 : 0.0));
            } else if (player) {
                const std::int64_t oldMax=integer(*vm->get(s,"AlcoholMax"));
                set(s,"AlcoholCurrent",makeInt(0));
                set(s,"AlcoholMax",makeInt(9999));
                if (previousDrink) previousDrink(call);
                const std::int64_t now=integer(*vm->get(s,"AlcoholCurrent"));
                set(s,"AlcoholMax",makeInt(oldMax));
                const std::int64_t capped=std::min<std::int64_t>(now,std::max<std::int64_t>(0,oldMax-1));
                set(s,"AlcoholCurrent",makeInt(capped));
                set(s,"AlcoholCurrentPercent",makeFloat(oldMax>0 ? double(capped)/double(oldMax) : 0.0));
            } else if (previousDrink) previousDrink(call);
        };
    }
    // pg: PV_PG_GIVE_SKILL9=1 also raises the player's AlcoholCurrent to AlcoholMax-1 after each
    // round Reset until card 9 (RankRequiredAlcohol = max-4) is usable; the forced-win Drink
    // wrapper still keeps the player from busting.
    {
        auto previousReset=m.natives["BCS_MainGameSubsystem.Reset"];
        m.natives["BCS_MainGameSubsystem.Reset"]=[this,previousReset,usedSkill,ownedKey](Call& call) {
            if (previousReset) previousReset(call);
            const char* env=std::getenv("PV_PG_GIVE_SKILL9");
            if (!env || !env[0] || env[0]=='0') return;
            // Keep two Pukey Kiss cards in hand until the Goddess Fragment is obtained, so that
            // each round's down/accept picks the second card and actually uses skill 9.
            Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
            if (p && !ownedKey("KEY_GODDESS_FRAGMENT")) {
                Value& hand=p->values["CurrentSkillItems"];
                if (hand.kind!=Kind::array) { hand.kind=Kind::array; hand.name="CurrentSkillItems"; }
                const char* pkg="/Game/Bacchus/Gameplay/MainGame/SkillItem/DA_SkillItemV2_0009";
                if (hand.items.size()<2 && vm->require(pkg)) {
                    Instance* asset=vm->objects.find(pkg,"DA_SkillItemV2_0009")>=0
                        ? vm->wrap(vm->objects.find(pkg,"DA_SkillItemV2_0009")) : nullptr;
                    while (asset && hand.items.size()<2) {
                        Instance* card=make(asset->object,asset->classObject,asset->cls);
                        card->values=asset->values;
                        card->outer=p;
                        card->values["bCanSelect"]=makeBool(true);
                        card->values["bIsSealed"]=makeBool(false);
                        card->values["bRequiresUnopenedGlass"]=makeBool(false);
                        hand.items.push_back(makeObject(card));
                    }
                }
            }
            if (usedSkill(9)) return;
            Instance* s=vm->wrap(std::string("BCS_MainGameSubsystem"));
            Instance* player=s ? vm->instance(*vm->get(s,"Player")) : nullptr;
            Instance* status=player ? vm->instance(*vm->get(player,"DrinkerStatus")) : nullptr;
            if (!status) return;
            const Value* mx=vm->get(status,"AlcoholMax");
            const std::int64_t top=mx && mx->kind!=Kind::unknown ? integer(*mx) : 0;
            if (top<=0) return;
            Value a=makeInt(top-1), b=makeBool(false);
            invoke(*vm,status,"BCS_DrinkerStatusComponent.SetCurrentAlcohol",{a,b});
            if (vm->trace) vm->trace("pv_pg player alcohol set to "+std::to_string(top-1)+" for skill 9");
        };
    }
    // pg: PV_PG_GIVE_SKILL9=1 raises the player's AlcoholCurrent right before the card 9
    // playability check (RankRequiredAlcohol = max-4; the Start state resets it to 0 after Reset).
    {
        auto previousCanUse=m.natives["BCS_MainGameSubsystem.CanUseTrick"];
        m.natives["BCS_MainGameSubsystem.CanUseTrick"]=[this,previousCanUse,usedSkill](Call& call) {
            const char* env=std::getenv("PV_PG_GIVE_SKILL9");
            if (env && env[0] && env[0]!='0' && !usedSkill(9)) {
                Instance* card=vm->instance(arg(call,0));
                const Value* sid=card ? vm->get(card,"SkillItemID") : nullptr;
                if (sid && sid->kind!=Kind::unknown && integer(*sid)==9) {
                    Instance* s=vm->wrap(std::string("BCS_MainGameSubsystem"));
                    Instance* player=s ? vm->instance(*vm->get(s,"Player")) : nullptr;
                    Instance* status=player ? vm->instance(*vm->get(player,"DrinkerStatus")) : nullptr;
                    if (status) {
                        const Value* mx=vm->get(status,"AlcoholMax");
                        const std::int64_t top=mx && mx->kind!=Kind::unknown ? integer(*mx) : 0;
                        if (top>0) {
                            Value a=makeInt(top-1), b=makeBool(false);
                            invoke(*vm,status,"BCS_DrinkerStatusComponent.SetCurrentAlcohol",{a,b});
                        }
                    }
                }
            }
            if (previousCanUse) previousCanUse(call);
        };
    }

    // Retry-from-search snapshot (BCS_ChobiCommand_RetryFromSearchOnRetry, x64 0x144D73C10):
    // the current search becomes RetryFromSearchSnapshot (+0x1C8) and +0x1B6 is set when its
    // SearchState.bInProgress is true. Here the snapshot is a set of progress values; the
    // progress itself is not changed until ResetProgressForNewGame takes the retry branch.
    chobiConditions["BCS_ChobiCondition_CanResumeSearch"]=[this,progress,flag](int) {
        Instance* p=progress();
        return flag(p,"@retryFromSearch") && flag(p,"@retrySnapshotValid");
    };

    // Coin-flip trick support (r029_ga_effects.md 1.6): the duplicated drink gets the next ID
    // (BCS_MainGameSubsystem.MakeDuplicatedDrinkDataAsset, x64 0x144DF2B50: clone, ID = counter++);
    // the asset preload/release are no-ops here.
    m.natives["BCS_MainGameSubsystem.MakeDuplicatedDrinkDataAsset"]=[this](Call& call) {
        Instance* src=vm->instance(arg(call,0));
        if (!src) return;
        Instance* copy=make(src->object,src->classObject,src->cls);
        copy->values=src->values;
        copy->outer=vm->wrap(std::string("BCS_MainGameSubsystem"));
        set(copy,"ID",makeInt(drinkId++));
        call.result=makeObject(copy);
    };
    for (const char* n:{"BCS_CoinFlipAssetLibrary.PreloadCoinFlipAssets","BCS_CoinFlipAssetLibrary.ReleaseCoinFlipAssets"})
        m.natives[n]=[](Call&) {};
    // Flipbook of an EBCS_CoinFlipAnimation and the texture of the result (BCS_CoinFlipAssetSettings
    // of DefaultGame.ini, 0x144DE1F60): the coin that a life of the player buys after a lost round.
    auto coinAsset=[this](const std::string& path) -> Instance* {
        if (path.empty()) return nullptr;
        Value ref;
        ref.s=path;
        const std::string pkg=path.substr(0,path.find('.'));
        if (!vm->require(pkg)) return nullptr;
        const int k=vm->resolve(ref);
        return k>=0 ? vm->wrap(k) : nullptr;
    };
    m.natives["BCS_CoinFlipAssetLibrary.GetCoinFlipFlipbook"]=[this,coinAsset](Call& call) {
        static const char* const names[5]={"Default","Level100","Level50","Level25","LevelOther"};
        const Value& which=arg(call,2);
        std::string name=which.s.substr(which.s.rfind(':')==std::string::npos ? 0 : which.s.rfind(':')+1);
        if (name.empty()) name=names[std::size_t(std::max<std::int64_t>(0,std::min<std::int64_t>(4,integer(which))))];
        const std::string& all=coinFlip["Flipbooks"];
        std::string path;
        const std::size_t at=all.find("("+name+",\"");
        if (at!=std::string::npos) { const std::size_t from=at+name.size()+3; path=all.substr(from,all.find('"',from)-from); }
        Instance* book=coinAsset(path);
        if (book) {
            const Value* rate=vm->get(book,"FramesPerSecond");
            if (!rate || rate->kind==Kind::unknown) { Value v=makeFloat(15); v.name="FramesPerSecond"; book->values["FramesPerSecond"]=std::move(v); }
        }
        if (vm->trace) vm->trace("coin flip "+name+" "+path+(book ? "" : " missing"));
        call.result=makeObject(book);
    };
    m.natives["BCS_CoinFlipAssetLibrary.GetCoinFlipResultTexture"]=[this,coinAsset](Call& call) {
        call.result=makeObject(coinAsset(coinFlip[truth(arg(call,2)) ? "ResultTextureFront" : "ResultTextureBack"]));
    };
    // KismetNodeHelperLibrary.GetValidValue(Enum, Value): the enum value when in range, else 0.
    m.natives["KismetNodeHelperLibrary.GetValidValue"]=[this](Call& call) {
        const std::int64_t v=integer(arg(call,1));
        const Value& e=arg(call,0);
        std::int64_t mx=4;                              // only EBCS_CoinFlipAnimation is used here
        if (e.type.find("Difficulty")!=std::string::npos || e.s.find("Difficulty")!=std::string::npos) mx=1;
        call.result=makeInt(v<0 || v>mx ? 0 : v);
    };

    // ResolveRetryButtonText (helper 0x144E65F30): bHideRetryButton gives an empty text; a
    // non-empty RetryButtonTextOverride replaces the default; otherwise the default is returned.
    m.natives["BCS_GrowthScreenWidget.ResolveRetryButtonText"]=[this](Call& call) {
        Widget* w=dynamic_cast<Widget*>(call.self);
        if (w) {
            auto hide=w->values.find("bHideRetryButton");
            if (hide!=w->values.end() && truth(hide->second)) {
                Value empty; empty.kind=Kind::text; empty.s.clear();
                call.result=empty;
                return;
            }
            auto over=w->values.find("RetryButtonTextOverride");
            if (over!=w->values.end() && !over->second.s.empty()) {
                Value v=over->second; v.name.clear();
                call.result=v;
                return;
            }
        }
        call.result=arg(call,0);
        call.result.name.clear();
    };

    // polish: CS_Search_FamRoomDocuments / CS_EVENT_END07_00 marks the documents read in the
    // search subsystem (+0x211 in x64; kept as @famRoomDocumentsRead, saved in SearchState).
    chobiCommands["BCS_ChobiCommand_SetFamRoomDocumentsRead"]=[this](int object) {
        const Value* read=vm->objects.property(object,"bRead");
        const bool on=read && truth(*read);
        set(searchSubsystem(),"@famRoomDocumentsRead",makeBool(on));
        if (vm->trace) vm->trace(std::string("fam room documents read ")+(on ? "1" : "0"));
        autosave();                                     // 0x144E1F400
    };
    // SetFamInRoom (x64 0x144D74010 -> 144E12B10(progress) + 144E06570 save): Fam has shut
    // herself in her room (CS_EVENT_110_01, CS_Battle_Start clears it at the next match);
    // BCS_ChobiCondition_FamInRoom (x64 0x144D91870) reads the same flag.
    chobiCommands["BCS_ChobiCommand_SetFamInRoom"]=[this,progress](int object) {
        const Value* v=vm->objects.property(object,"bInRoom");
        const bool on=v && v->kind!=Kind::unknown && truth(*v);
        set(progress(),"@famInRoom",makeBool(on));
        if (vm->trace) vm->trace(std::string("fam in room ")+(on ? "1" : "0"));
        autosave();
    };
    chobiConditions["BCS_ChobiCondition_FamInRoom"]=[this,progress,flag](int) {
        return flag(progress(),"@famInRoom");
    };
    // ClearFamRoomMorningTalk (used by CS_EVENT_090_01): no morning talk after leaving the room.
    chobiCommands["BCS_ChobiCommand_ClearFamRoomMorningTalk"]=[this,progress](int) {
        set(progress(),"@famRoomMorningTalk",makeBool(false));
        if (vm->trace) vm->trace("fam room morning talk cleared");
        autosave();                                     // 0x144D72BCE
    };
    chobiConditions["BCS_ChobiCondition_FamRoomMorningTalk"]=[this,progress,flag](int) {
        return flag(progress(),"@famRoomMorningTalk");
    };
    // SetGlassLabel (x64 0x144D6DB90 -> BCS_Glass.SetGlassLabel 144DC4FB0): sets GlassLabel of
    // every glass on the board whose DrinkData.DrinkID matches DrinkID (CS_Search_BarDrink "1",
    // CS_EVENT_230_00 choice labels).
    chobiCommands["BCS_ChobiCommand_SetGlassLabel"]=[this](int object) {
        const Value* idv=vm->objects.property(object,"DrinkID");
        const std::int64_t want=idv && idv->kind!=Kind::unknown ? integer(*idv) : 0;
        const Value* text=vm->objects.property(object,"Text");
        int changed=0;
        Instance* main=vm->wrap(std::string("BCS_MainGameSubsystem"));
        Instance* handler=main ? vm->instance(*vm->get(main,"GlassPlacementHandler")) : nullptr;
        const Value* list=handler ? vm->get(handler,"GlassesOnBoard") : nullptr;
        if (list && list->kind==Kind::array) for (auto& gv:list->items) {
            Instance* g=vm->instance(gv);
            if (!g) continue;
            Instance* data=vm->instance(*vm->get(g,"DrinkData"));
            const Value* did=data ? vm->get(data,"DrinkID") : vm->get(g,"DrinkID");
            if (!did || did->kind==Kind::unknown || integer(*did)!=want) continue;
            if (text) { set(g,"GlassLabel",*text); vm->event(g,"OnGlassLabelChanged",{*text}); }
            ++changed;
        }
        if (vm->trace) vm->trace("glass label drink "+std::to_string(want)+" set on "+std::to_string(changed));
    };
    // ShowEnding / HideEnding / AchieveEnding / ShowGrowthScreen / RetryFromSearchOnRetry and
    // ResumeSearchMode (CS_EVENT_END07_01, CS_Battle_GameOver, CS_Search_Continue).
    auto assetPath=[this](int command,const char* property) {
        const Value* v=vm->objects.property(command,property);
        const Value* path=v ? v->field("Path") : nullptr;
        if (!path || path->s.empty()) return -1;
        Value ref;
        ref.s=path->s;
        return vm->resolve(ref);
    };
    chobi->progressCommand=[this,progress,flag,addEnding,assetPath](const std::string& cls,int command)->int {
        if (cls=="BCS_ChobiCommand_AchieveEnding") {
            const Value* id=vm->objects.property(command,"EndingID");
            addEnding(id ? integer(*id) : 0);
            return 1;
        }
        if (cls=="BCS_ChobiCommand_ShowEnding") {
            if (progressEndingWidget) { screen->removeFromViewport(*progressEndingWidget); progressEndingWidget=nullptr; }
            Value path;
            path.s=chobi->settings["EndingWidgetClass"];
            const int object=path.s.empty() ? -1 : vm->resolve(path);
            Widget* w=object>=0 ? screen->createWidget(object) : nullptr;
            if (!w) { if (vm->trace) vm->trace("chobi ShowEnding: no widget class"); return 1; }
            screen->addToViewport(*w,5000);                  // above the HUD/dialogue
            progressEndingWidget=w;
            {
                const Value* fade=vm->objects.property(command,"FadeSeconds");
                const Value* wait=vm->objects.property(command,"Wait");
                const double seconds=fade ? number(*fade) : 0;
                w->values["RenderOpacity"]=makeFloat(seconds>0 ? 0.0 : 1.0);
                if (seconds>0) chobi->fadeOpacity(w,1.0,seconds);
                if (!wait || truth(*wait)) chobi->commandWait=seconds;
            }
            auto putText=[](Widget* wid,const char* field,const Value* text) {
                if (!wid || !text) return;
                Value v=*text; v.name=field; wid->values[field]=std::move(v);
            };
            const Value* heading=vm->objects.property(command,"Heading");
            const Value* voice=vm->objects.property(command,"Voice");
            const Value* name=vm->objects.property(command,"Name");
            if (Widget* frame=screen->find(*w,"CommonFrame")) {
                putText(frame,"HeadingText",heading);
                putText(frame,"HeadingSerifText",voice);
                if (frame->tree) {
                    if (Widget* t=screen->find(*frame->tree,"HeadingTextBlock")) putText(t,"Text",heading);
                    if (Widget* t=screen->find(*frame->tree,"HeadingSerifTextBlock")) putText(t,"Text",voice);
                    if (Widget* root=screen->find(*frame->tree,"HeadingRoot")) root->values["Visibility"]=makeInt(0);
                    if (Widget* img=screen->find(*frame->tree,"HeadingFrameImage")) img->values["Visibility"]=makeInt(0);
                }
            }
            if (Widget* t=screen->find(*w,"NameText")) putText(t,"Text",name);
            if (Widget* t=screen->find(*w,"FullVoiceText")) putText(t,"Text",voice);
            const int texture=assetPath(command,"Image");
            if (texture>=0) {
                Value tv; tv.kind=Kind::object; tv.object=texture;
                auto brush=[&](Widget* img) { if (img) invoke(*vm,img,"Image.SetBrushFromTexture",{tv,makeBool(false)}); };
                brush(screen->find(*w,"PictureImage"));
                brush(screen->find(*w,"FullPictureImage"));
            }
            const Value* layout=vm->objects.property(command,"Layout");
            bool full=false;
            if (layout) {
                if (layout->kind==Kind::str || layout->kind==Kind::name || layout->kind==Kind::enumeration)
                    full=layout->s.find("Full")!=std::string::npos;
                else full=integer(*layout)==1;
            }
            auto vis=[&](const char* n,bool show) {
                if (Widget* x=screen->find(*w,n)) x->values["Visibility"]=makeInt(show ? 0 : 1);
            };
            vis("PictureSizeBox",!full);
            vis("CommonFrame",!full);
            vis("NameText",true);
            vis("FullPictureScaleBox",full);
            vis("FullVoiceBand",full);
            vis("FullNameBand",full);
            vis("FullVoiceText",full);
            if (Widget* picture=full ? screen->find(*w,"FullPictureImage") : nullptr) {
                // Zoom of the full picture towards (FocusX, FocusY), fractions of the picture (R083-EYE).
                auto part=[&](const char* n,double otherwise) { const Value* v=vm->objects.property(command,n); return v ? number(*v) : otherwise; };
                auto pair=[](const char* n,double x,double y) {
                    Value v, a=makeFloat(x), b=makeFloat(y);
                    v.kind=Kind::structure;
                    v.name=n;
                    a.name="X";
                    b.name="Y";
                    v.items={std::move(a),std::move(b)};
                    return v;
                };
                const double zoom=part("Zoom",1);
                if (zoom>0 && zoom!=1) {
                    Value t;
                    t.kind=Kind::structure;
                    t.name="RenderTransform";
                    t.items.push_back(pair("Scale",zoom,zoom));
                    picture->values["RenderTransform"]=std::move(t);
                    picture->values["RenderTransformPivot"]=pair("RenderTransformPivot",part("FocusX",0.5),part("FocusY",0.5));
                }
            }
            if (vm->trace) vm->trace("chobi ending show");
            return 1;
        }
        if (cls=="BCS_ChobiCommand_HideEnding") {
            // The words and the picture fade out, the back stays for KeepBackSeconds more; without
            // it the whole widget fades (0x144D99770).
            auto part=[&](const char* n) { const Value* v=vm->objects.property(command,n); return v ? std::max(0.0,number(*v)) : 0.0; };
            const double seconds=part("FadeSeconds"), keep=part("KeepBackSeconds");
            const Value* wait=vm->objects.property(command,"Wait");
            if (Widget* w=progressEndingWidget) {
                if (keep>0) for (const char* n:{"PictureSizeBox","CommonFrame","NameText","FullPictureScaleBox","FullVoiceBand","FullNameBand","FullVoiceText"})
                    chobi->fadeOpacity(screen->find(*w,n),0,seconds);
                else chobi->fadeOpacity(w,0,seconds);
                chobi->leave(w,seconds+keep);
                progressEndingWidget=nullptr;
                if (!wait || truth(*wait)) chobi->commandWait=seconds+keep;
            }
            if (vm->trace) vm->trace("chobi ending hide");
            return 1;
        }
        if (cls=="BCS_ChobiCommand_RetryFromLastBattleOnRetry") {
            // 0x144D73A30 -> 0x144E0F8B0: LastBattleSnapshot retry flag (1B4=1, 1B6=0, 1B8=0,
            // 1C8=0, 1B0=0). GetRetryOpenLevelOptions then returns "" (start the level directly
            // with the last battle snapshot).
            Instance* p=progress();
            set(p,"@battleRestored",makeBool(true));
            p->values.erase("@retryFromSearch");
            p->values.erase("@retrySnapshotValid");
            p->values.erase("@levelChanged");
            if (vm->trace) vm->trace("ending retry from last battle");
            return 1;
        }
        if (cls=="BCS_ChobiCommand_RetryFromSearchOnRetry") {
            Instance* p=progress();
            Instance* s=searchSubsystem();
            Instance* main=vm->wrap(std::string("BCS_MainGameSubsystem"));
            auto alcohol=[&](const char* slot)->std::int64_t {
                Instance* d=vm->instance(*vm->get(main,slot));
                Instance* status=d ? vm->instance(*vm->get(d,"DrinkerStatus")) : nullptr;
                return status ? integer(*vm->get(status,"AlcoholCurrent")) : 0;
            };
            const bool win=truth(*vm->get(s,"bIsWon"));
            const std::int64_t can=integer(*vm->get(s,"CurrentCanSearchCount"));
            const std::int64_t mx=integer(*vm->get(s,"MaxSearchCount"));
            const std::int64_t playerAlcohol=alcohol("Player");
            const std::int64_t famAlcohol=alcohol("Bartender");
            const bool bar=truth(*vm->get(s,"bBarDrinkUsed"));
            set(p,"@retryFromSearch",makeBool(true));
            set(p,"@retrySnapshotValid",makeBool(true));
            set(p,"@rsWin",makeBool(win));
            set(p,"@rsCanSearch",makeInt(can));
            set(p,"@rsMaxSearch",makeInt(mx));
            set(p,"@rsPlayerAlcohol",makeInt(playerAlcohol));
            set(p,"@rsFamAlcohol",makeInt(famAlcohol));
            set(p,"@rsBarDrink",makeBool(bar));
            snapshotSearchState("@rs");                         // polish: SearchState (WriteSearchState 0x144E20F30)
            // pg: RetryFromSearchSnapshot restores progress too (r031_snapshots.md 5.3/4.4).
            for (auto [field,slot]:{std::pair<const char*,const char*>{"CurrentGameLevel","@rsGameLevel"},
                                    {"CurrentLevelWinCount","@rsLevelWinCount"},
                                    {"ClearedRound","@rsClearedRound"},
                                    {"CurrentCoins","@rsCoins"},
                                    {"CurrentTotalXP","@rsTotalXP"},
                                    {"CurrentPlayerLevel","@rsPlayerLevel"}}) {
                const Value* v=vm->get(p,field);
                if (v && v->kind!=Kind::unknown) { Value x=*v; x.name=slot; p->values[slot]=std::move(x); }
            }
            set(p,"@rsFromPrevious",makeBool(false));
            if (vm->trace) vm->trace("ending retry from search snapshot: win "+std::to_string(win ? 1 : 0)+
                                     " count "+std::to_string(can)+" player alcohol "+std::to_string(playerAlcohol));
            return 1;
        }
        if (cls=="BCS_ChobiCommand_RetryFromPreviousSearchOnRetry") {
            // pg: r031_snapshots.md 5.2 (x64 0x144D73B80): copies LastBattleSnapshot when it holds
            // an active search; the snapshot is captured from the search in progressStartMainGame.
            Instance* p=progress();
            const bool valid=p && p->values.count("@lastSearchValid") && truth(p->values["@lastSearchValid"]);
            if (p && valid) {
                auto copyValue=[&](const char* from,const char* to) {
                    auto it=p->values.find(from);
                    if (it==p->values.end()) return;
                    Value x=it->second; x.name=to; p->values[to]=std::move(x);
                };
                set(p,"@retryFromSearch",makeBool(true));
                set(p,"@retrySnapshotValid",makeBool(true));
                set(p,"@rsFromPrevious",makeBool(true));
                copyValue("@lsGameLevel","@rsGameLevel");
                copyValue("@lsLevelWinCount","@rsLevelWinCount");
                copyValue("@lsClearedRound","@rsClearedRound");
                copyValue("@lsCoins","@rsCoins");
                copyValue("@lsTotalXP","@rsTotalXP");
                copyValue("@lsPlayerLevel","@rsPlayerLevel");
                copyValue("@lsWin","@rsWin");
                copyValue("@lsMaxSearch","@rsCanSearch");
                copyValue("@lsMaxSearch","@rsMaxSearch");
                copyValue("@lsPlayerAlcohol","@rsPlayerAlcohol");
                copyValue("@lsFamAlcohol","@rsFamAlcohol");
                copyValue("@lsBarDrink","@rsBarDrink");
                copyValue("@lsSoulAssignments","@rsSoulAssignments");     // polish: SearchState of the snapshot
                copyValue("@lsRabbitAssignments","@rsRabbitAssignments");
                copyValue("@lsRabbitSpotName","@rsRabbitSpotName");
                copyValue("@lsRabbitSpot","@rsRabbitSpot");
                copyValue("@lsFamRoomDocumentsRead","@rsFamRoomDocumentsRead");
                if (vm->trace) vm->trace("ending retry from previous search snapshot: can "+std::to_string(integer(*vm->get(p,"@rsCanSearch")))+
                                         " player alcohol "+std::to_string(integer(*vm->get(p,"@rsPlayerAlcohol"))));
            } else if (vm->trace) {
                vm->trace("ending retry from previous search snapshot: no snapshot");
            }
            return 1;
        }
        if (cls=="BCS_ChobiCommand_ShowGrowthScreen" || cls=="BCS_ChobiCommand_ShowGrowthScreenLeftOnly") {
            if (progressGrowthWidget) { screen->removeFromViewport(*progressGrowthWidget); progressGrowthWidget=nullptr; }
            progressHideEnding();
            Value path;
            path.s=chobi->settings["LevelUpWidgetClass"];
            const int object=path.s.empty() ? -1 : vm->resolve(path);
            Widget* w=object>=0 ? screen->createWidget(object) : nullptr;
            if (!w) { if (vm->trace) vm->trace("chobi ShowGrowthScreen: no widget class"); return 1; }
            w->values["@levelUpOnly"]=makeBool(false);
            if (cls=="BCS_ChobiCommand_ShowGrowthScreen") {
                if (const Value* rt=vm->objects.property(command,"RetryText")) {
                    Value v=*rt; v.name="RetryButtonTextOverride"; w->values["RetryButtonTextOverride"]=std::move(v);
                }
            } else {
                w->values["bHideRetryButton"]=makeBool(true);
                Value empty; empty.kind=Kind::text; empty.name="RetryButtonTextOverride";
                w->values["RetryButtonTextOverride"]=std::move(empty);
            }
            screen->addToViewport(*w,0);
            progressGrowthWidget=w;
            if (vm->trace) vm->trace("chobi growth show (ending)");
            return -1;                                      // the script never continues past it
        }
        if (cls=="BCS_ChobiCommand_ResumeSearchMode") {
            resumeSearchFromSnapshot();
            return 1;
        }
        return 0;
    };

    // ---- StartNewGameWithDifficulty (x64 0x144E133C0) -------------------------------------------
    // Stores Difficulty (+0x254), clears the requested level (+0x1B0) and the level-changed flag
    // (+0x1D4), then calls ResetProgressForNewGame (0x144E13431). The old stub in vm_library.cpp
    // only stored @Difficulty, so the first New Game from the title never ran the reset:
    // CurrentGameLevel stayed unset (a later snapshot restore logged "level 0") and a New Game
    // after an ending kept the previous run's level and win count. Clearing the retry flags here
    // matches DeleteSaveData (144E08B50 clears 1B0..1B8/1C8) which the original title flow runs
    // before a new game over an existing save; without a save file the flags would otherwise
    // linger from the ending in this session and ResetProgressForNewGame would take the retry branch.
    m.natives["BCS_PlayerProgressSubsystem.StartNewGameWithDifficulty"]=[this,progress](Call& call) {
        Instance* p=progress();
        if (!p) return;
        Value d=makeInt(integer(arg(call,0)));
        d.name="@Difficulty";
        p->values["@Difficulty"]=std::move(d);
        p->values.erase("@retryFromSearch");
        p->values.erase("@retrySnapshotValid");
        p->values.erase("@levelChanged");
        for (const char* k:{"@rsSoulAssignments","@rsRabbitAssignments","@rsRabbitSpotName","@rsRabbitSpot","@rsFamRoomDocumentsRead",
                            "@lsSoulAssignments","@lsRabbitAssignments","@lsRabbitSpotName","@lsRabbitSpot","@lsFamRoomDocumentsRead"})
            p->values.erase(k);
        invoke(*vm,p,"BCS_PlayerProgressSubsystem.ResetProgressForNewGame",{});
    };

    // ---- Engine natives still missing in long runs (R036) ----------------------------------------
    auto vectorValue=[](double x,double y,double z) {
        Value v;
        v.kind=Kind::structure;
        v.type="Vector";
        Value a=makeFloat(x), b=makeFloat(y), c=makeFloat(z);
        a.name="X"; b.name="Y"; c.name="Z";
        v.items={std::move(a),std::move(b),std::move(c)};
        return v;
    };
    auto rotatorValue=[](double pitch,double yaw,double roll) {
        Value v;
        v.kind=Kind::structure;
        v.type="Rotator";
        Value a=makeFloat(pitch), b=makeFloat(yaw), c=makeFloat(roll);
        a.name="Pitch"; b.name="Yaw"; c.name="Roll";
        v.items={std::move(a),std::move(b),std::move(c)};
        return v;
    };
    // KismetSystemLibrary.GetGameTimeInSeconds: world time in seconds (the clock Delay/timers use).
    auto gameTime=[this](Call& call) { call.result=makeFloat(vm->now); };
    m.natives["KismetSystemLibrary.GetGameTimeInSeconds"]=gameTime;
    m.natives["GetGameTimeInSeconds"]=gameTime;
    // WidgetBlueprintLibrary.SetInputMode_GameAndUIEx(PlayerController, Widget, Mode, bHideCursor,
    // bConsumeInput): the engine has its own input mapping; no-op with a trace.
    auto inputMode=[this](Call&) {
        if (vm->trace) vm->trace("input mode GameAndUIEx");
    };
    m.natives["WidgetBlueprintLibrary.SetInputMode_GameAndUIEx"]=inputMode;
    m.natives["SetInputMode_GameAndUIEx"]=inputMode;
    // PlayerCameraManager.GetCameraLocation/GetCameraRotation: the current camera, i.e. the
    // player pose with the eye height, camera offset and pitch used by Game::update (game.cpp).
    auto cameraLocation=[this,vectorValue](Call& call) {
        pv::scene::Camera shot;
        if (sequenceCamera(shot)) { call.result=vectorValue(shot.x,shot.y,shot.z); return; }
        const double* p=chobi->player;
        const double* o=chobi->camOffset;
        const double yaw=p[3]*3.14159265358979323846/180;
        const double fx=std::cos(yaw), fy=std::sin(yaw);
        call.result=vectorValue(p[0]+o[0]*fx-o[1]*fy,p[1]+o[0]*fy+o[1]*fx,p[2]+chobi->playerEye+o[2]);
    };
    auto cameraRotation=[this,rotatorValue](Call& call) {
        const double* p=chobi->player;
        const double* o=chobi->camOffset;
        call.result=rotatorValue(chobi->playerPitch+o[3],p[3]+o[4],o[5]);
    };
    m.natives["PlayerCameraManager.GetCameraLocation"]=cameraLocation;
    m.natives["GetCameraLocation"]=cameraLocation;
    m.natives["PlayerCameraManager.GetCameraRotation"]=cameraRotation;
    m.natives["GetCameraRotation"]=cameraRotation;
    // PlayerController.SetControlRotation(Rotator): stored on the controller; GetControlRotation
    // returns it (the view itself follows the player pose in Game::update).
    m.natives["PlayerController.SetControlRotation"]=[this](Call& call) {
        if (!call.self) return;
        Value v=arg(call,0);
        v.name="ControlRotation";
        call.self->values["ControlRotation"]=std::move(v);
        if (vm->trace) vm->trace("control rotation "+vm->objects.format(arg(call,0),1).substr(0,60));
    };
    m.natives["SetControlRotation"]=m.natives["PlayerController.SetControlRotation"];
    auto getControlRotation=[this,rotatorValue](Call& call) {
        const Value* v=call.self ? vm->get(call.self,"ControlRotation") : nullptr;
        if (v && v->kind==Kind::structure) { call.result=*v; call.result.name.clear(); return; }
        const double* p=chobi->player;
        call.result=rotatorValue(chobi->playerPitch,p[3],0);
    };
    m.natives["PlayerController.GetControlRotation"]=getControlRotation;
    m.natives["GetControlRotation"]=getControlRotation;
    // KismetMathLibrary.FindLookAtRotation(Start, Target): FRotationMatrix::MakeFromX(Target -
    // Start).Rotator() -> Pitch = atan2(dz, horizontal), Yaw = atan2(dy, dx), Roll = 0 (degrees).
    auto findLookAt=[vectorValue,rotatorValue](Call& call) {
        const Value& s=arg(call,0);
        const Value& t=arg(call,1);
        auto comp=[](const Value& v,const char* n) { const Value* f=v.field(n); return f ? number(*f) : 0.0; };
        const double dx=comp(t,"X")-comp(s,"X"), dy=comp(t,"Y")-comp(s,"Y"), dz=comp(t,"Z")-comp(s,"Z");
        const double d=std::hypot(dx,dy);
        const double deg=180.0/3.14159265358979323846;
        call.result=rotatorValue(std::atan2(dz,d)*deg,std::atan2(dy,dx)*deg,0);
    };
    m.natives["KismetMathLibrary.FindLookAtRotation"]=findLookAt;
    m.natives["FindLookAtRotation"]=findLookAt;
    // MaterialInstanceDynamic.K2_GetScalarParameterValue(Name): the value kept by
    // SetScalarParameterValue as "@scalar:<name>" (umg_natives.cpp), walking the "@parent" chain;
    // 0 when the parameter was never set (the parent material's defaults are not serialized).
    auto scalarParam=[this](Call& call) {
        const std::string name=arg(call,0).s;
        Instance* at=call.self;
        for (int depth=0;at && depth<8;++depth) {
            auto it=at->values.find("@scalar:"+name);
            if (it!=at->values.end() && it->second.kind!=Kind::unknown) {
                call.result=makeFloat(number(it->second));
                return;
            }
            const Value* parent=at->values.count("@parent") ? &at->values["@parent"] : nullptr;
            at=parent ? vm->instance(*parent) : nullptr;
        }
        call.result=makeFloat(0.0);
    };
    m.natives["MaterialInstanceDynamic.K2_GetScalarParameterValue"]=scalarParam;
    m.natives["K2_GetScalarParameterValue"]=scalarParam;
    // AudioComponent.FadeOut(FadeOutDuration, FadeVolumeLevel, FadeCurve): no audio output yet.
    auto fadeOut=[this](Call& call) {
        if (vm->trace) vm->trace("audio FadeOut "+std::to_string(number(arg(call,0))));
    };
    m.natives["AudioComponent.FadeOut"]=fadeOut;
    m.natives["FadeOut"]=fadeOut;
    // PrimitiveComponent.SetCollisionEnabled(NewType): the collision enum is kept on the component
    // (the physics queries are not simulated); GA_CheckGlassAlcohol sets 0/3 on the glass flipbook.
    auto collision=[this](Call& call) {
        if (!call.self) return;
        Value v=makeInt(integer(arg(call,0)));
        v.name="@collisionEnabled";
        call.self->values["@collisionEnabled"]=std::move(v);
    };
    m.natives["PrimitiveComponent.SetCollisionEnabled"]=collision;
    m.natives["PaperFlipbookComponent.SetCollisionEnabled"]=collision;
    m.natives["SetCollisionEnabled"]=collision;
    // BCS_NumberDisplayLibrary.SetDigitImages(ImageLead, Image10, Image11, NumberTextures,
    // DefaultTexture, Number) (x64 0x144D286E0 -> helper 0x144E573F0): clamp Number to -99..999;
    // the lead image gets the minus texture (index -2), nothing (-1) or the hundreds digit; the
    // other two get the tens and units digits. A digit outside the texture array hides the image
    // (Visibility 1), a digit or minus sets the brush and shows it (Visibility 3).
    m.natives["BCS_NumberDisplayLibrary.SetDigitImages"]=[this](Call& call) {
        const std::int64_t raw=integer(arg(call,5));
        const std::int64_t value=std::max<std::int64_t>(-99,std::min<std::int64_t>(999,raw));
        if (vm->trace) {
            std::string line="SetDigitImages t="+std::to_string(vm->now)+" number "+std::to_string(value);
            const char* names[3]={"ImageLead","Image10","Image11"};
            for (int k=0;k<3;++k) {
                Instance* img=vm->instance(arg(call,std::size_t(k)));
                line+=" "+std::string(names[k])+"=";
                if (!img) line+="null";
                else if (img->object>=0 && std::size_t(img->object)<vm->objects.all.size())
                    line+=vm->objects.all[std::size_t(img->object)].name;
                else line+=img->cls;
            }
            line+=" textures "+std::to_string(arg(call,3).items.size());
            vm->trace(line);
        }
        std::int64_t lead=-1, tens=-1, units=-1;
        if (value<0) {
            const std::int64_t abs=value<0 ? -value : value;
            lead=-2;
            tens=abs/10;
            units=abs%10;
        } else {
            if (value>=100) lead=value/100;
            if (value>=10) tens=(value/10)%10;
            units=value%10;
        }
        const Value& textures=arg(call,3);
        auto put=[&](std::size_t imageArg,std::int64_t index) {
            Instance* img=vm->instance(arg(call,imageArg));
            if (!img) {
                if (vm->trace) vm->trace("SetDigitImages null image arg "+std::to_string(imageArg));
                return;
            }
            Value vis=makeInt(1);
            if (index==-2) {
                Value tex=arg(call,4);
                tex.name.clear();
                invoke(*vm,img,"Image.SetBrushFromTexture",{tex,makeBool(false)});
                vis=makeInt(3);
            } else if (index>=0 && index<static_cast<std::int64_t>(textures.items.size())) {
                Value tex=textures.items[std::size_t(index)];
                tex.name.clear();
                invoke(*vm,img,"Image.SetBrushFromTexture",{tex,makeBool(false)});
                vis=makeInt(3);
            }
            vis.name="Visibility";
            img->values["Visibility"]=std::move(vis);
        };
        put(0,lead);
        put(1,tens);
        put(2,units);
    };
}

// pg: StartGamePhase (x64 0x144DF848A..0x144DF84AD): before the round starts, TryAdvanceGameLevel-
// OnRoundStart (+0x144E35B90) may raise CurrentGameLevel; its result is kept in
// bLevelAdvancedOnThisStart (+0x45A), and the previous Fam AlcoholMax (+0x12C of the Bartender's
// status, 12 without one) in the hidden field +0x45C when it advanced.
// polish: SearchState snapshot (x64 WriteSearchState 0x144E20F30): SoulAssignments (TMap spot->soul),
// RabbitSpotName (active rabbit spot enum name), RabbitAssignments ({SpotName, SpotID, MemoID,
// RuleName, bFound} per active rabbit actor in assignment order) and bFamRoomDocumentsRead.
// Stored on BCS_PlayerProgressSubsystem under the given prefix (@rs for RetryFromSearchSnapshot,
// @ls for LastBattleSnapshot).
void MainGame::snapshotSearchState(const char* prefix) {
    Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
    if (!p) return;
    const std::string pre=prefix;
    auto store=[&](const std::string& name,Value v) {
        v.name=pre+name;
        p->values[v.name]=std::move(v);
    };
    Instance* ss=searchSubsystem();
    const Value* docs=ss ? vm->get(ss,"@famRoomDocumentsRead") : nullptr;
    store("FamRoomDocumentsRead",makeBool(docs && truth(*docs)));
    Instance* soul=vm->wrap(std::string("BCS_SoulSubsystem"));
    Value souls;
    souls.kind=Kind::array;
    if (const Value* map=soul ? vm->get(soul,"SearchAssignments") : nullptr) {
        if (map->kind==Kind::map) for (auto& pair:map->items) {
            if (pair.items.size()<2 || pair.items[1].s.empty()) continue;
            const int spot=int(integer(pair.items[0]));
            Value entry;
            entry.kind=Kind::structure;
            entry.type="BCS_SearchSavedSoulAssignment";
            Value sn=nameOf(spotName(spot)); sn.name="SpotName";
            Value si=makeInt(spot); si.name="SpotID";
            Value id=nameOf(pair.items[1].s); id.name="SoulID";
            entry.items={std::move(sn),std::move(si),std::move(id)};
            souls.items.push_back(std::move(entry));
        }
    }
    store("SoulAssignments",std::move(souls));
    Value rabbits;
    rabbits.kind=Kind::array;
    std::vector<Instance*> list;
    for (Instance* a:actors)
        if (a && !a->destroyed && vm->isA(a,"BCS_InteractObject_Rabbit") &&
            a->values.count("@rabbitAssigned") && truth(a->values["@rabbitAssigned"])) list.push_back(a);
    std::stable_sort(list.begin(),list.end(),[this](Instance* a,Instance* b) {
        const Value* oa=vm->get(a,"@rabbitOrder");
        const Value* ob=vm->get(b,"@rabbitOrder");
        return (oa && oa->kind!=Kind::unknown ? integer(*oa) : 0) < (ob && ob->kind!=Kind::unknown ? integer(*ob) : 0);
    });
    for (Instance* r:list) {
        const Value* spot=vm->get(r,"InteractPointID");
        const int sp=spot && spot->kind!=Kind::unknown ? int(integer(*spot)) : 0;
        Value entry;
        entry.kind=Kind::structure;
        entry.type="BCS_SearchSavedRabbitAssignment";
        Value sn=nameOf(spotName(sp)); sn.name="SpotName";
        Value si=makeInt(sp); si.name="SpotID";
        const Value* memo=vm->get(r,"@rabbitMemo");
        Value mi=nameOf(memo ? memo->s : std::string()); mi.name="MemoID";
        const Value* rule=vm->get(r,"@rabbitRuleName");
        Value rn=nameOf(rule ? rule->s : std::string()); rn.name="RuleName";
        const Value* found=vm->get(r,"@rabbitFound");
        Value bf=makeBool(found && truth(*found)); bf.name="bFound";
        entry.items={std::move(sn),std::move(si),std::move(mi),std::move(rn),std::move(bf)};
        rabbits.items.push_back(std::move(entry));
    }
    store("RabbitAssignments",std::move(rabbits));
    const Value* activeSpot=ss ? vm->get(ss,"ActiveRabbitSpot") : nullptr;
    const int asp=activeSpot && activeSpot->kind!=Kind::unknown ? int(integer(*activeSpot)) : 0;
    store("RabbitSpotName",nameOf(asp>0 ? spotName(asp) : std::string("None")));
    store("RabbitSpot",makeInt(asp));
}

void MainGame::progressStartMainGame(Instance* s) {
    if (!s || !vm) return;
    set(s,"bLevelAdvancedOnThisStart",makeBool(false));
    s->values.erase("@prevFamAlcoholMax");
    // pg: LastBattleSnapshot captured by StartGamePhase (x64 0x144E082D0, r031_snapshots.md 4.2):
    // when the match starts out of an active search, remember the progress and search state so
    // RetryFromPreviousSearchOnRetry can return to it (END09/END10).
    {
        Instance* ss=searchSubsystem();
        Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
        if (ss && p && truth(*vm->get(ss,"bIsGamePhase")) && !truth(*vm->get(ss,"bIsEventScene"))) {
            auto copyValue=[&](const char* from,const char* to) {
                const Value* v=vm->get(p,from);
                if (v && v->kind!=Kind::unknown) { Value x=*v; x.name=to; p->values[to]=std::move(x); }
            };
            set(p,"@lastSearchValid",makeBool(true));
            copyValue("CurrentGameLevel","@lsGameLevel");
            copyValue("CurrentLevelWinCount","@lsLevelWinCount");
            copyValue("ClearedRound","@lsClearedRound");
            copyValue("CurrentCoins","@lsCoins");
            copyValue("CurrentTotalXP","@lsTotalXP");
            copyValue("CurrentPlayerLevel","@lsPlayerLevel");
            const Value* won=vm->get(ss,"bIsWon");
            set(p,"@lsWin",makeBool(won && truth(*won)));
            const std::int64_t mx=integer(*vm->get(ss,"MaxSearchCount"));
            set(p,"@lsMaxSearch",makeInt(mx));
            const Value* bar=vm->get(ss,"bBarDrinkUsed");
            set(p,"@lsBarDrink",makeBool(bar && truth(*bar)));
            snapshotSearchState("@ls");                         // polish: LastBattleSnapshot SearchState
            auto alcohol=[&](const char* slot)->std::int64_t {
                Instance* d=vm->instance(*vm->get(s,slot));
                Instance* status=d ? vm->instance(*vm->get(d,"DrinkerStatus")) : nullptr;
                return status ? integer(*vm->get(status,"AlcoholCurrent")) : 0;
            };
            set(p,"@lsPlayerAlcohol",makeInt(alcohol("Player")));
            set(p,"@lsFamAlcohol",makeInt(alcohol("Bartender")));
            autosave(false);                            // 0x144E094D3
        }
    }
    // pg: diagnostic accelerator PV_PG_GIVE_SKILL9=1 — two Pukey Kiss (SkillItemID 9) cards in the
    // hand of the first round, so blind down/accept plays card 9 and the GoddessFragment condition
    // (KeyItemSpitOnWin) can be exercised without farming random draws.
    if (const char* env=std::getenv("PV_PG_GIVE_SKILL9"); env && env[0] && env[0]!='0') {
        Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
        const bool given=s->values.count("@pgSkill9Given") && truth(s->values["@pgSkill9Given"]);
        if (p && !given) {
            const char* pkg="/Game/Bacchus/Gameplay/MainGame/SkillItem/DA_SkillItemV2_0009";
            if (vm->require(pkg)) {
                Instance* asset=vm->objects.find(pkg,"DA_SkillItemV2_0009")>=0
                    ? vm->wrap(vm->objects.find(pkg,"DA_SkillItemV2_0009")) : nullptr;
                if (asset) {
                    Value& hand=p->values["CurrentSkillItems"];
                    if (hand.kind!=Kind::array) { hand.kind=Kind::array; hand.name="CurrentSkillItems"; }
                    for (int k=0;k<2;++k) {
                        Instance* card=make(asset->object,asset->classObject,asset->cls);
                        card->values=asset->values;
                        card->outer=p;
                        card->values["bCanSelect"]=makeBool(true);
                        card->values["bIsSealed"]=makeBool(false);
                        card->values["bRequiresUnopenedGlass"]=makeBool(false);
                        Value item=makeObject(card);
                        hand.items.push_back(std::move(item));
                    }
                    set(s,"@pgSkill9Given",makeBool(true));
                    if (vm->trace) vm->trace("pv_pg skill 9 x2 added to hand");
                }
            }
        }
    }
    std::int64_t previousFamMax=12;
    Instance* bartender=vm->instance(*vm->get(s,"Bartender"));
    Instance* status=bartender ? vm->instance(*vm->get(bartender,"DrinkerStatus")) : nullptr;
    if (status) {
        const Value* mx=vm->get(status,"AlcoholMax");
        if (mx && mx->kind!=Kind::unknown) previousFamMax=integer(*mx);
    }
    const bool advanced=progressAdvanceLevel ? progressAdvanceLevel() : false;
    // A level set from outside (+0x1D4, taken by 0x144E09330) counts as reached now: the event of the challenge.
    Instance* progress=progressSubsystem();
    if (auto changed=progress->values.find("@levelChanged"); changed!=progress->values.end()) {
        if (truth(changed->second)) set(s,"bLevelAdvancedOnThisStart",makeBool(true));
        progress->values.erase(changed);
    }
    startChallengeRound();                              // 0x144DF8621
    if (advanced) {
        set(s,"bLevelAdvancedOnThisStart",makeBool(true));
        set(s,"@prevFamAlcoholMax",makeInt(previousFamMax));
    }
}

// pg: diagnostic test driver (PV_PG_AUTO_SEARCH=1): in a normal win search it interacts with the
// special key soul when one is assigned and affordable, otherwise with the stool (point 13) to
// open CS_Serach_ConfirmFinishSearch and the next match. Without the env var this does nothing.
bool MainGame::progressAutoSearch() {
    Instance* ss=searchSubsystem();
    if (!ss || !truth(*vm->get(ss,"bIsGamePhase"))) return false;
    if (truth(*vm->get(ss,"bIsEventScene"))) return false;
    if (!searchActive()) return false;
    if (const Value* choice=vm->get(ss,"@soulChoice")) if (truth(*choice)) return false;
    if (!effects.empty()) return false;
    auto soulIdOf=[this](Instance* point)->std::string {
        const Value* data=vm->get(point,"InteractPointData");
        const Value* effectsField=data ? data->field("RewardEffects") : nullptr;
        if (!effectsField || effectsField->kind!=Kind::array) return {};
        for (auto& e:effectsField->items) {
            Instance* effect=vm->instance(e);
            if (!effect) continue;
            if (effect->cls!="BCS_RewardEffect_AcquireSoul") continue;
            const Value* id=vm->get(effect,"SoulID");
            if (id && !id->s.empty()) return id->s;
        }
        return {};
    };
    auto pointId=[this](Instance* point)->std::int64_t {
        const Value* id=vm->get(point,"InteractPointID");
        return id && id->kind!=Kind::unknown ? integer(*id) : -1;
    };
    auto list=searchPoints();
    Instance* target=nullptr;
    for (Instance* point:list) {
        if (progressSearchTried.count(point)) continue;
        const std::string id=soulIdOf(point);
        const bool special=id=="SOULS_SPECIAL_SILVER01" || id=="SOULS_SPECIAL_GOLD01";
        if (special && soulCanAcquire(id)) { target=point; break; }
    }
    if (!target) for (Instance* point:list) {
        if (progressSearchTried.count(point)) continue;
        if (pointId(point)==13) { target=point; break; }
    }
    // A stool interaction that returned to the search (first menu choices other than battle) may
    // be retried: the stool stays the way to the next match.
    if (!target) for (Instance* point:list) if (pointId(point)==13) { target=point; break; }
    if (!target) return false;
    searchFocus=target;
    progressSearchTried.insert(target);
    const std::string sid=soulIdOf(target);
    if (vm->trace) vm->trace("auto search point "+std::to_string(pointId(target))+(sid.empty() ? std::string() : " soul "+sid));
    searchLook();
    progressAutoTrigger=true;
    const bool ok=searchAccept();
    progressAutoTrigger=false;
    progressSearchTimer=1.0;
    return ok;
}

void MainGame::progressTick(double dt) {
    const char* env=std::getenv("PV_PG_AUTO_SEARCH");
    const bool autoSearch=env && env[0] && env[0]!='0';
    if (!autoSearch) { progressSearchInit=false; return; }
    Instance* ss=searchSubsystem();
    const bool active=ss && truth(*vm->get(ss,"bIsGamePhase")) && !truth(*vm->get(ss,"bIsEventScene"));
    if (!active) {
        progressSearchInit=false;
        progressSearchTried.clear();
        progressSearchTimer=0;
        return;
    }
    if (!progressSearchInit) {
        progressSearchInit=true;
        progressSearchTried.clear();
        progressSearchTimer=0.7;
        return;
    }
    if (progressSearchTimer>0) {
        progressSearchTimer-=dt;
        if (progressSearchTimer>0) return;
    }
    progressAutoSearch();
}

void MainGame::progressHideEnding() {
    if (progressEndingWidget && screen) {
        screen->removeFromViewport(*progressEndingWidget);
        progressEndingWidget=nullptr;
    }
}

// ResetProgressForNewGame branch +0x1B6 (RetryFromSearchSnapshot, r031_reset.md 2.1/2.6): the run
// is not reset; the saved progress stays as it was when the ending started, and the retry opens
// the level with "From=Continue?" (GetRetryOpenLevelOptions). Returns true when it took the branch.
bool MainGame::progressRetryFromSearchReset() {
    if (!vm) return false;
    Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
    auto flag=[p](const char* n) { auto it=p->values.find(n); return it!=p->values.end() && truth(it->second); };
    if (!flag("@retryFromSearch") || !flag("@retrySnapshotValid")) {
        // polish: a new run drops the search snapshots too (board clears the old @rs*/@retry* keys).
        for (const char* k:{"@rsSoulAssignments","@rsRabbitAssignments","@rsRabbitSpotName","@rsRabbitSpot","@rsFamRoomDocumentsRead",
                            "@lsSoulAssignments","@lsRabbitAssignments","@lsRabbitSpotName","@lsRabbitSpot","@lsFamRoomDocumentsRead"})
            p->values.erase(k);
        return false;
    }
    // pg: CopySnapshotToCurrentSaveData (r031_snapshots.md 4.4): the run state (level, wins,
    // cleared round, coins, XP, player level) returns to the snapshot taken before the match.
    const Value* wallet=vm->get(p,"CurrentCoins");
    const std::int64_t coinsBefore=wallet ? integer(*wallet) : 0;
    for (auto [slot,field]:{std::pair<const char*,const char*>{"@rsGameLevel","CurrentGameLevel"},
                            {"@rsLevelWinCount","CurrentLevelWinCount"},
                            {"@rsClearedRound","ClearedRound"},
                            {"@rsCoins","CurrentCoins"},
                            {"@rsTotalXP","CurrentTotalXP"},
                            {"@rsPlayerLevel","CurrentPlayerLevel"}}) {
        auto it=p->values.find(slot);
        if (it==p->values.end() || it->second.kind==Kind::unknown) continue;
        Value v=it->second; v.name=field; p->values[field]=std::move(v);
    }
    // OnCoinChanged(OldCoin, NewCoin) only on a change, OnXPChanged(XP).
    if (auto it=p->values.find("OnCoinChanged"); it!=p->values.end()) {
        Value a=makeInt(coinsBefore), b=makeInt(integer(*vm->get(p,"CurrentCoins")));
        const Value d=it->second;
        if (integer(a)!=integer(b)) vm->broadcast(d,{&a,&b});
    }
    if (auto it=p->values.find("OnXPChanged"); it!=p->values.end()) {
        Value v=makeInt(integer(*vm->get(p,"CurrentTotalXP")));
        const Value d=it->second;
        vm->broadcast(d,{&v});
    }
    if (vm->trace) {
        const Value* lv=vm->get(p,"CurrentGameLevel");
        const Value* rd=vm->get(p,"CurrentRound");
        const Value* cl=vm->get(p,"ClearedRound");
        const Value* co=vm->get(p,"CurrentCoins");
        vm->trace("progress restored from search snapshot: level "+std::to_string(lv ? integer(*lv) : 0)+
                  ", round "+std::to_string(rd ? integer(*rd) : 0)+", cleared "+std::to_string(cl ? integer(*cl) : 0)+
                  ", coins "+std::to_string(co ? integer(*co) : 0));
    }
    return true;
}

// BCS_SearchModeSubsystem.ResumeFromSave (0x144E1E0B0): restore the search from the snapshot,
// start the search phase with bResumedFromSave set (so StartFromWin does not advance the cleared
// round again), restore the drinkers' alcohol and the search count. The soul/key point layout is
// rebuilt by the usual StartFromWin ability.
bool MainGame::resumeSearchFromSnapshot() {
    if (!vm) return false;
    Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"));
    auto flag=[p](const char* n) { auto it=p->values.find(n); return it!=p->values.end() && truth(it->second); };
    auto num=[p](const char* n,std::int64_t def) { auto it=p->values.find(n); return it!=p->values.end() ? integer(it->second) : def; };
    if (!flag("@retrySnapshotValid")) return false;
    const bool win=flag("@rsWin");
    // ResumeFromSave 0x144E1E0B0: CurrentRound = ClearedRound + (bWin ? 0 : 1).
    set(p,"CurrentRound",makeInt(num("ClearedRound",0)+(win ? 0 : 1)));
    const std::int64_t can=num("@rsCanSearch",1), max=num("@rsMaxSearch",1);
    const std::int64_t playerAlcohol=num("@rsPlayerAlcohol",0), famAlcohol=num("@rsFamAlcohol",0);
    const bool bar=flag("@rsBarDrink");
    Instance* s=searchSubsystem();
    set(s,"@resumingSearch",makeBool(true));
    set(s,"@famRoomDocumentsRead",makeBool(flag("@rsFamRoomDocumentsRead"))); // polish: SearchState.bFamRoomDocumentsRead
    startSearch(win,false);
    s->values.erase("@resumingSearch");
    const std::int64_t oldCan=integer(*vm->get(s,"CurrentCanSearchCount"));
    set(s,"CurrentCanSearchCount",makeInt(can));
    set(s,"MaxSearchCount",makeInt(max));
    set(s,"bBarDrinkUsed",makeBool(bar));
    if (oldCan!=can) {
        Value a=makeInt(oldCan), b=makeInt(can);
        const Value d=*vm->get(s,"OnSearchCountChanged");
        vm->broadcast(d,{&a,&b});
    }
    Instance* main=vm->wrap(std::string("BCS_MainGameSubsystem"));
    auto restore=[&](const char* slot,std::int64_t value) {
        Instance* d=vm->instance(*vm->get(main,slot));
        Instance* status=d ? vm->instance(*vm->get(d,"DrinkerStatus")) : nullptr;
        if (status) invoke(*vm,status,"BCS_DrinkerStatusComponent.SetCurrentAlcohol",{makeInt(value),makeBool(false)});
    };
    restore("Player",playerAlcohol);
    restore("Bartender",famAlcohol);
    set(s,"@resumedFromSave",makeBool(true));
    p->values.erase("@retryFromSearch");
    p->values.erase("@retrySnapshotValid");
    for (const char* k:{"@rsSoulAssignments","@rsRabbitAssignments","@rsRabbitSpotName","@rsRabbitSpot","@rsFamRoomDocumentsRead"})
        p->values.erase(k);
    playerControl=true;
    if (win) searchLook();
    if (vm->trace) vm->trace("search resumed from snapshot: win "+std::to_string(win ? 1 : 0)+
                             " count "+std::to_string(can)+" player alcohol "+std::to_string(playerAlcohol)+
                             " fam alcohol "+std::to_string(famAlcohol));
    return true;
}
}

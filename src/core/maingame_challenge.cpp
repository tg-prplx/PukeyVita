// The challenge mode "99 in Hell" (R087): the last level of the rule, unlocked by an ending and kept in a
// save slot of its own. Read from x64: slots 0x144E13420, new game 0x144E0E010 -> 0x144E0E970, continue
// 0x144E0DF20, game over 0x144E65FD0, round of the match 0x144E06A30, skipping rounds 0x144E08170/0x144E13590.
#include "core/maingame.hpp"
#include <algorithm>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
using pv::io::Kind;
namespace {
const char* const progressName="BCS_PlayerProgressSubsystem.";
bool known(const Value* v) { return v && v->kind!=Kind::unknown; }
std::int64_t whole(Machine& m,Instance* i,const char* n,std::int64_t otherwise=0) {
    const Value* v=i ? m.get(i,n) : nullptr;
    return known(v) ? integer(*v) : otherwise;
}
void set(Instance* i,const char* n,Value v) { v.name=n; i->values[n]=std::move(v); }
}

Instance* MainGame::progressSubsystem() const { return vm->wrap(std::string("BCS_PlayerProgressSubsystem")); }

// IsInChallengeMode (0x144E0C540): the last of the rule's levels is being played.
bool MainGame::challengeMode() {
    Instance* rule=mainRule();
    const Value* levels=rule ? vm->get(rule,"GameLevelDatas") : nullptr;
    const std::int64_t n=levels ? std::int64_t(levels->items.size()) : 0;
    return n>1 && whole(*vm,progressSubsystem(),"CurrentGameLevel",1)==n;
}
bool MainGame::endingAchieved(std::int64_t id) {
    const Value* list=vm->get(progressSubsystem(),"AchievedEndingIDs");
    if (list) for (auto& e:list->items) if (integer(e)==id) return true;
    return false;
}

void MainGame::attachChallenge() {
    Machine& m=*vm;
    auto unlocked=[this] {
        Instance* rule=mainRule();
        return rule && endingAchieved(whole(*vm,rule,"ChallengeUnlockEndingID",10));
    };
    auto levelData=[this]() -> Instance* {
        Instance* rule=mainRule();
        const Value* levels=rule ? vm->get(rule,"GameLevelDatas") : nullptr;
        return levels && !levels->items.empty() ? vm->instance(Value(levels->items.back())) : nullptr;
    };
    // The run of a new challenge (0x144E0E970): level 1 without XP, Hard, the coins of the rule.
    auto base=m.natives[std::string(progressName)+"ResetProgressForNewGame"];
    auto newRun=[this,base](Call& c) {
        Instance* p=progressSubsystem();
        Instance* rule=mainRule();
        for (const char* n:{"@retryFromSearch","@retrySnapshotValid","@lastSearchValid","@battleRestored",
                            "@famInRoom","@famRoomMorningTalk","@challengeContinue"}) p->values.erase(n);
        vm->wrap(std::string("BCS_MainGameSubsystem"))->values.erase("@startBonus");
        set(p,"CurrentTotalXP",makeInt(0));
        set(p,"@Difficulty",makeInt(1));
        if (base) base(c);
        set(p,"CurrentCoins",makeInt(whole(*vm,rule,"ChallengeInitialCoins",300)));
        set(p,"@coins",makeBool(true));
        set(p,"@famWon",makeBool(true));
        const Value* levels=rule ? vm->get(rule,"GameLevelDatas") : nullptr;
        set(p,"CurrentGameLevel",makeInt(levels ? std::int64_t(levels->items.size()) : 1));
        set(p,"@levelChanged",makeBool(true));
        for (const char* n:{"ChallengeMaxStartedInternalLevel","ChallengeBattleRound","ChallengeBGMGameLevel"}) set(p,n,makeInt(0));
        set(p,"bChallengeBattleUsesLevel4",makeBool(false));
        if (vm->trace) vm->trace("challenge: new run");
        c.result=makeBool(true);
    };
    m.natives[std::string(progressName)+"ResetProgressForNewGame"]=[this,base,newRun](Call& c) {
        if (challengeSlot) newRun(c);
        else if (base) {
            Instance* p=progressSubsystem();
            const bool again=whole(*vm,p,"@retryFromSearch")!=0;
            base(c);
            if (again) return;
            for (const char* n:{"@famInRoom","@famRoomMorningTalk"}) p->values.erase(n);          // 0x144E08AE0
            vm->wrap(std::string("BCS_MainGameSubsystem"))->values.erase("@startBonus");
        }
    };
    auto native=[&m,this](const char* n,std::function<Value()> f) {
        m.natives[std::string(progressName)+n]=[f](Call& c) { c.result=f(); };
    };
    native("IsInChallengeMode",[this] { return makeBool(challengeMode()); });
    native("IsChallengeUnlocked",[unlocked] { return makeBool(unlocked()); });
    native("IsChallengeNew",[this,unlocked] { return makeBool(unlocked() && !whole(*vm,progressSubsystem(),"bHasPressedChallengeButton")); });
    native("IsChallengeSlotActive",[this] { return makeBool(challengeSlot); });
    native("DoesChallengeSaveExist",[this] { return makeBool(saveExists(true)); });
    native("MarkChallengeSeen",[this,unlocked] {
        if (!unlocked()) return makeBool(false);
        set(progressSubsystem(),"bHasPressedChallengeButton",makeBool(true));
        if (challengeSlot) saveShared();
        else autosave(false);
        return makeBool(true);
    });
    auto start=[this,unlocked] {
        if (!unlocked() || saveBusy) return makeBool(false);
        saveSwitch(true,false);
        Value r;
        std::vector<Value*> none;
        const std::string key=std::string(progressName)+"ResetProgressForNewGame";
        Call c{*vm,progressSubsystem(),none,r,"ResetProgressForNewGame",&key};
        vm->natives[key](c);
        autosave(false);
        return makeBool(true);
    };
    native("StartChallengeFromTitle",start);
    native("PrepareChallengeNewGameFromTitle",start);
    native("PrepareChallengeContinueFromTitle",[this,unlocked] {
        if (!unlocked() || saveBusy || !saveExists(true)) return makeBool(false);
        if (!saveSwitch(true,true) || !challengeMode()) { saveSwitch(false,true); return makeBool(false); }
        set(progressSubsystem(),"@challengeContinue",makeBool(true));
        return makeBool(true);
    });
    native("GetChallengeStartMapOptions",[this] {
        return makeString(whole(*vm,progressSubsystem(),"@challengeContinue") ? "From=Continue?" : "");
    });
    // GetChallengeContinueLabel (0x144E0A4C0): the round the saved run stands at.
    native("GetChallengeContinueLabel",[this] {
        Value t;
        t.kind=Kind::text;
        t.type="DA_LocalizeTextData_UI";
        t.s="SYS_05BTN_TTL_010";
        std::int64_t wins=whole(*vm,progressSubsystem(),"CurrentLevelWinCount");
        if (!challengeSlot && !savedChallengeWins(wins)) return t;
        t.s="SYS_05BTN_TURN_010";
        Value name=makeString("0"), type=makeInt(0), number=makeInt(wins+1), entry, args, text;
        name.name="ArgumentName"; type.name="ArgumentValueType"; number.name="ArgumentValueInt";
        entry.kind=Kind::structure;
        entry.items={name,type,number};
        args.kind=Kind::array;
        args.items={entry};
        text.kind=Kind::text;
        text.type="@format";
        text.items={t,args};
        localized(vm->objects,text,vm->language,text.s);
        return text;
    });
    // The normal game leaves the slot of the challenge first (0x144E0E300, 0x144E13350).
    for (const char* n:{"PrepareNormalContinueFromTitle","StartNewGameWithDifficulty"}) {
        auto before=m.natives[std::string(progressName)+n];
        m.natives[std::string(progressName)+n]=[this,before](Call& c) {
            if (challengeSlot && !saveBusy) saveSwitch(false,true);
            if (before) before(c);
        };
    }
    auto options=m.natives["BCS_GrowthScreenWidget.GetRetryOpenLevelOptions"];
    m.natives["BCS_GrowthScreenWidget.GetRetryOpenLevelOptions"]=[this,options](Call& c) {
        if (challengeSlot) c.result=makeString("");
        else options(c);
    };
    m.natives["BCS_GrowthScreenWidget.SetupChallengeGameOver"]=[this](Call& c) {
        c.result=makeBool(challengeSlot);
        if (!challengeSlot || !c.self) return;
        set(c.self,"bChallengeChoiceOnly",makeBool(true));
        Value r;
        std::vector<Value*> none;
        const std::string key=std::string(progressName)+"ResetProgressForNewGame";
        Call reset{*vm,progressSubsystem(),none,r,"ResetProgressForNewGame",&key};
        vm->natives[key](reset);
        autosave(false);
    };

    // ---- skipping rounds for coins -------------------------------------------------------------
    // CanAdvanceChallengeRounds: an option of the level with that count (the constructor 0x144DE6870 gives
    // 5 for 400 and 10 for 800), enough coins and a round left to play. The price, or -1.
    auto price=[this,levelData](std::int64_t count) -> std::int64_t {
        Instance* level=challengeMode() ? levelData() : nullptr;
        if (!level) return -1;
        std::int64_t cost=count==5 ? 400 : count==10 ? 800 : -1;
        if (const Value* list=vm->get(level,"ChallengeSkipOptions"); known(list)) {
            cost=-1;
            for (auto& e:list->items) if (known(e.field("SkipCount")) && integer(*e.field("SkipCount"))==count)
                cost=known(e.field("Cost")) ? integer(*e.field("Cost")) : 0;
        }
        const Value* until=vm->get(level,"AdvanceCondition");
        const Value* enabled=until ? until->field("bEnabled") : nullptr;
        const Value* wins=until ? until->field("RequiredLevelWinCount") : nullptr;
        Instance* p=progressSubsystem();
        if (cost<0 || !known(enabled) || !truth(*enabled) || cost>whole(*vm,p,"CurrentCoins")) return -1;
        return whole(*vm,p,"CurrentLevelWinCount")+1+count<=(known(wins) ? integer(*wins) : 0) ? cost : -1;
    };
    chobiConditions["BCS_ChobiCondition_ChallengeMode"]=[this](int) { return challengeMode(); };
    chobiConditions["BCS_ChobiCondition_ChallengeCanAdvance5"]=[price](int) { return price(5)>=0; };
    chobiConditions["BCS_ChobiCondition_ChallengeCanAdvance10"]=[price](int) { return price(10)>=0; };
    chobiConditions["BCS_ChobiCondition_ChallengeBGMLevel"]=[this](int object) {
        const Value* op=vm->objects.property(object,"Op");
        const Value* value=vm->objects.property(object,"Value");
        const std::int64_t a=challengeMode() ? whole(*vm,progressSubsystem(),"ChallengeBGMGameLevel") : 0, b=known(value) ? integer(*value) : 0;
        switch (known(op) ? integer(*op) : 0) {
        case 0: return a==b;
        case 1: return a!=b;
        case 2: return a<b;
        case 3: return a<=b;
        case 4: return a>b;
        default: return a>=b;
        }
    };
    chobiCommands["BCS_ChobiCommand_AdvanceChallengeRounds"]=[this,price](int object) {
        const Value* v=vm->objects.property(object,"Count");
        const std::int64_t count=known(v) ? integer(*v) : 1, cost=price(count);
        if (vm->trace) vm->trace("challenge: skip "+std::to_string(count)+" rounds for "+std::to_string(cost));
        if (cost<0) return;
        Instance* p=progressSubsystem();
        auto pay=vm->natives.find(std::string(progressName)+"AddCoin");
        if (pay!=vm->natives.end()) {
            Value amount=makeInt(-cost), r;
            std::vector<Value*> args{&amount};
            Call c{*vm,p,args,r,"AddCoin",&pay->first};
            pay->second(c);
        } else set(p,"CurrentCoins",makeInt(whole(*vm,p,"CurrentCoins")-cost));
        set(p,"CurrentLevelWinCount",makeInt(whole(*vm,p,"CurrentLevelWinCount")+count));
        endChallengeRound();
        autosave();
    };

    if (chobi) {
        chobi->challengeMode=[this] { return challengeMode(); };
        chobi->paintingSeen=[this] { refreshPaintings(); };
    }
    // No keys in the challenge (0x144E2E240).
    for (const char* n:{"GrantKeyItem","ReturnKeyItemOnCurrentWin"}) {
        auto before=m.natives[std::string("BCS_SoulSubsystem.")+n];
        m.natives[std::string("BCS_SoulSubsystem.")+n]=[this,before](Call& c) {
            if (challengeMode()) c.result=makeBool(false);
            else if (before) before(c);
        };
    }
}

// The match of a round (0x144E06A30): the first round of every new internal level is played by the Fam
// of level 4, with her music.
void MainGame::startChallengeRound() {
    if (!challengeMode()) return;
    Instance* p=progressSubsystem();
    Instance* rule=mainRule();
    const std::int64_t round=whole(*vm,p,"CurrentLevelWinCount")+1;
    if (whole(*vm,p,"ChallengeBattleRound")==round) return;
    const Value* levels=vm->get(rule,"GameLevelDatas");
    Instance* level=levels && !levels->items.empty() ? vm->instance(Value(levels->items.back())) : nullptr;
    const Value* rounds=level ? vm->get(level,"Rounds") : nullptr;
    std::int64_t internal=0;
    if (rounds && !rounds->items.empty()) {
        const Value* v=rounds->items[std::size_t(std::min<std::int64_t>(round,std::int64_t(rounds->items.size()))-1)].field("InternalLevel");
        internal=known(v) ? integer(*v) : 0;
    }
    const std::int64_t most=whole(*vm,p,"ChallengeMaxStartedInternalLevel");
    const bool level4=internal>=2 && internal>most;
    set(p,"ChallengeMaxStartedInternalLevel",makeInt(std::max(most,internal)));
    set(p,"ChallengeBattleRound",makeInt(round));
    set(p,"bChallengeBattleUsesLevel4",makeBool(level4));
    if (vm->trace) vm->trace("challenge: round "+std::to_string(round)+", internal level "+std::to_string(internal)+(level4 ? ", Fam of level 4" : ""));
}
void MainGame::endChallengeRound() {
    Instance* p=progressSubsystem();
    set(p,"ChallengeBattleRound",makeInt(0));
    set(p,"bChallengeBattleUsesLevel4",makeBool(false));
}

// ---- the paintings of the search (0x144E1C1B0) --------------------------------------------------------
// They are uncovered one after another: the one in Fam's room, then the toilet's, then the bar's, each
// when the one before it was looked at. In the challenge and once ending 7 is known all of them are there.
// A covered one cannot be checked and shows HiddenPaintingMaterial in place of its picture.
void MainGame::refreshPaintings() {
    static const struct { int spot; const char* before; } order[]={{32,nullptr},{19,"FamRoomPainting"},{31,"ToiletPainting"}};
    coveredPaintings.clear();
    const Value* seen=vm->get(progressSubsystem(),"SeenPaintingIDs");
    const bool all=challengeMode() || endingAchieved(7);
    for (auto& painting:order) {
        bool open=all || !painting.before;
        if (!open && seen) for (auto& e:seen->items) open|=e.s==painting.before;
        for (Instance* a:actors) {
            if (a->destroyed || !vm->isA(a,"BCS_InteractObject") || whole(*vm,a,"InteractPointID")!=painting.spot) continue;
            a->values["@enabled"]=makeBool(open && a->values.count("@pointActive"));
            if (vm->trace) vm->trace("painting "+std::to_string(painting.spot)+(open ? " open" : " covered"));
            double at[3];
            if (open || !actorLocation(a,at)) continue;
            if (vm->trace) vm->trace("painting at "+std::to_string(int(at[0]))+" "+std::to_string(int(at[1]))+" "+std::to_string(int(at[2])));
            Instance* data=pointAsset(painting.spot);
            const Value* blank=data ? vm->get(data,"HiddenPaintingMaterial") : nullptr;
            const Value* pictures=data ? vm->get(data,"HiddenPaintingSourceMaterials") : nullptr;
            CoveredPainting c;
            c.material=blank ? vm->resolve(*blank) : -1;
            if (pictures) for (auto& e:pictures->items) if (const int id=vm->resolve(e); id>=0) c.pictures.insert(id);
            std::copy(at,at+3,c.at);
            if (c.material>=0 && !c.pictures.empty()) coveredPaintings.push_back(std::move(c));
        }
    }
    ++paintingsVersion;
}
}
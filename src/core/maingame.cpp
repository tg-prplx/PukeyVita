#include "core/maingame.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>
#include <set>

namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void collect(const Value& v,std::vector<std::string>& out) {
    if (v.name=="ParentTags") return;
    if (v.kind==pv::io::Kind::name && !v.s.empty() && v.s!="None") out.push_back(v.s);
    for (auto& i:v.items) collect(i,out);
}
std::string first(const Value& v) { auto t=tagNames(v); return t.empty() ? std::string() : t.front(); }
// GameplayAbilitySpecHandle{Handle}: the index of the activation record plus one.
Value handleValue(int h) {
    Value v;
    v.kind=pv::io::Kind::structure;
    v.type="GameplayAbilitySpecHandle";
    Value f=makeInt(h);
    f.name="Handle";
    v.items.push_back(f);
    return v;
}
int handleOf(const Value& v) { const Value* f=v.field("Handle"); return int(f ? integer(*f) : integer(v)); }
}
std::vector<std::string> tagNames(const Value& v) { std::vector<std::string> out; collect(v,out); return out; }

Instance* MainGame::make(int object,int classObject,const std::string& cls) {
    auto i=std::make_unique<Instance>();
    i->object=object;
    i->classObject=classObject;
    i->cls=cls;
    ++made;
    owned.push_back(std::move(i));
    return owned.back().get();
}
std::string MainGame::counts() const {
    std::size_t gone=0, props=0;
    std::map<std::string,int> classes;
    for (Instance* a:actors) if (a->destroyed) { ++gone; ++classes[a->cls]; }
    for (auto& i:owned) props+=i->values.size();
    std::string s="owned "+std::to_string(owned.size())+" values "+std::to_string(props)+" actors "+std::to_string(actors.size())+
        " destroyed "+std::to_string(gone)+" abilities "+std::to_string(abilities.size())+" pending "+std::to_string(pending.size())+
        " watches "+std::to_string(watches.size())+" timelines "+std::to_string(timelines.size())+" famObjects "+std::to_string(famObjects.size());
    for (auto& [c,n]:classes) if (n>10) s+=" "+c+" x"+std::to_string(n);
    std::map<std::string,std::pair<int,std::size_t>> kept;
    for (auto& i:owned) { auto& k=kept[i->cls]; ++k.first; k.second+=i->values.size(); }
    for (auto& [c,n]:kept) if (n.first>40) s+="\n  kept "+c+" x"+std::to_string(n.first)+" values "+std::to_string(n.second);
    std::map<std::string,int> waits;
    for (auto& w:watches) ++waits[(w.delegate.instance ? w.delegate.instance->cls : "none")+"."+w.delegate.s+" "+w.tag];
    for (auto& [c,n]:waits) s+="\n  watch "+c+" x"+std::to_string(n);
    return s;
}
std::uint32_t MainGame::random(std::uint32_t n) { return n ? vm->random()%n : 0; }

// ---- Gameplay tags and events -------------------------------------------------------------
// A query matches an owned tag or any of its children (A.B matches A.B.C).
bool MainGame::hasTag(const std::string& q) const {
    if (q.empty()) return false;
    for (auto& [t,n]:tags) if (n>0 && (t==q || (t.size()>q.size() && !t.compare(0,q.size(),q) && t[q.size()]=='.'))) return true;
    return false;
}
void MainGame::addTag(const std::string& tag) {
    if (tag.empty()) return;
    const int n=++tags[tag];
    if (vm->trace) vm->trace("tag + "+tag);
    for (auto w:std::vector<Watch>(watches)) if (w.tag==tag && w.delegate.instance && !w.delegate.instance->destroyed)
        if (const Function* f=vm->find(w.delegate.instance->classObject,w.delegate.s)) {
            Value t; t.kind=pv::io::Kind::structure; t.type="GameplayTag";
            Value nm=makeString(tag); nm.kind=pv::io::Kind::name; nm.name="TagName"; t.items.push_back(nm);
            Value count=makeInt(n);
            std::vector<Value*> args{&t,&count};
            Value r;
            vm->call(w.delegate.instance,*f,args,&r);
        }
}
void MainGame::removeTag(const std::string& tag) {
    auto it=tags.find(tag);
    if (it==tags.end() || it->second<=0) return;
    const int n=--it->second;
    if (vm->trace) vm->trace("tag - "+tag);
    for (auto w:std::vector<Watch>(watches)) if (w.tag==tag && w.delegate.instance && !w.delegate.instance->destroyed)
        if (const Function* f=vm->find(w.delegate.instance->classObject,w.delegate.s)) {
            Value t; t.kind=pv::io::Kind::structure; t.type="GameplayTag";
            Value nm=makeString(tag); nm.kind=pv::io::Kind::name; nm.name="TagName"; t.items.push_back(nm);
            Value count=makeInt(n);
            std::vector<Value*> args{&t,&count};
            Value r;
            vm->call(w.delegate.instance,*f,args,&r);
        }
}
// Gameplay events reach the WaitGameplayEvent tasks waiting for the tag (exact match).
void MainGame::sendEvent(const std::string& tag,const Value& payload) {
    if (vm->trace) vm->trace("event "+tag);
    // Effects of a played trick card held for the end of its movie (ActiveSkills, R029).
    if (tag=="Bacchus.Event.Skill.Movie.End") {
        const auto held=std::move(afterSkillMovie);
        afterSkillMovie.clear();
        for (Instance* e:held) if (e && !e->destroyed) {
            if (vm->trace) { Instance* own=vm->instance(*vm->get(e,"Owner")); vm->trace("skill effect "+e->cls+" (after movie) owner "+(own ? own->cls : std::string("none"))); }
            vm->event(e,"Activate");
        }
    }
    for (auto& t:pending) if (t.task && t.ready && !t.open && t.gate==Gate::event && t.tag==tag) {
        t.open=true;
        t.from=now;
        if (!t.stages.empty()) t.stages.front().args={payload};
    }
}

// ---- Abilities ----------------------------------------------------------------------------
Instance* MainGame::directorAsc() { return vm->wrap(std::string("BCS_AbilitySystemComponent")); }
MainGame::Ability* MainGame::record(Instance* ability) {
    for (auto& a:abilities) if (a.self==ability) return &a;
    return nullptr;
}
// Each activation is a new instance over the class default object (its variables start from the
// defaults); ActivationOwnedTags of the class are owned while it runs (DECISIONS 47, replaces 44).
int MainGame::activate(int classObject,Instance* asc,const Value* eventData,std::int64_t level) {
    if (classObject<0) return 0;
    pv::watchdog::Scope activateScope("mg/activate");
    const auto& k=vm->objects.all[std::size_t(classObject)];
    vm->require(k.package);
    const int cdo=vm->objects.find(k.package,"Default__"+k.name);
    if (cdo<0) return 0;
    Ability a;
    a.self=make(cdo,classObject,k.name);
    a.asc=asc ? asc : directorAsc();
    a.active=true;
    a.level=level;
    if (const Value* t=vm->objects.property(cdo,"ActivationOwnedTags")) a.tags=tagNames(*t);
    abilities.push_back(a);
    const int handle=int(abilities.size());
    if (vm->trace) vm->trace("main game: activate "+k.name+" #"+std::to_string(handle));
    for (auto& t:a.tags) addTag(t);
    Instance* self=a.self;
    const bool fromEvent=vm->find(classObject,"K2_ActivateAbilityFromEvent")!=nullptr;
    if (fromEvent && (eventData || !vm->find(classObject,"K2_ActivateAbility"))) {
        Value data=eventData ? *eventData : Value{};
        vm->event(self,"K2_ActivateAbilityFromEvent",{data});
    } else vm->event(self,"K2_ActivateAbility");
    return handle;
}
// The end of a task undoes its tags, unless it was never activated or was made to keep them
// (bRemove/bRestore false). The tag watchers may add tasks, so nothing of the list is held here.
void MainGame::endTask(std::size_t index) {
    Task& t=pending[index];
    const bool undo=t.ready && !t.task->values.count("@keep");
    const auto added=t.addedTags, removed=t.removedTags;
    t.task=nullptr;
    if (!undo) return;
    for (auto& g:added) removeTag(g);
    for (auto& g:removed) addTag(g);
}
// EndAbility: owned tags removed, tasks of the ability end (AddGameplayTags undone), then the
// K2_OnEndAbility event.
void MainGame::end(Instance* ability,bool cancelled) {
    Ability* a=record(ability);
    if (!a || !a->active) return;
    a->active=false;
    const std::vector<std::string> own=a->tags;
    for (auto& t:own) removeTag(t);
    // The last task ends first (UGameplayAbility::EndAbility): a tag added and then removed by two
    // tasks of the ability is restored before the first one takes it away, so nothing is left.
    for (std::size_t k=pending.size();k-->0;) if (pending[k].task && pending[k].owner==ability) endTask(k);
    if (vm->trace) vm->trace("main game: end "+ability->cls+(cancelled ? " (cancelled)" : ""));
    vm->event(ability,"K2_OnEndAbility",{makeBool(cancelled)});
    // An ended per-execution instance is garbage in UE (NotifyAbilityEnded): delegates bound
    // to it and its latent actions no longer run.
    ability->destroyed=true;
}
void MainGame::clearAbilities(Instance* asc) {
    std::vector<Instance*> list;
    for (auto& a:abilities) if (a.active && a.asc==asc) list.push_back(a.self);
    for (Instance* a:list) end(a,true);
}
void MainGame::start() {
    const std::string pkg="/Game/Bacchus/Gameplay/MainGame/State/GA_MainGameState_Start";
    if (!vm->require(pkg)) return;
    activate(vm->objects.find(pkg,"GA_MainGameState_Start_C"),directorAsc());
}
// The world ends with its actors and world subsystems: abilities and their tasks stop without
// running their end events (UE destroys the ability system components), tags go away.
void MainGame::clearWorld() {
    for (auto& a:abilities) a.active=false;
    pending.clear();
    tags.clear();
    watches.clear();
    targetTasks.clear();
    boardGlow=BoardGlow{};
    afterSkillMovie.clear();
    selecting=false;
    focus=nullptr;
    searchFocus=nullptr;
    effects.clear();
    actors.clear();
    // fx (maingame_fx.cpp): screen effects, sublevels, spawned actors and animations end with the world.
    vignette=vignetteFrom=vignetteTo=0; vignetteTime=vignetteDuration=0;
    vignetteWeight=vignetteWeightFrom=vignetteWeightTo=0;
    screenDark=screenDarkFrom=screenDarkTo=0; screenDarkTime=screenDarkDuration=0;
    dof=dofFrom=dofTo=0; dofTime=dofDuration=0;
    radial=radialFrom=radialTo=0; radialTime=radialDuration=0;
    radialPulse=false; radialHoldLeft=0;
    radialCenterX=radialCenterY=0.5;
    drunkEnabled=false; drunkLevel=0;
    shakeTime=shakeDuration=shakeAmp=0; shakeKind=0;
    boardHidden=false; famVisible=true;
    boardMoved.clear(); boardPartsHidden.clear();
    books.clear(); shownBooks.clear(); turning.clear(); bookChanged=false;
    look=Look{}; lookOfLevel.clear();
    for (double& v:tickCamera) v=1e30;
    boardTilt=BoardTilt{}; boardPreview=BoardPreview{}; playerCount=PlayerCount{};
    sequence=Sequence{};
    actorScenes.clear();
    deathCall=deathText=nullptr;                        // the viewport is cleared by Game::enter
    subLevels.clear(); ++subLevelVersion;
    namedActors.clear();
    activeEffects.clear();
    removeCutIn();
    nega=NegaPulse{};
    famCount=FamCount{};
    playerAnimActive=false; playerAnimFrame=0; playerAnimTime=0;
    playerAnimWidget=nullptr; playerAnimMID=nullptr; playerAnimTex=-1;
    if (progressEndingWidget && screen) screen->removeFromViewport(*progressEndingWidget); // pg
    progressEndingWidget=nullptr;                       // pg
    progressGrowthWidget=nullptr;                       // pg: viewport is cleared by Game::enter
}
// StartGamePhase of the main game subsystem: OnStartGamePhase is broadcast, and BP_Drinker_Player
// gives its Start Game Ability Class (level FinishedOpening). Without a bound player (no level
// actors) the state machine starts directly as before (R031).
// The base StartGamePhase (x64 0x144DD6F20) ends the phase of every other game phase subsystem
// (virtual EndGamePhase) before OnStartGamePhase: the main game ends the search and back.
// GetCameraMode (x64 0x144DE74D0): the mode tags of the player's ability system give 2 WatchBoard,
// 3 BeforeStart, 1 Near, otherwise 0 Far (the override bytes +0x350..0x353 are not set by anything
// reached here). CDE_PlayerCamera activates the rig of the mode while the match phase runs
// (r035_camera.md): Far (0, 40, 170), Near (0, 2, 165), WatchBoard (60, -63, 175), BeforeStart as
// Far plus Roll -15 (CSV_PlayerCamera_MainGame.Rotator3dCameraVariable_0; its Variable wins over the
// Value +15 of Far_BeforeStart); FOV 70, yaw -90. Near/Far/BeforeStart blend smoothly in 0.5 s,
// WatchBoard pops in and out.
int MainGame::cameraModeNow() const {
    auto has=[this](const char* t) { auto it=tags.find(t); return it!=tags.end() && it->second>0; };
    if (has("Bacchus.MainGame.Camera.Mode.WatchBoard")) return 2;
    if (has("Bacchus.MainGame.Camera.Mode.BeforeStart")) return 3;
    if (has("Bacchus.MainGame.Camera.Mode.Near")) return 1;
    return 0;
}
void MainGame::cameraRig(double dt) {
    Instance* s=vm->wrap(std::string("BCS_MainGameSubsystem"));
    if (!s || !truth(*vm->get(s,"bIsGamePhase"))) { cameraMode=-1; cameraLength=0; cameraRoll=0; return; }
    static const double pose[4][3]={{0,40,170},{0,2,165},{60,-63,175},{0,40,170}};
    static const double rollPose[4]={0,0,0,-15};
    const int mode=cameraModeNow();
    double* p=chobi->player;
    if (mode!=cameraMode) {
        const bool pop=cameraMode<0 || mode==2 || cameraMode==2;
        if (vm->trace) vm->trace("camera rig "+std::to_string(mode));
        cameraMode=mode;
        for (int i=0;i<3;++i) { cameraFrom[i]=p[i]; cameraTo[i]=pose[mode][i]; }
        cameraRollFrom=cameraRoll;
        cameraRollTo=rollPose[mode];
        cameraTime=0;
        cameraLength=pop ? 0 : 0.5;
        p[3]=-90;
        chobi->playerEye=0; chobi->playerPitch=0; chobi->playerFov=70;
        if (pop) {
            for (int i=0;i<3;++i) p[i]=cameraTo[i];
            cameraRoll=cameraRollTo;
            chobi->playerMoved=true;
        }
    }
    if (cameraLength>0) {
        cameraTime+=dt;
        double t=std::min(1.0,cameraTime/cameraLength);
        t=t*t*(3-2*t);
        for (int i=0;i<3;++i) p[i]=cameraFrom[i]+(cameraTo[i]-cameraFrom[i])*t;
        cameraRoll=cameraRollFrom+(cameraRollTo-cameraRollFrom)*t;
        if (cameraTime>=cameraLength) cameraLength=0;
        chobi->playerMoved=true;
    }
}
// chobi.cpp handles BCS_ChobiCommand_StartMainGame with "if (EventScene) return true" and does not
// touch its header; make the loaded command objects behave as Start(EventScene) so the hook below
// receives the call (the active event-scene search identifies the event-scene branch).
void MainGame::patchEventSceneCommands() {
    if (!vm) return;
    auto& o=const_cast<pv::io::Objects&>(vm->objects);
    if (patchedObjects>o.all.size()) patchedObjects=0;
    for (std::size_t k=patchedObjects;k<o.all.size();++k) {
        auto& ob=o.all[k];
        if (ob.cls!="BCS_ChobiCommand_StartMainGame") continue;
        for (auto& v:ob.props) if (v.name=="EventScene" && truth(v)) {
            v=makeBool(false);
            v.name="EventScene";
            if (vm->trace) vm->trace("start main game command: EventScene adapted");
        }
    }
    patchedObjects=o.all.size();
}
bool MainGame::startPhase(Instance* s,bool eventScene) {
    if (!s) s=vm->wrap(std::string("BCS_MainGameSubsystem"));
    if (truth(*vm->get(s,"bIsGamePhase"))) return false;
    const bool mainGame=s->cls.find("MainGame")!=std::string::npos;
    if (mainGame) {
        // BCS_MainGameSubsystem::Start(bool) 0x144DF8260 writes bIsEventScene (+0x458);
        // Start(false) runs the full StartGamePhase, Start(true) initializes the progress director
        // and only starts the base phase (OnStartGamePhase), so GA_MainGameState_Start takes
        // Run By Event() and the match states are not entered (CS_EVENT_000_01).
        s->values["bIsEventScene"]=makeBool(eventScene);
        if (eventScene) {
            Value advanced=makeBool(false);
            advanced.name="bLevelAdvancedOnThisStart";
            s->values["bLevelAdvancedOnThisStart"]=std::move(advanced);
            s->values.erase("@prevFamAlcoholMax");
            if (Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"))) {
                auto it=vm->natives.find("BCS_PlayerProgressSubsystem.RequestCreateInitialSaveData");
                if (it!=vm->natives.end()) {
                    std::vector<Value*> none;
                    Value result;
                    const std::string key=it->first;
                    Call c{*vm,p,none,result,"RequestCreateInitialSaveData",&key};
                    it->second(c);
                }
            }
        } else {
            progressStartMainGame(s);      // pg: TryAdvanceGameLevelOnRoundStart (x64 0x144DF8498)
            soulStartRound();              // x64 0x144DF8AB1
        }
    }
    s->values["bIsGamePhase"]=makeBool(true);
    for (const char* other:{"BCS_MainGameSubsystem","BCS_SearchModeSubsystem"}) {
        Instance* o=vm->wrap(std::string(other));
        if (o && o!=s) endPhase(o);
    }
    const std::size_t before=abilities.size();
    if (vm->trace) vm->trace("game phase start "+s->cls+(eventScene ? " (event scene)" : ""));
    // The match camera (r035_camera.md, DECISIONS 87): rig CR_FirstPerson_MainGame_Near of
    // CA_PlayerCamera on BP_Drinker_Player at (0, -20, 170), yaw -90, offsets (0, 50, 10) and
    // (0, -28, -15) in world space -> camera (0, 2, 165), pitch 0, horizontal FOV 70 (also stated by the
    // comments of CS_Search_BarDrink / CS_EVENT_000_01).
    if (mainGame) {
        double* p=chobi->player;
        p[0]=0; p[1]=2; p[2]=165; p[3]=-90;
        chobi->playerEye=0; chobi->playerPitch=0; chobi->playerFov=70;
        chobi->resetCamera();   // the match rig starts without the search offset (assumption)
        cameraRoll=0;
        cameraMode=-1;          // cameraRig pops to the rig of the mode tags
        chobi->playerMoved=true;
    }
    const Value d=*vm->get(s,"OnStartGamePhase");
    vm->broadcast(d);
    if (abilities.size()==before && mainGame && !eventScene) {
        if (vm->trace) vm->trace("game phase: no start ability bound, starting GA_MainGameState_Start");
        start();
    }
    return true;
}
// Base EndGamePhase (0x144DD6EF0): clears the flag and broadcasts OnEndGamePhase. The search
// subsystem switches its interact objects off first (0x144E18AF7).
bool MainGame::endPhase(Instance* s) {
    if (!s || !truth(*vm->get(s,"bIsGamePhase"))) return false;
    if (s->cls.find("SearchMode")!=std::string::npos) endSearch();
    else if (!truth(*vm->get(s,"bIsEventScene"))) soulEndRound();
    s->values["bIsGamePhase"]=makeBool(false);
    if (vm->trace) vm->trace("game phase end "+s->cls);
    const Value d=*vm->get(s,"OnEndGamePhase");
    vm->broadcast(d);
    // BP_MainGameDirector_C.OnEndMainGame: AbilitySystem.ClearAllAbilities. The director is not a
    // level actor here, so its handler runs from here; the state of a finished round (BustBartender
    // has no EndAbility after the script) otherwise keeps its Camera.Mode.Near for all later rounds.
    if (s->cls.find("SearchMode")==std::string::npos) clearAbilities(directorAsc());
    return true;
}

// ---- Ability tasks ------------------------------------------------------------------------
MainGame::Task* MainGame::taskOf(Instance* t) {
    for (auto& p:pending) if (p.task==t) return &p;
    return nullptr;
}
// Task factories (static UFUNCTIONs of AbilityTask classes, first parameter the owning ability):
// a task object is returned; the ability binds its delegates, then calls ReadyForActivation.
// Durations of the Fam animation and movie tasks are assumptions (no Fam on screen yet).
bool MainGame::task(Call& c) {
    if (!c.key) return false;
    const std::string& key=*c.key;
    const auto dot=key.find('.');
    if (dot==std::string::npos) return false;
    // Every native call without its own handler comes here: remember the classes that are not tasks.
    if (taskVersion!=vm->packageVersion()) { notTasks.clear(); taskVersion=vm->packageVersion(); }
    const std::uint64_t clsKey=pv::NameHash(std::string_view(key).substr(0,dot)).key();
    if (notTasks.find(clsKey)) return false;
    const std::string cls=key.substr(0,dot);
    bool isTask=false;
    for (std::string k=cls;!k.empty() && k!="-";) {
        if (k=="AbilityTask" || k=="GameplayTask") { isTask=true; break; }
        const auto* l=vm->objects.findClass(k);
        if (!l) break;
        k=l->super;
    }
    if (!isTask) { notTasks.put(clsKey,1); return false; }
    Task t;
    t.owner=arg(c,0).instance;
    // The search asks what lies before the player five times a second: the ended task serves again.
    if (cls=="AbilityTask_PerformTargeting") {
        Instance*& last=targetTasks[t.owner];
        if (last && !taskOf(last)) { last->values.clear(); last->frame.clear(); }
        else last=make(-1,-1,cls);
        t.task=last;
    } else t.task=make(-1,-1,cls);
    t.task->values["@function"]=makeString(c.name);
    auto stage=[&](double d,const char* name,std::vector<Value> a={}) { t.stages.push_back({d,name,std::move(a)}); };
    if (cls=="AbilityTask_WaitDelay") stage(number(arg(c,1)),"OnFinish");
    else if (cls=="GameplayTask_WaitDelay") stage(number(arg(c,1)),"OnFinish");   // TaskWaitDelay(Owner, Time, Priority)
    else if (cls=="BCS_AbilityTask_WaitDelayOrInput") stage(number(arg(c,1)),"OnFinish",{makeBool(false)});    // bWasInterrupted, see accept
    // WaitGameplayEvent(Owner, Tag, OptionalExternalTarget, OnlyTriggerOnce, OnlyMatchExact): without
    // OnlyTriggerOnce the task fires on every event until it or its ability ends.
    else if (cls=="AbilityTask_WaitGameplayEvent") { t.gate=Gate::event; t.tag=first(arg(c,1)); t.repeat=!truth(arg(c,3)); stage(0,"EventReceived"); }
    else if (cls=="AbilityTask_WaitGameplayTagRemoved") { t.gate=Gate::tagRemoved; t.tag=first(arg(c,1)); stage(0,"Removed"); }
    else if (cls=="BCS_AbilityTask_WaitAbilityEnd") { t.gate=Gate::abilityEnd; t.ability=arg(c,1).instance; stage(0,"OnEnded"); }
    // HasGameplayTag: one-shot branch on the tag at activation (OnHasTag or OnDoesNotHaveTag once,
    // then the task ends). Callers that need to wait for the tag to go away create
    // AbilityTask_WaitGameplayTagRemoved right after OnHasTag, as SelectTrickCard does. Keeping
    // every HasGameplayTag task alive for the whole ability made them pile up across several
    // trick cards in one turn: extra HasGameplayTag callbacks/CS_Trick_Check movies, the built
    // widget stack and abilities then froze the match (seen in the 3600 s matrix).
    else if (cls=="BCS_AbilityTask_HasGameplayTag") { t.tag=first(arg(c,1)); stage(0,"@hasTag"); }
    else if (cls=="BCS_AbilityTask_AddGameplayTags") { t.addedTags=tagNames(arg(c,1)); if (!truth(arg(c,2))) t.task->values["@keep"]=makeBool(true); }
    else if (cls=="BCS_AbilityTask_RemoveGameplayTags") { t.removedTags=tagNames(arg(c,1)); if (!truth(arg(c,2))) t.task->values["@keep"]=makeBool(true); }
    // PlayFamAnimaiton(Owner, Tag, DelayFrames): the same playback as the async action, its events
    // come from tickFam (0x144D43280, R087).
    else if (cls=="BCS_AbilityTask_PlayFamAnimation") {
        t.gate=Gate::forever;
        t.task->values["@animTag"]=makeString(first(arg(c,1)));
        t.task->values["@delayFrames"]=makeInt(std::max<std::int64_t>(0,integer(arg(c,2))));
    }
    else if (cls=="BCS_AbilityTask_PreOpenFamMovie") { t.task->values["@animTag"]=makeString(first(arg(c,1))); stage(0.1,"OnOpened"); }
    else if (cls=="BCS_AbilityTask_WaitNegaPulse") { t.gate=Gate::nega; t.until=now+std::max(0.0,number(arg(c,1))); stage(0,"OnFinished"); }     // TickTask 0x144D48840

    // WaitScriptFinished(Owner, ScriptInstance, MaxWaitSeconds): that script only, at once without one.
    else if (cls=="BCS_AbilityTask_WaitScriptFinished") {
        t.gate=Gate::script;
        t.ability=arg(c,1).instance;
        t.limit=number(arg(c,2));
        stage(0,"OnFinished");
    }
    // Next confirm input (coin flip result, r029_ga_effects.md 1.6): fired by MainGame::accept. // pg
    else if (cls=="BCS_AbilityTask_WaitNextInput") { t.gate=Gate::forever; stage(0,"OnNext"); }
    else if (cls=="BCS_AbilityTask_TimelineFloat" || cls=="BCS_AbilityTask_TimelineVector") {
        t.gate=Gate::forever;
        Value curve=arg(c,1);
        curve.name="@curve";
        t.task->values["@curve"]=std::move(curve);
    }
    // PlayCardUseAnim(Owner, Cards, SkillData, Material), TrickMovieFadeOut(Owner, Phase).
    else if (cls=="BCS_AbilityTask_PlayCardUseAnim" || cls=="BCS_AbilityTask_TrickMovieFadeOut") {
        t.gate=Gate::forever;
        const bool card=cls=="BCS_AbilityTask_PlayCardUseAnim";
        Value first=arg(c,1);
        first.name=card ? "@cards" : "@phase";
        t.task->values[first.name]=first;
        if (card) { Value item=arg(c,2); item.name="@card"; t.task->values["@card"]=std::move(item); }
    }
    else if (cls=="AbilityTask_PerformTargeting") {
        // The targeting request completes on the next frames; its result is the focused point
        // (TargetingSubsystem.GetTargetingResultsActors, maingame_search.cpp).
        Value h;
        h.kind=pv::io::Kind::structure;
        h.type="TargetingRequestHandle";
        Value f=makeInt(++targeting);
        f.name="Handle";
        h.items.push_back(f);
        stage(0.1,"OnTargetReady",{h});
    }
    else {
        const bool waits=cls.find("Wait")!=std::string::npos || c.name.find("Wait")!=std::string::npos;
        if (waits) t.gate=Gate::forever;
        stage(0.3,"@first");
    }
    if (vm->trace) vm->trace("task "+key+(t.gate==Gate::forever ? " (waits)" : ""));
    c.result=makeObject(t.task);
    pending.push_back(std::move(t));
    return true;
}
void MainGame::ready(Instance* task) {
    Task* t=taskOf(task);
    if (!t || t->ready) return;
    t->ready=true;
    t->from=now;
    const auto added=t->addedTags, removed=t->removedTags;
    const std::string cls=task->cls;
    t->until=t->limit>0 ? now+t->limit : t->until;
    for (auto& g:added) addTag(g);
    for (auto& g:removed) removeTag(g);
    if (cls=="BCS_AbilityTask_PlayFamAnimation") famActivate(task);
    else if (cls=="BCS_AbilityTask_PreOpenFamMovie") famPreopen(task);
    else if (cls.compare(0,24,"BCS_AbilityTask_Timeline")==0) curveTaskStart(task);
    else if (cls=="BCS_AbilityTask_PlayCardUseAnim") cardUseStart(task);
    else if (cls=="BCS_AbilityTask_TrickMovieFadeOut") { trickFadeOut(task->values["@phase"].s); fadeTasks.push_back(task); }
}
void MainGame::fire(Task& t,const Stage& s) {
    std::string name=s.delegate;
    if (name=="@hasTag") name=hasTag(t.tag) ? "OnHasTag" : "OnDoesNotHaveTag";
    if (name=="@first") {
        name.clear();
        for (const char* d:{"OnFinish","OnFinished","OnCompleted","OnComplete","OnSuccess","OnEnd","OnEnded"})
            if (t.task->values.count(d)) { name=d; break; }
    }
    auto it=t.task->values.find(name);
    if (it==t.task->values.end()) return;
    if (vm->trace) vm->trace("task "+t.task->cls+" "+name);
    std::vector<Value> args=s.args;
    std::vector<Value*> refs;
    for (auto& a:args) refs.push_back(&a);
    const Value delegate=it->second;
    vm->broadcast(delegate,refs);
}
// Tasks whose gate is open fire their stages in order; delays count from the previous stage.
void MainGame::tick(double dt) {
    pv::watchdog::Scope mainScope("update/mainGame");
    now+=dt;
    { pv::watchdog::Scope s("mg/patch"); patchEventSceneCommands(); }
    { pv::watchdog::Scope s("mg/camera"); cameraRig(dt); }
    preloadNext(dt);
    for (std::size_t k=0;k<pending.size();) {
        Task& t=pending[k];
        if (!t.task) { pending.erase(pending.begin()+std::ptrdiff_t(k)); continue; }
        if (!t.ready) { ++k; continue; }
        if (t.tagWatch) {
            const bool has=hasTag(t.tag);
            if (!t.tagInit) {
                t.tagInit=true;
                t.tagLast=has;
                Task copy=t;
                fire(copy,Stage{0,has ? "OnHasTag" : "OnDoesNotHaveTag",{}});
            } else if (has!=t.tagLast) {
                t.tagLast=has;
                Task copy=t;
                fire(copy,Stage{0,has ? "OnHasTag" : "OnDoesNotHaveTag",{}});
            }
            ++k;
            continue;
        }
        if (!t.open) {
            bool open=false;
            switch (t.gate) {
            case Gate::none: open=true; break;
            case Gate::script: open=!t.ability || !chobi->alive(t.ability) || (t.limit>0 && now>=t.until); break;
            case Gate::nega: open=!negaPending() || now>=t.until; break;
            case Gate::abilityEnd: { const Ability* a=record(t.ability); open=!a || !a->active; break; }
            case Gate::tagRemoved: open=!hasTag(t.tag); break;
            default: break;
            }
            if (!open) { ++k; continue; }
            t.open=true;
            t.from=now;
        }
        if (t.next>=t.stages.size()) {
            // AddGameplayTags/RemoveGameplayTags stay until the ability ends (bRemove/bRestore),
            // other tasks are done.
            if ((!t.addedTags.empty() || !t.removedTags.empty()) && !t.task->values.count("@keep")) { ++k; continue; }
            pending.erase(pending.begin()+std::ptrdiff_t(k));
            continue;
        }
        if (now<t.from+t.stages[t.next].delay) { ++k; continue; }
        const Stage s=t.stages[t.next++];
        t.from=now;
        Task copy=t;
        if (t.repeat && t.next>=t.stages.size()) { t.next=0; t.open=false; ++k; }
        else if (t.next>=t.stages.size() && t.addedTags.empty() && t.removedTags.empty()) pending.erase(pending.begin()+std::ptrdiff_t(k));
        else ++k;
        {
            pv::watchdog::Scope fireScope("mg/fire");
            fire(copy,s);
        }
    }
    { pv::watchdog::Scope s("mg/search"); tickSearch(dt); }
    { pv::watchdog::Scope s("mg/progress"); progressTick(dt); }  // pg: PV_PG test driver (auto search)
    { pv::watchdog::Scope s("mg/timelines"); tickTimelines(dt); tickCurveTasks(dt); tickTrickFade(dt); dialogueShade(); tickApproachWidget(dt); tickLips(dt); tickLiquids(dt); }
    { pv::watchdog::Scope s("mg/fx"); tickFx(dt); }
    const bool moving=tickActorScenes(dt);
    { pv::watchdog::Scope s("mg/books"); bookChanged=tickFlipbooks() || focusLifted || moving; }
    { pv::watchdog::Scope s("mg/actors"); tickActors(dt); }
    { pv::watchdog::Scope s("mg/look"); tickLook(dt); }
}

// ---- Actors -------------------------------------------------------------------------------
Instance* MainGame::spawnActor(int classObject,bool finish) {
    if (classObject<0) return nullptr;
    pv::watchdog::Scope spawnScope("mg/spawn");
    const auto& k=vm->objects.all[std::size_t(classObject)];
    vm->require(k.package);
    const int cdo=vm->objects.find(k.package,"Default__"+k.name);
    Instance* a=make(cdo,classObject,k.name);
    createComponents(a,classObject);
    actors.push_back(a);
    if (vm->trace) vm->trace("spawn "+k.name);
    if (finish) finishSpawning(a);
    return a;
}
// Components of a spawned Blueprint actor (DECISIONS 70): an instance per SCS_Node of the
// SimpleConstructionScript of the class and of its Blueprint parents (parents first), over the
// node's ComponentTemplate (*_GEN_VARIABLE: its properties are the defaults), attached to the parent
// node's component (AttachParent), stored in the actor variable InternalVariableName; the root
// node's component is RootComponent. A TimelineComponent per TimelineTemplate of the class
// (Timelines), variable = template name without "_Template", over the template object.
// Level actors keep their saved component objects.
void MainGame::createComponents(Instance* a,int classObject) {
    const auto& o=vm->objects;
    std::vector<int> chain;
    for (int c=classObject;c>=0 && chain.size()<16;c=vm->super(c)) chain.insert(chain.begin(),c);
    std::map<std::string,Instance*> byName;
    for (int c:chain) {
        const Value* scsRef=o.property(c,"SimpleConstructionScript");
        const int scs=scsRef ? scsRef->object : -1;
        if (scs>=0) {
            const Value* all=o.property(scs,"AllNodes");
            const Value* root=o.property(scs,"RootNodes");
            std::map<int,Instance*> byNode;
            if (all) for (const auto& n:all->items) {
                if (n.object<0) continue;
                const Value* tmpl=o.property(n.object,"ComponentTemplate");
                const Value* var=o.property(n.object,"InternalVariableName");
                if (!tmpl || tmpl->object<0) continue;
                const auto& t=o.all[std::size_t(tmpl->object)];
                Instance* comp=make(tmpl->object,t.classObject,t.cls);
                comp->outer=a;
                byNode[n.object]=comp;
                const std::string name=var && !var->s.empty() ? var->s : t.name.substr(0,t.name.rfind("_GEN_VARIABLE"));
                byName[name]=comp;
                Value v=makeObject(comp);
                v.name=name;
                a->values[name]=v;
            }
            // Attachment: child nodes of each node; a root node of a child class may name its
            // parent component (ParentComponentOrVariableName) in a parent class.
            for (auto& [node,comp]:byNode) {
                if (const Value* kids=o.property(node,"ChildNodes")) for (const auto& kid:kids->items) {
                    auto it=byNode.find(kid.object);
                    if (it!=byNode.end()) { Value p=makeObject(comp); p.name="AttachParent"; it->second->values["AttachParent"]=p; }
                }
                const Value* parentName=o.property(node,"ParentComponentOrVariableName");
                if (parentName && !parentName->s.empty() && parentName->s!="None" && !comp->values.count("AttachParent")) {
                    auto it=byName.find(parentName->s);
                    if (it!=byName.end() && it->second!=comp) { Value p=makeObject(it->second); p.name="AttachParent"; comp->values["AttachParent"]=p; }
                }
            }
            if (root && !root->items.empty() && !a->values.count("RootComponent")) {
                auto it=byNode.find(root->items.front().object);
                if (it!=byNode.end()) { Value r=makeObject(it->second); r.name="RootComponent"; a->values["RootComponent"]=r; }
            }
        }
        if (const Value* tls=o.property(c,"Timelines")) for (const auto& tl:tls->items) {
            if (tl.object<0) continue;
            std::string name=o.all[std::size_t(tl.object)].name;
            if (name.size()>9 && name.compare(name.size()-9,9,"_Template")==0) name.resize(name.size()-9);
            Instance* comp=make(tl.object,-1,"TimelineComponent");
            comp->outer=a;
            Value v=makeObject(comp);
            v.name=name;
            a->values[name]=v;
        }
    }
    if (vm->trace && !byName.empty()) vm->trace("components of "+a->cls+": "+std::to_string(byName.size()));
}
void MainGame::finishSpawning(Instance* a) {
    if (!a || a->values.count("@spawned")) return;
    a->values["@spawned"]=makeBool(true);
    vm->event(a,"UserConstructionScript");
    vm->event(a,"ReceiveBeginPlay");
}
void MainGame::destroy(Instance* a) {
    if (!a || a->destroyed) return;
    if (focus==a) focus=nullptr;
    vm->event(a,"ReceiveDestroyed");
    a->destroyed=true;
    actors.erase(std::remove(actors.begin(),actors.end(),a),actors.end());
    if (vm->trace) vm->trace("destroy "+a->cls);
}
void MainGame::spawn(const std::vector<std::string>& packages) {
    actors.clear();
    const auto& all=vm->objects.all;
    for (std::size_t k=0;k<all.size();++k) {
        const auto& ob=all[k];
        // Actors of the Blueprints, and the flames of the candles (a native class, R083).
        if ((ob.classObject<0 && ob.cls!="PaperFlipbookActor") || ob.outer<0 || all[std::size_t(ob.outer)].cls!="Level") continue;
        if (std::find(packages.begin(),packages.end(),ob.package)==packages.end()) continue;
        actors.push_back(vm->wrap(int(k)));
    }
    setupMatch();
    // BeginPlay only for the actors of the main game and of the search (R033); props and rabbits
    // are findable but inert (DECISIONS 46).
    static const std::set<std::string> live{"BP_Board_C","BP_DrinkBoard_C","BP_Drinker_Player_C","BP_DrinkPlacementHandler_C",
                                            "BP_GrassPlacementHandler_C","BP_BT0000_C","BP_LPCandle_C",
                                            "BP_Player_Search_C","BP_InteractObjectReward_C"};
    for (Instance* a:std::vector<Instance*>(actors)) if (live.count(a->cls)) {
        if (vm->trace) vm->trace("actor begin play "+a->cls+" "+all[std::size_t(a->object)].name+
                                 (a->classObject>=0 ? " "+all[std::size_t(a->classObject)].package : std::string()));
        vm->event(a,"ReceiveBeginPlay");
    }
    for (Instance* a:actors) if (a->cls=="BP_LPCandle_C") turning.push_back(a);
    // Rabbits come out when a search gives them their places; before the first match there are none
    // in the bar (reference 07).
    for (Instance* a:actors) if (a->cls=="BP_InteractObject_Rabbit_C") {
        Value yes;
        yes.kind=Kind::boolean; yes.i=1; yes.name="bHidden";
        a->values["bHidden"]=yes;
        if (a->object>=0) hiddenActors.insert(a->object);
    }
    // The keys lie on their plates only while they are owned, in the match too (reference 14).
    if (std::any_of(actors.begin(),actors.end(),[](const Instance* a) { return a->cls=="BP_InteractObjectReward_C"; })) refreshKeyItems();
    if (vm->trace) vm->trace("actors "+std::to_string(actors.size()));
}

// The actors of a sublevel that has been loaded later: the figure of Fam in the search, flames, the
// box at the bar that tells the script of the player who came, the wall of the first night (R084).
void MainGame::spawnSubLevel(const std::string& package) {
    const auto& all=vm->objects.all;
    std::vector<int> found;
    for (std::size_t k=0;k<all.size();++k) {
        const auto& ob=all[k];
        if (ob.package!=package || ob.outer<0 || all[std::size_t(ob.outer)].cls!="Level") continue;
        if (ob.cls=="BP_LookPlayerCamera_C" || ob.cls=="PaperFlipbookActor" ||
            ob.cls=="BP_SendEventVolume_C" || ob.cls=="BP_Event000_PassageBlock_C") found.push_back(int(k));
    }
    for (int k:found) {
        Instance* a=vm->wrap(k);
        if (!a || std::find(actors.begin(),actors.end(),a)!=actors.end()) continue;
        actors.push_back(a);
        if (a->cls=="BP_LookPlayerCamera_C") turning.push_back(a);
        if (vm->trace) vm->trace("sublevel actor "+a->cls);
    }
}

// ---- Glass selection with the pad ---------------------------------------------------------
// The original moves a cursor over the glasses (BCS_ActorSelectionSubsystem, cursor-over and
// click events of BP_Glass). Here left/right move the focus between the glasses on the board
// in their order on screen and cross clicks the focused one (DECISIONS 47).
bool MainGame::move(int step) {
    if (searchMove(step)) return true;
    if (!selecting) return false;
    auto list=glasses();
    if (list.empty()) return false;
    std::size_t at=list.size();
    for (std::size_t k=0;k<list.size();++k) if (list[k]==focus) at=k;
    std::size_t next=at==list.size() ? list.size()/2 : std::size_t((std::int64_t(at)+step%std::int64_t(list.size())+std::int64_t(list.size()))%std::int64_t(list.size()));
    if (focus && focus!=list[next]) cursorOver(focus,false);
    focus=list[next];
    if (vm->trace) vm->trace("focus glass "+std::to_string(next));
    cursorOver(focus,true);
    return true;
}
void MainGame::cursorOver(Instance* actor,bool on) {
    if (!actor || actor->destroyed) return;
    vm->event(actor,on ? "ReceiveActorBeginCursorOver" : "ReceiveActorEndCursorOver");
    const auto bound=actor->values.find(on ? "OnBeginCursorOver" : "OnEndCursorOver");
    if (bound==actor->values.end() || bound->second.items.empty()) return;
    const Value handlers=bound->second;
    Value touched=makeObject(actor);
    vm->broadcast(handlers,{&touched});
}
void MainGame::pointBottle(Instance* drink) {
    if (bottle==drink) return;
    Instance* before=bottle;
    bottle=drink;
    cursorOver(before,false);
    if (vm->trace) vm->trace(drink ? "bottle under the cursor" : "no bottle under the cursor");
    cursorOver(drink,true);
}
bool MainGame::pointGlass(Instance* glass) {
    if (!selecting || !glass || glass->destroyed) return false;
    if (focus==glass) return true;
    const auto list=glasses();
    if (std::find(list.begin(),list.end(),glass)==list.end()) return false;
    if (focus) cursorOver(focus,false);
    focus=glass;
    if (vm->trace) vm->trace("focus glass by pointer");
    cursorOver(focus,true);
    return true;
}
bool MainGame::accept() {
    // Coining trick (GA_SkillEffect_SelectGlass_ChangeDrinkByCoinflip): WaitNextInput fires OnNext
    // on the next confirm input after the WB_CoinFlipResult widget is shown. // pg
    for (auto& t:pending) if (t.task && t.ready && !t.open && t.gate==Gate::forever &&
                               t.task->cls=="BCS_AbilityTask_WaitNextInput") {
        t.open=true;
        t.from=now;
        if (vm->trace) vm->trace("task "+t.task->cls+" OnNext");
        return true;
    }
    // WaitDelayOrInput (IA_Common_Next, started): the press ends the delay, bWasInterrupted = true.
    for (auto& t:pending) if (t.task && t.ready && t.task->cls=="BCS_AbilityTask_WaitDelayOrInput" &&
                               t.next<t.stages.size() && t.stages[t.next].delay>0) {
        t.stages[t.next].delay=0;
        t.stages[t.next].args={makeBool(true)};
        if (vm->trace) vm->trace("task "+t.task->cls+" interrupted");
        return true;
    }
    if (searchAccept()) return true;
    if (!selecting) return false;
    // The trick card step (skipped without cards) covers the shuffle in the original: a glass
    // cannot be picked before the shuffle has ended (DECISIONS 47, temporary).
    for (auto& a:abilities) if (a.active && a.self->cls=="GA_MainGameState_ShuffleDrinksOnBoard_C") return true;
    if (!focus || focus->destroyed) return move(0);
    Value key;
    key.kind=pv::io::Kind::structure;
    key.type="Key";
    Value name=makeString("LeftMouseButton");
    name.kind=pv::io::Kind::name;
    name.name="KeyName";
    key.items.push_back(name);
    if (vm->trace) vm->trace("click glass");
    vm->event(focus,"ReceiveActorOnClicked",{key});
    return true;
}

void MainGame::attach(Machine& m,pv::ui::Screen& s,Chobi& c) {
    vm=&m;
    screen=&s;
    chobi=&c;
    auto previous=m.fallback;
    m.fallback=[this,previous](Call& call) { return task(call) || (previous && previous(call)); };
    m.natives["GameplayTask.ReadyForActivation"]=[this](Call& call) { if (call.self) ready(call.self); };
    m.natives["GameplayTask.EndTask"]=[this](Call& call) {
        if (Task* t=taskOf(call.self)) endTask(std::size_t(t-pending.data()));
    };
    // BCS_ChobiCommand_StartMainGame (0x144D74E20) calls BCS_MainGameSubsystem.Start(EventScene)
    // (0x144DF8260): Start(false) runs StartGamePhase, Start(true) the event-scene phase. The
    // script objects with EventScene=true are normalized in patchEventSceneCommands() (chobi.cpp
    // drops them), and an active event-scene search tells the event-scene call from the match.
    c.startMainGame=[this] {
        Instance* ss=searchSubsystem();
        const bool eventScene=ss && truth(*vm->get(ss,"bIsGamePhase")) && truth(*vm->get(ss,"bIsEventScene"));
        if (vm->trace) vm->trace(eventScene ? "start main game event scene" : "start main game");
        startPhase(nullptr,eventScene);
    };
    // TransitionToNextState (x64 0x144E039B0): gives and activates NextStateAbilityClass on the
    // same ability system component, then ends the calling ability (vtable call at the end).
    m.natives["BCS_MainGameStateAbility.TransitionToNextState"]=[this](Call& call) {
        if (!call.self) return;
        const Value* v=vm->get(call.self,"NextStateAbilityClass");
        const int next=v ? vm->resolve(*v) : -1;
        const Ability* a=record(call.self);
        Instance* asc=a ? a->asc : directorAsc();
        if (vm->trace) vm->trace("main game: next state "+(next>=0 ? vm->objects.all[std::size_t(next)].name : std::string("none")));
        activate(next,asc);
        end(call.self);
    };
    m.natives["BCS_MainGameStateAbility.TransitionToState"]=[this](Call& call) {
        const int next=vm->resolve(arg(call,0));
        const Ability* a=record(call.self);
        activate(next,a ? a->asc : directorAsc());
        end(call.self);
    };
    m.natives["GameplayAbility.K2_EndAbility"]=[this](Call& call) { end(call.self); };
    m.natives["GameplayAbility.K2_CancelAbility"]=[this](Call& call) { end(call.self,true); };
    m.natives["GameplayAbility.GetAbilitySystemComponentFromActorInfo"]=[this](Call& call) {
        const Ability* a=record(call.self);
        call.result=makeObject(a ? a->asc : directorAsc());
    };
    m.natives["GameplayAbility.GetAvatarActorFromActorInfo"]=[this](Call& call) {
        const Ability* a=record(call.self);
        Instance* asc=a ? a->asc : directorAsc();
        Instance* owner=vm->wrap(std::string("BCS_MainGameDirector"));
        for (Instance* x:actors) if (const Value* s=vm->get(x,"AbilitySystem")) if (vm->instance(*s)==asc) owner=x;
        call.result=makeObject(owner);
    };
    m.natives["GameplayAbility.GetOwningActorFromActorInfo"]=m.natives["GameplayAbility.GetAvatarActorFromActorInfo"];
    // Level of the ability spec: 1 unless given (the skill effects pass their parameter as the level,
    // e.g. RandomAdditionlalChance of CheckGlassAlcohol read back by GetAbilityLevel, R029).
    m.natives["GameplayAbility.GetAbilityLevel"]=[this](Call& call) {
        const Ability* a=record(call.self);
        call.result=makeInt(a ? a->level : 1);
    };
    // Giving and activating abilities: the activation is synchronous, the handle names it.
    // GiveAbilityAndActivateOnceWithEventData(ASC, Class, EventData, Level, InputID).
    m.natives["BCS_AbilitySystemFunctionLibrary.GiveAbilityAndActivateOnceWithEventData"]=[this](Call& call) {
        Instance* asc=vm->instance(arg(call,0));
        const Value data=arg(call,2);
        const std::int64_t level=call.args.size()>3 && call.args[3] ? integer(*call.args[3]) : 1;
        call.result=handleValue(activate(vm->resolve(arg(call,1)),asc,&data,level));
    };
    m.natives["BCS_AbilitySystemFunctionLibrary.GiveAbilityAndActivateOnceOnDirector"]=[this](Call& call) {
        const Value data=arg(call,2);
        call.result=handleValue(activate(vm->resolve(arg(call,1)),directorAsc(),&data));
    };
    // K2_GiveAbilityAndActivateOnce(Class, Level, InputID).
    m.natives["AbilitySystemComponent.K2_GiveAbilityAndActivateOnce"]=[this](Call& call) {
        const std::int64_t level=call.args.size()>1 && call.args[1] ? integer(*call.args[1]) : 1;
        call.result=handleValue(activate(vm->resolve(arg(call,0)),call.self ? call.self : directorAsc(),nullptr,level));
    };
    // Game phase (BCS_GamePhaseSubsystem, x64 StartGamePhase 0x144D2A9E0 calls a virtual): the
    // flag bIsGamePhase and the delegates OnStartGamePhase/OnEndGamePhase. BP_Drinker_Player starts
    // the state machine from OnStartGamePhase, BP_Board binds the alcohol and cursor events (R031).
    m.natives["BCS_GamePhaseSubsystem.StartGamePhase"]=[this](Call& call) {
        call.result=makeBool(startPhase(call.self));
    };
    m.natives["BCS_GamePhaseSubsystem.EndGamePhase"]=[this](Call& call) { call.result=makeBool(endPhase(call.self)); };
    // BCS_ChobiCommand_EndMainGame (0x144D732B0) calls BCS_MainGameSubsystem.End (0x144DEFCF0):
    // the end of the game phase.
    c.endMainGame=[this] { endPhase(vm->wrap(std::string("BCS_MainGameSubsystem"))); };
    // RestartRoundForDraw (x64 0x144DF5F80), also BCS_ChobiCommand_RestartMainGame (0x144D73950,
    // end of CS_Battle_Draw: both busted): only in the game phase and not in an event scene; the
    // phase ends (virtual EndGamePhase), both drinkers lose bBusted (+0x120) and get
    // SetCurrentAlcohol(0, false) (0x144DAB3A0), then the match starts again (virtual +0x2F0).
    auto restart=[this] {
        Instance* s=vm->wrap(std::string("BCS_MainGameSubsystem"));
        if (!truth(*vm->get(s,"bIsGamePhase")) || truth(*vm->get(s,"bIsEventScene"))) return false;
        endPhase(s);
        for (const char* slot:{"Player","Bartender"}) {
            Instance* d=vm->instance(*vm->get(s,slot));
            Instance* status=d ? vm->instance(*vm->get(d,"DrinkerStatus")) : nullptr;
            if (!status) continue;
            status->values["bBusted"]=makeBool(false);
            status->values["bBusted"].name="bBusted";
            auto it=vm->natives.find("BCS_DrinkerStatusComponent.SetCurrentAlcohol");
            if (it==vm->natives.end()) continue;
            Value a=makeInt(0), b=makeBool(false), r;
            std::vector<Value*> refs{&a,&b};
            const std::string key=it->first;
            Call call{*vm,status,refs,r,"SetCurrentAlcohol",&key};
            it->second(call);
        }
        if (vm->trace) vm->trace("main game restarted for a draw");
        startPhase(s);
        return true;
    };
    m.natives["BCS_MainGameSubsystem.RestartRoundForDraw"]=[restart](Call& call) { call.result=makeBool(restart()); };
    c.restartMainGame=[restart] { restart(); };
    m.natives["BCS_GamePhaseSubsystem.IsInGamePhase"]=[this](Call& call) {
        call.result=makeBool(call.self && truth(*vm->get(call.self,"bIsGamePhase")));
    };
    // LoadClassAsset_Blocking(SoftClass): the class object (packages load synchronously here).
    m.natives["KismetSystemLibrary.LoadClassAsset_Blocking"]=[this](Call& call) {
        const int k=vm->resolve(arg(call,0));
        if (k>=0) vm->require(vm->objects.all[std::size_t(k)].package);
        call.result=Value{};
        call.result.kind=pv::io::Kind::object;
        call.result.object=k;
    };
    m.natives["AbilitySystemBlueprintLibrary.GetGameplayAbilityFromSpecHandle"]=[this](Call& call) {
        const int h=handleOf(arg(call,1));
        Instance* a=h>0 && h<=int(abilities.size()) ? abilities[std::size_t(h-1)].self : nullptr;
        call.result=makeObject(a);
        if (call.args.size()>2 && call.args[2]) assign(*call.args[2],makeBool(true));
    };
    m.natives["AbilitySystemBlueprintLibrary.GetAbilitySystemComponent"]=[this](Call& call) {
        Instance* actor=vm->instance(arg(call,0));
        const Value* s=actor ? vm->get(actor,"AbilitySystem") : nullptr;
        Instance* asc=s ? vm->instance(*s) : nullptr;
        call.result=makeObject(asc ? asc : directorAsc());
    };
    m.natives["AbilitySystemComponent.ClearAllAbilities"]=[this](Call& call) {
        clearAbilities(call.self);
    };
    // Tags: one loose set for the match (simplification: the ASC of the director, the drinkers
    // and the board share it).
    auto hasMatching=[this](Call& call) { call.result=makeBool(hasTag(first(arg(call,0)))); };
    for (const char* n:{"HasMatchingGameplayTag","AbilitySystemComponent.HasMatchingGameplayTag",
                        "GameplayTagAssetInterface.HasMatchingGameplayTag","BCS_AbilitySystemComponent.HasMatchingGameplayTag"})
        m.natives[n]=hasMatching;
    m.natives["AbilitySystemBlueprintLibrary.BindEventWrapperToGameplayTagChanged"]=[this](Call& call) {
        Watch w;
        w.tag=first(arg(call,1));
        w.delegate=arg(call,2);
        watches.push_back(w);
        call.result=makeInt(std::int64_t(watches.size()));
        if (truth(arg(call,3)) && hasTag(w.tag) && w.delegate.instance)
            vm->event(w.delegate.instance,w.delegate.s,{[&]{ Value t; t.kind=pv::io::Kind::structure; Value nm=makeString(w.tag); nm.kind=pv::io::Kind::name; nm.name="TagName"; t.items.push_back(nm); return t; }(),makeInt(tags[w.tag])});
    };
    m.natives["AbilitySystemBlueprintLibrary.UnbindAllGameplayTagChangedEventWrappersForHandle"]=[](Call&) {};
    m.natives["BCS_GlobalAbilitySystem.SendGameplayEventToAll"]=[this](Call& call) { sendEvent(first(arg(call,0)),arg(call,1)); };
    m.natives["GameplayAbility.SendGameplayEvent"]=[this](Call& call) { sendEvent(first(arg(call,0)),arg(call,1)); };
    m.natives["AbilitySystemBlueprintLibrary.SendGameplayEventToActor"]=[this](Call& call) { sendEvent(first(arg(call,1)),arg(call,2)); };
    // Actors of the world: GetAllActorsOfClass(Context, ActorClass, out OutActors), GetActorOfClass.
    auto classLeaf=[this](const Value& k) {
        std::string n=k.object>=0 ? vm->objects.all[std::size_t(k.object)].name : k.s;
        if (const auto dot=n.find_last_of('.'); dot!=std::string::npos) n=n.substr(dot+1);
        return n;
    };
    m.natives["GameplayStatics.GetAllActorsOfClass"]=[this,classLeaf](Call& call) {
        const std::string cls=classLeaf(arg(call,1));
        Value found;
        found.kind=pv::io::Kind::array;
        for (Instance* a:actors) if (vm->isA(a,cls)) found.items.push_back(makeObject(a));
        if (call.args.size()>2 && call.args[2]) assign(*call.args[2],found);
    };
    m.natives["GameplayStatics.GetActorOfClass"]=[this,classLeaf](Call& call) {
        const std::string cls=classLeaf(arg(call,1));
        for (Instance* a:actors) if (vm->isA(a,cls)) { call.result=makeObject(a); return; }
    };
    // GetAllActorsWithTag(Context, Tag, out OutActors), GetAllActorsOfClassWithTag(Context, Class, Tag, out).
    auto withTag=[this,classLeaf](Call& call,int tagAt,int outAt) {
        const std::string tag=arg(call,std::size_t(tagAt)).s, cls=tagAt>1 ? classLeaf(arg(call,1)) : std::string();
        Value found;
        found.kind=pv::io::Kind::array;
        for (Instance* a:actors) {
            if (!a || a->destroyed || (!cls.empty() && !vm->isA(a,cls))) continue;
            const Value* own=vm->get(a,"Tags");
            bool has=false;
            if (own) for (auto& t:own->items) has|=t.s==tag;
            if (has) found.items.push_back(makeObject(a));
        }
        // The rest of the level (statues, props) has no instances until a Blueprint asks for them.
        if (cls.empty()) for (std::size_t k=0;k<vm->objects.all.size();++k) {
            const auto& ob=vm->objects.all[k];
            if (ob.outer<0 || ob.cls.rfind("BP_",0)==0 || vm->objects.all[std::size_t(ob.outer)].cls!="Level") continue;
            const Value* own=vm->objects.property(int(k),"Tags");
            bool has=false;
            if (own) for (auto& t:own->items) has|=t.s==tag;
            if (Instance* a=has ? vm->wrap(int(k)) : nullptr;a && std::find(actors.begin(),actors.end(),a)==actors.end()) found.items.push_back(makeObject(a));
        }
        if (vm->trace) vm->trace("actors with tag "+tag+": "+std::to_string(found.items.size()));
        if (call.args.size()>std::size_t(outAt) && call.args[std::size_t(outAt)]) assign(*call.args[std::size_t(outAt)],found);
    };
    m.natives["GameplayStatics.GetAllActorsWithTag"]=[withTag](Call& call) { withTag(call,1,2); };
    m.natives["GameplayStatics.GetAllActorsOfClassWithTag"]=[withTag](Call& call) { withTag(call,2,3); };
    // Spawning: BeginDeferredActorSpawnFromClass(Context, Class, Transform, Collision, Owner,
    // Scale) returns the actor before its construction; FinishSpawningActor(Actor, Transform)
    // runs the construction script and BeginPlay. The transform is kept, not rendered yet.
    m.natives["GameplayStatics.BeginDeferredActorSpawnFromClass"]=[this](Call& call) {
        Instance* a=spawnActor(vm->resolve(arg(call,1)),false);
        if (a) { a->values["@transform"]=arg(call,2); a->values["@transform"].name="@transform"; }
        call.result=makeObject(a);
    };
    m.natives["GameplayStatics.FinishSpawningActor"]=[this](Call& call) {
        Instance* a=arg(call,0).instance;
        finishSpawning(a);
        call.result=makeObject(a);
    };
    m.natives["Actor.K2_DestroyActor"]=[this](Call& call) { destroy(call.self); };
    m.natives["Actor.K2_AttachToComponent"]=[](Call& call) { call.result=makeBool(true); };
    // Component state of spawned actors (DECISIONS 70): the setters keep the UE property, read
    // back over the component template; the actor drawing reads them (maingame_draw.cpp).
    auto keep=[&m](std::initializer_list<const char*> keys,const char* prop) {
        for (const char* key:keys) m.natives[key]=[prop](Call& call) {
            if (!call.self) return;
            Value v=arg(call,0);
            v.name=prop;
            call.self->values[prop]=v;
            call.result=makeBool(true);
        };
    };

    keep({"SceneComponent.SetHiddenInGame"},"bHiddenInGame");
    keep({"SceneComponent.SetRelativeScale3D"},"RelativeScale3D");

    keep({"PaperFlipbookComponent.SetSpriteColor"},"SpriteColor");
    keep({"SetActive","ActorComponent.SetActive"},"bIsActive");
    keep({"MeshComponent.SetOverlayMaterial","SetOverlayMaterial"},"OverlayMaterial");
    keep({"Actor.SetActorEnableCollision"},"bActorEnableCollision");
    // WidgetComponent.GetUserWidgetObject: the widget of WidgetClass, created once per component
    // (constructed, not in the viewport; the 3D widget is not drawn yet). SetWidget replaces it.
    m.natives["WidgetComponent.GetUserWidgetObject"]=[this](Call& call) {
        Instance* comp=call.self;
        if (!comp || !screen) return;
        auto it=comp->values.find("@widget");
        if (it==comp->values.end()) {
            const Value* cls=vm->get(comp,"WidgetClass");
            const int object=cls ? vm->resolve(*cls) : -1;
            pv::ui::Widget* w=object>=0 ? screen->createWidget(object) : nullptr;
            if (w) screen->constructWidget(*w);
            it=comp->values.emplace("@widget",w ? makeObject(w) : Value{}).first;
        }
        call.result=it->second;
        call.result.name.clear();
    };
    for (const char* key:{"WidgetComponent.SetWidget","SetWidget"})
        m.natives[key]=[this](Call& call) {
            if (!call.self) return;
            Value v=arg(call,0); v.name.clear();
            call.self->values["@widget"]=v;
            // UWidgetComponent::SetWidget initializes and constructs the given user widget
            // (WB_MainGame_Board binds its score widgets in Construct).
            if (screen && v.instance) if (auto* w=dynamic_cast<pv::ui::Widget*>(v.instance)) {
                if (!w->values.count("@constructed")) {
                    w->values["@constructed"]=makeBool(true);
                    screen->constructWidget(*w);
                }
            }
        };
    for (const char* key:{"GetFlipbook","PaperFlipbookComponent.GetFlipbook"})
        m.natives[key]=[this](Call& call) { if (const Value* v=call.self ? vm->get(call.self,"SourceFlipbook") : nullptr) { call.result=*v; call.result.name.clear(); } };
    for (const char* key:{"MeshComponent.GetOverlayMaterial","GetOverlayMaterial"})
        m.natives[key]=[this](Call& call) { if (const Value* v=call.self ? vm->get(call.self,"OverlayMaterial") : nullptr) { call.result=*v; call.result.name.clear(); } };
    // Material parameter collections (KismetMaterialLibrary Set/GetScalar/VectorParameterValue
    // (WorldContext, Collection, ParameterName, Value)): kept on the collection's instance as
    // "@scalar:<name>" / "@vector:<name>"; nothing draws them yet.
    for (const char* kind:{"Scalar","Vector"}) {
        const std::string k=kind;
        const std::string tag=k=="Scalar" ? "@scalar:" : "@vector:";
        m.natives["KismetMaterialLibrary.Set"+k+"ParameterValue"]=[this,tag](Call& call) {
            if (Instance* col=vm->instance(arg(call,1))) { Value v=arg(call,3); v.name.clear(); col->values[tag+arg(call,2).s]=v; }
        };
        m.natives["KismetMaterialLibrary.Get"+k+"ParameterValue"]=[this,tag](Call& call) {
            Instance* col=vm->instance(arg(call,1));
            auto it=col ? col->values.find(tag+arg(call,2).s) : decltype(col->values.end()){};
            if (col && it!=col->values.end()) call.result=it->second; else call.result=makeFloat(0);
        };
    }
    for (const char* key:{"Deactivate","ActorComponent.Deactivate"})
        m.natives[key]=[](Call& call) { if (call.self) { Value v=makeBool(false); v.name="bIsActive"; call.self->values["bIsActive"]=v; } };
    // Materials of mesh components: GetMaterial(index) is the dynamic instance made for the slot,
    // else OverrideMaterials[index]; CreateDynamicMaterialInstance(index, source) makes a
    // MaterialInstanceDynamic (parameters as in umg_natives.cpp: "@scalar:<name>" ...) for the slot.
    for (const char* key:{"GetMaterial","PrimitiveComponent.GetMaterial","MeshComponent.GetMaterial"})
        m.natives[key]=[this](Call& call) {
            if (!call.self) return;
            const std::string slot="@material:"+std::to_string(integer(arg(call,0)));
            auto it=call.self->values.find(slot);
            if (it!=call.self->values.end()) { call.result=it->second; call.result.name.clear(); return; }
            const Value* over=vm->get(call.self,"OverrideMaterials");
            const std::size_t k=std::size_t(std::max<std::int64_t>(0,integer(arg(call,0))));
            if (over && k<over->items.size()) { call.result=over->items[k]; call.result.name.clear(); }
        };
    for (const char* key:{"CreateDynamicMaterialInstance","PrimitiveComponent.CreateDynamicMaterialInstance"})
        m.natives[key]=[this](Call& call) {
            if (!call.self) return;
            const std::int64_t index=integer(arg(call,0));
            Value parent=arg(call,1);
            if (parent.object<0 && !parent.instance) {
                const Value* over=vm->get(call.self,"OverrideMaterials");
                if (over && index>=0 && std::size_t(index)<over->items.size()) parent=over->items[std::size_t(index)];
            }
            Instance* mid=make(-1,-1,"MaterialInstanceDynamic");
            parent.name="@parent";
            mid->values["@parent"]=parent;
            Value v=makeObject(mid);
            call.self->values["@material:"+std::to_string(index)]=v;
            call.result=v;
        };
    m.natives["KismetArrayLibrary.Array_IsEmpty"]=[](Call& call) { call.result=makeBool(arg(call,0).items.empty()); };
    // GetAllWidgetsOfClass(Context, out FoundWidgets, WidgetClass, TopLevelOnly): viewport widgets.
    m.natives["WidgetBlueprintLibrary.GetAllWidgetsOfClass"]=[this](Call& call) {
        const Value& k=arg(call,2);
        const std::string cls=k.object>=0 ? vm->objects.all[std::size_t(k.object)].name : k.s;
        Value found;
        found.kind=pv::io::Kind::array;
        for (auto& v:screen->viewport) if (vm->isA(v.second,cls)) found.items.push_back(makeObject(v.second));
        if (call.args.size()>1 && call.args[1]) assign(*call.args[1],found);
    };
    // CBS_ScriptLibrary.RunScript(Context, Script, ...): the script runs as a ChobiScript run.
    m.natives["CBS_ScriptLibrary.RunScript"]=[this](Call& call) { call.result=makeObject(chobi->start(vm->resolve(arg(call,1)),arg(call,3))); };

    // Level sequences with a player (LS_GlassShuffle): playActors moves the bound actors and runs the
    // events; OnFinished comes after the playback range (28000/24000 = 1.167 s), 2 s if unreadable.
    m.natives["LevelSequencePlayer.CreateLevelSequencePlayer"]=[this](Call& call) {
        Instance* p=make(-1,-1,"LevelSequencePlayer");
        Instance* actor=make(-1,-1,"LevelSequenceActor");
        p->values["@sequence"]=arg(call,1);
        p->values["@actor"]=makeObject(actor);
        if (call.args.size()>3 && call.args[3]) assign(*call.args[3],makeObject(actor));
        call.result=makeObject(p);
    };
    m.natives["MovieSceneSequencePlayer.Play"]=[this](Call& call) {
        if (!call.self) return;
        Task t;
        t.task=call.self;
        t.ready=true;
        t.from=now;
        t.stages.push_back({playActors(call.self),"OnFinished",{}});
        pending.push_back(t);
    };
    m.natives["LevelSequenceActor.SetBindingByTag"]=[](Call& call) {
        if (!call.self) return;
        const std::string key="@bind:"+arg(call,0).s;
        Value actors=arg(call,1);
        actors.name=key;
        call.self->values[key]=std::move(actors);
    };
    // Glass selection (BCS_ActorSelectionSubsystem): the pad drives it, see move/accept.
    m.natives["BCS_ActorSelectionSubsystem.SetSelectionEnabled"]=[this](Call& call) {
        selecting=truth(arg(call,0));
        if (!selecting) cursorOver(focus,false);
        if (!selecting) focus=nullptr;
        if (vm->trace) vm->trace(std::string("glass selection ")+(selecting ? "on" : "off"));
    };
    // GetClearedRoundIndex (0x144E0A810) returns ClearedRound (+0x270), 0 after ResetProgressForNewGame;
    // GA_MainGameState_Start sets CurrentRound (+0x26C) to it plus one.
    m.natives["BCS_PlayerProgressSubsystem.GetClearedRoundIndex"]=[this](Call& call) {
        call.result=makeInt(integer(*vm->get(vm->wrap(std::string("BCS_PlayerProgressSubsystem")),"ClearedRound")));
    };
    m.natives["BCS_PlayerProgressSubsystem.SetCurrentRoundIndex"]=[this](Call& call) {
        Value v=makeInt(integer(arg(call,0)));
        v.name="CurrentRound";
        vm->wrap(std::string("BCS_PlayerProgressSubsystem"))->values["CurrentRound"]=v;
    };
    // Player camera manager: the camera fade of the ChobiScript FadeIn/FadeOut commands.
    m.natives["GameplayStatics.GetPlayerCameraManager"]=[this](Call& call) {
        call.result=makeObject(vm->wrap(std::string("PlayerCameraManager")));
    };
    m.natives["PlayerCameraManager.StartCameraFade"]=[this](Call& call) {
        // (FromAlpha, ToAlpha, Duration, Color, bShouldFadeAudio, bHoldWhenFinished)
        const double from=number(arg(call,0)), to=number(arg(call,1)), seconds=number(arg(call,2));
        chobi->cameraFade(from,to,seconds,truth(arg(call,5)));
        if (vm->trace) vm->trace("camera fade to "+std::to_string(to)+" in "+std::to_string(seconds));
    };
    m.natives["PlayerCameraManager.StopCameraFade"]=[this](Call&) { chobi->cameraFade(0,0,0); };
    m.natives["PlayerCameraManager.SetManualCameraFade"]=[this](Call& call) {
        const double amount=number(arg(call,0));
        chobi->cameraFade(amount,amount,0);
    };
    // PlaySE returns an audio component in the original; when audio is unavailable/off the
    // Blueprint callers still call SetIntParameter on the result (WB_MainGame_Board_Score).
    // Keep a harmless AudioComponent fallback so a silent run has no accessed-none.
    m.natives["BCS_AudioLibrary.PlaySE"]=[this](Call& call) {
        pv::vm::library(call);
        const bool valid=call.result.instance || call.result.object>=0 || (call.result.kind==Kind::object && !call.result.s.empty());
        if (!valid) {
            Instance* dummy=vm->wrap(std::string("@AudioComponent_Fallback"));
            dummy->cls="AudioComponent";
            call.result=makeObject(dummy);
        }
    };
    attachBoard();
    attachFx();
    attachSearch();
    attachSoul();
    attachRabbits();
    attachEffects();
    attachTransforms();
    attachFam();
    attachFamSkills();
    attachSave();
    attachKeys();
    attachRule();
    attachTimelines();
    attachProgress();                                   // pg: progression (endings, retry from search)
    attachFlipbooks();
    attachScoreboard();
    attachSequence();
    attachConditions();                                 // last: wraps natives of the files above
    attachChallenge();                                  // and the slot of the challenge around them
    c.gameCondition=[this](const std::string& cls,int object,bool& value) {
        auto it=chobiConditions.find(cls);
        if (it==chobiConditions.end()) return false;
        value=it->second(object);
        return true;
    };
    c.gameCommand=[this](const std::string& cls,int object) {
        auto it=chobiCommands.find(cls);
        if (it==chobiCommands.end()) return false;
        it->second(object);
        return true;
    };
    m.tickers.push_back([this](double dt) { if (!vm->paused) tick(dt); });
}
std::vector<Instance*> MainGame::glasses() {
    std::vector<std::pair<double,Instance*>> order;
    Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
    const Value* h=vm->get(sub,"GlassPlacementHandler");
    Instance* handler=h ? vm->instance(*h) : nullptr;
    const Value* list=handler ? vm->get(handler,"GlassesOnBoard") : nullptr;
    if (list) for (auto& g:list->items) if (Instance* i=vm->instance(g)) if (!i->destroyed) {
        const Value* o=vm->get(i,"@offset");
        order.push_back({o ? number(*o) : 0.0,i});
    }
    std::stable_sort(order.begin(),order.end(),[](auto& a,auto& b) { return a.first<b.first; });
    std::vector<Instance*> out;
    for (auto& [o,i]:order) out.push_back(i);
    return out;
}
}

// Autoplayer (R040): plays PukeyVita from Boot through matches, search, endings and the next
// game, choosing input by state every tick (viewport top widget, nav focus, ChobiScript waits,
// match phase, search mode, ending/title). Detects crashes, accessed none, vm missing,
// chobi skip, deadlocks (no state/trace change) and loops; prints a summary.
//   autoplay <Paks> <schema> [language] [--policy first|random] [--seed N] [--time s]
//            [--ends N] [--deadlock s] [--save file] [--verbose] [--trace]
#include "core/audio.hpp"
#include "core/game.hpp"
#include "core/chobi.hpp"
#include "core/maingame.hpp"
#include "core/umg.hpp"
#include "png.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#endif

using pv::io::Kind;
using pv::io::Value;
using pv::vm::Instance;
using pv::ui::Widget;

namespace {

constexpr double DT=1.0/30.0;
constexpr double kPi=3.14159265358979323846;

struct Options {
    std::string language="en";
    std::string policy="first";
    std::uint64_t seed=1;
    double time=3600.0;
    int ends=0;                 // 0 = until --time
    double deadlock=30.0;       // game seconds without state/trace progress
    std::string save;
    bool verbose=false, trace=false;
    bool walk=false; bool challenge=false;            // random policy: walk to search points with sticks (optional)
    std::uint64_t gameSeed=0;   // 0: the fixed seed of the game, else Game::reseed (R086)
    int shuffle=0;              // --shuffle N: deal the glasses of a match N times and count the orders
    std::vector<double> shots;  // --shots a,b,c: pictures of these seconds, to <--shot-prefix>_<second>.png
    std::string shotPrefix="shot";
    bool draw=false;            // --draw: the match is drawn now and then, without pictures
    bool memory=false;          // --memory: the size of the process every 300 seconds of the game
    // --take <text>: the autoplayer lets go when a trace line contains the text (--take-nth N: the Nth);
    // the times of --act <seconds> <button> and --shots then count from that moment.
    std::string take;
    int takeNth=1;
    std::vector<std::pair<double,std::string>> acts;
};

struct TraceLine { double t; std::string text; };
std::deque<TraceLine> g_traceRing;
constexpr std::size_t kTraceRing=160;

void ringPush(double t,const std::string& s) {
    if (g_traceRing.size()>=kTraceRing) g_traceRing.pop_front();
    g_traceRing.push_back({t,s});
}
void printRing(int last) {
    int n=0;
    for (auto it=g_traceRing.rbegin();it!=g_traceRing.rend() && n<last;++it,++n) {}
    int skip=std::max(0,int(g_traceRing.size())-last);
    for (int i=skip;i<int(g_traceRing.size());++i)
        std::printf("    [%.2f] %s\n",g_traceRing[std::size_t(i)].t,g_traceRing[std::size_t(i)].text.c_str());
}

void logLine(const char* fmt,...) {
    std::va_list ap;
    va_start(ap,fmt);
    std::printf("[autoplay] ");
    std::vprintf(fmt,ap);
    std::printf("\n");
    std::fflush(stdout);
    va_end(ap);
}

bool valTruth(const Value* v) {
    return v && v->kind!=Kind::unknown && pv::vm::truth(*v);
}
std::int64_t valInt(const Value* v,std::int64_t def=0) {
    return v && v->kind!=Kind::unknown ? pv::vm::integer(*v) : def;
}
std::string valString(const Value* v) {
    if (!v) return {};
    if (v->kind==Kind::str) return v->s;
    if (v->kind==Kind::name) return v->s;
    if (v->kind==Kind::text) return v->s;
    return {};
}

std::string widgetLabel(Widget* w) {
    if (!w) return "none";
    return w->cls+"("+std::to_string(w->slot)+")";
}

struct State {
    double t=0;
    std::string map;
    std::string topCls, topName, topNative;
    Widget* top=nullptr;
    std::vector<std::string> viewport;
    Widget* nav=nullptr;
    std::string navName, navCls;
    int navFocused=-1;          // UINavComponent.Focused flag: 1/0, -1 when the class has none
    std::vector<Widget*> navList;
    std::string navListNames;
    std::string key, text;
    // chobi
    bool chobiRunning=false, chobiWait=false, chobiReveal=false, chobiChoice=false;
    bool chobiGlass=false, chobiGrowth=false, chobiGrowthDialog=false;
    bool chobiMovie=false, chobiBlocked=false, chobiItemGet=false, chobiModal=false;
    int choiceCount=0, choiceCur=-1, glassCount=0, glassCur=0, scripts=0;
    std::string blockedTag;
    // match
    std::string matchState;
    std::string abilities;
    bool selecting=false;
    Instance* glassFocus=nullptr;
    int glassCountBoard=0;
    // search
    bool searchPhase=false, searchActive=false, eventScene=false, searchWon=false;
    int searchCount=0, searchMax=0;
    std::vector<Instance*> points;
    Instance* searchFocus=nullptr;
    double walkX=0, walkY=0, walkZ=0, walkYaw=0, walkPitch=0;
    // progress
    std::int64_t level=0, round=0, cleared=0, coins=0, xp=0, playerLevel=0;
    std::vector<std::int64_t> endings;
    Widget* endingWidget=nullptr;
    Widget* growthWidget=nullptr;
    std::string media;
    std::string extraScalars;
};

struct Auto {
    pv::game::Game& g;
    Options opt;
    std::mt19937_64 rng;

    // trace/detector counters
    std::uint64_t meaningfulTrace=0;
    int accessedNone=0, accessedNoneLogs=0;
    int vmMissingTrace=0;
    std::set<std::string> vmMissingKinds;
    int chobiSkipTrace=0;
    std::map<std::string,int> chobiSkipKinds;
    int endingEvents=0;
    std::vector<std::int64_t> endingEventIds;
    std::vector<double> endingEventTimes;
    std::deque<std::pair<double,std::int64_t>> endingLog;

    // input pacing
    double nextAction=0;
    std::string lastAction;
    bool stickActive=false;
    double recoveryUntil=0;

    // policy session memory
    bool wasTitle=false;
    Widget* titleTop=nullptr;
    double titleSeen=-100;
    int titleVisits=0;
    bool wasDifficulty=false;
    Widget* diffTop=nullptr;
    int diffCard=-1;
    bool wasChoice=false;
    double choiceStart=0;
    int choiceTarget=0;
    int choiceLastCount=0;
    bool wasGlassScript=false;
    double glassScriptStart=0;
    int glassScriptTarget=0;
    Widget* choiseTop=nullptr;
    Widget* choiseLastPressed=nullptr;
    int choiseTarget=-1;
    int choisePresses=0;
    bool wasGlassSelect=false;
    int glassTarget=0;
    double glassSelectStart=0;
    double glassNextClick=0;
    Widget* navTop=nullptr;
    std::string navEpoch;
    int navTarget=-1;
    int navPresses=0;
    int navRefocus=0;

    // search memory
    bool wasSearchPhase=false;
    std::set<const Instance*> searchTried;
    Instance* searchTarget=nullptr;
    double searchTargetAt=0;
    double searchWalkDeadline=0;
    bool searchWalkMode=false;
    double searchWalkLastMove=0;
    double searchWalkLastX=0, searchWalkLastY=0;
    double searchPadNext=0;
    double searchFocusAt=0;
    Instance* searchFocusSeen=nullptr;
    int searchTargetsTried=0;

    // detectors
    std::string lastKey;
    std::uint64_t lastTrace=0;
    double lastProgress=0;
    std::string reportedDeadlock;
    std::deque<std::string> history;
    std::map<std::string,std::pair<int,double>> loopSeen;
    std::map<std::string,double> loopReported;
    std::string progressMark;
    int deadlocks=0, loops=0;
    double lastDeadlockLog=0;
    double lastLoopLog=0;

    Auto(pv::game::Game& game,const Options& o): g(game), opt(o), rng(o.seed) {
        lastAction="none";
    }

    int uniform(int n) { return n>1 ? int(rng()%std::uint64_t(n)) : 0; }
    bool chance(int num,int den) { return int(rng()%std::uint64_t(den))<num; }

    std::string pointDesc(Instance* p) {
        if (!p) return "none";
        std::int64_t id=valInt(g.machine.get(p,"InteractPointID"),-1);
        std::string s=p->cls+"#"+std::to_string(id);
        std::string soul;
        const Value* data=g.machine.get(p,"InteractPointData");
        const Value* fx=data ? data->field("RewardEffects") : nullptr;
        if (fx && fx->kind==Kind::array) {
            for (const auto& e:fx->items) {
                Instance* eff=g.machine.instance(e);
                if (!eff) continue;
                if (eff->cls=="BCS_RewardEffect_AcquireSoul") {
                    const Value* sid=g.machine.get(eff,"SoulID");
                    if (sid && !sid->s.empty()) soul=sid->s;
                }
            }
        }
        if (!soul.empty()) s+=" soul="+soul;
        return s;
    }

    std::string abilityList() {
        std::vector<std::string> names;
        for (const auto& a:g.mainGame.abilities)
            if (a.active && a.self) names.push_back(a.self->cls);
        std::sort(names.begin(),names.end());
        std::string s;
        for (const auto& n:names) { if (!s.empty()) s+=","; s+=n; }
        return s;
    }

    int focusFlag(Widget* w) {
        if (!w) return -1;
        const Value* f=g.screen.get(*w,"Focused");
        if (!f || f->kind==Kind::unknown) return -1;
        return pv::vm::truth(*f) ? 1 : 0;
    }

    // Debug view of the WB_PlayerAnimation hand of WB_ChoiseHandItem_Right (verbose runs):
    // frame/MaxFrame/Loop/timer handle and the engine timers driving it.
    std::string handState() {
        Widget* top=g.screen.topWidget();
        if (!top) return {};
        Widget* hand=g.screen.find(*top,"Hand_R");
        if (!hand) return {};
        auto fieldText=[&](const char* n) -> std::string {
            const Value* v=g.screen.get(*hand,n);
            if (!v || v->kind==Kind::unknown) return std::string("-");
            switch (v->kind) {
            case Kind::int8: case Kind::byte: case Kind::int16: case Kind::uint16:
            case Kind::int32: case Kind::uint32: case Kind::int64: case Kind::uint64:
                return std::to_string(pv::vm::integer(*v));
            case Kind::float32: case Kind::float64:
                return std::to_string(pv::vm::number(*v));
            case Kind::boolean:
                return pv::vm::truth(*v) ? "1" : "0";
            case Kind::object:
                return pv::vm::string(g.machine.objects,*v);
            case Kind::str: case Kind::name: case Kind::text:
                return v->s;
            case Kind::structure:
                if (const Value* h=v->field("Handle")) return std::to_string(h->i);
                return "struct";
            default:
                return "?";
            }
        };
        std::ostringstream o;
        o<<"Hand_R frame="<<fieldText("CurrentFrame")<<"/"<<fieldText("MaxFrame")
         <<" loop="<<fieldText("Loop")<<" tex="<<fieldText("Texture2DArray")
         <<" timer="<<fieldText("Timer_UpdateTextureIndex");
        if (const Value* onf=g.screen.get(*hand,"OnFinished"))
            o<<" onFinished="<<onf->items.size();
        o<<" engineTimers=";
        for (auto& t:g.machine.timers)
            if (t.target==hand) o<<"["<<t.function<<" at "<<t.at<<" rate "<<t.rate<<(t.loop?" loop":" once")<<"]";
        return o.str();
    }

    std::string scalarValues(Instance* inst,const std::string& label) {
        if (!inst) return {};
        std::ostringstream os;
        os<<label<<":";
        for (const auto& kv:inst->values) {
            if (kv.first.empty() || kv.first[0]=='@') continue;
            const Value& v=kv.second;
            switch (v.kind) {
            case Kind::boolean: os<<kv.first<<"="<<(pv::vm::truth(v)?1:0)<<";"; break;
            case Kind::int8: case Kind::byte: case Kind::int16: case Kind::uint16:
            case Kind::int32: case Kind::uint32: case Kind::int64: case Kind::uint64:
            case Kind::float32: case Kind::float64:
                os<<kv.first<<"="<<pv::vm::integer(v)<<";"; break;
            case Kind::name: case Kind::str: case Kind::text:
                if (!v.s.empty() && v.s.size()<48) os<<kv.first<<"="<<v.s<<";"; break;
            default: break;
            }
        }
        return os.str();
    }

    State readState() {
        State st;
        st.t=g.time;
        st.map=g.map;
        Widget* top=g.screen.topWidget();
        st.top=top;
        if (top) {
            st.topCls=top->cls;
            st.topName=top->name(g.machine.objects);
            st.topNative=top->classObject>=0 ? g.machine.nativeClass(top->classObject) : top->native;
        }
        for (auto& v:g.screen.viewport)
            if (v.second) st.viewport.push_back(v.second->cls+(v.second->name(g.machine.objects).empty()?std::string():":"+v.second->name(g.machine.objects)));
        st.nav=g.screen.navCurrent;
        if (st.nav) {
            st.navName=st.nav->name(g.machine.objects);
            st.navCls=st.nav->cls;
        }
        if (top) st.navList=g.screen.navComponents(*top);
        st.navFocused=focusFlag(st.nav);
        for (auto* c:st.navList) {
            const int f=focusFlag(c);
            st.navListNames+=c->cls+(f==0?":unfocused":f==1?":focused":"")+" ";
        }

        auto& c=g.chobi;
        st.chobiRunning=c.running();
        st.scripts=c.scriptCount();
        st.chobiWait=c.waitingInput();
        st.chobiReveal=c.waitingReveal();
        st.chobiChoice=c.waitingChoice();
        st.choiceCount=c.choiceCount();
        st.choiceCur=c.choiceCurrent();
        st.chobiGlass=c.waitingGlassSelect();
        st.glassCount=c.glassChoiceCount();
        st.glassCur=c.glassChoiceCurrent();
        st.chobiGrowth=c.waitingGrowth();
        st.chobiGrowthDialog=c.waitingGrowthDialog();
        st.chobiMovie=c.waitingMovie();
        st.chobiBlocked=c.blockedOnEvent();
        st.blockedTag=c.blockedEvent();
        st.chobiItemGet=c.waitingItemGet();
        st.chobiModal=c.waitingModal();

        auto& m=g.mainGame;
        st.matchState=m.matchState();
        st.abilities=abilityList();
        st.selecting=m.glassSelecting();
        st.glassFocus=m.glassFocus();
        st.glassCountBoard=int(m.glassList().size());

        Instance* ss=g.machine.wrap(std::string("BCS_SearchModeSubsystem"));
        st.searchPhase=valTruth(g.machine.get(ss,"bIsGamePhase"));
        st.eventScene=valTruth(g.machine.get(ss,"bIsEventScene"));
        st.searchWon=valTruth(g.machine.get(ss,"bIsWon"));
        st.searchCount=int(valInt(g.machine.get(ss,"CurrentCanSearchCount")));
        st.searchMax=int(valInt(g.machine.get(ss,"MaxSearchCount")));
        st.searchActive=m.searchMode();
        if (st.searchPhase && !st.eventScene) st.points=m.searchPointList();
        st.searchFocus=m.searchFocusPoint();
        st.walkX=m.walkPosX(); st.walkY=m.walkPosY(); st.walkZ=m.walkPosZ();
        st.walkYaw=m.walkYawAngle(); st.walkPitch=m.walkPitchAngle();

        st.endingWidget=m.endingWidget();
        st.growthWidget=m.growthScreenWidget();
        Instance* prog=g.machine.wrap(std::string("BCS_PlayerProgressSubsystem"));
        st.level=valInt(g.machine.get(prog,"CurrentGameLevel"));
        st.round=valInt(g.machine.get(prog,"CurrentRound"));
        st.cleared=valInt(g.machine.get(prog,"ClearedRound"));
        st.coins=valInt(g.machine.get(prog,"CurrentCoins"));
        st.xp=valInt(g.machine.get(prog,"CurrentTotalXP"));
        st.playerLevel=valInt(g.machine.get(prog,"CurrentPlayerLevel"));
        if (const Value* ids=g.machine.get(prog,"AchievedEndingIDs"))
            if (ids->kind==Kind::array)
                for (const auto& id:ids->items) st.endings.push_back(pv::vm::integer(id));

        for (auto& kv:g.media.players) {
            if (kv.second.open && kv.second.playing) {
                st.media+=kv.second.file.substr(kv.second.file.rfind('/')+1)+"@"+std::to_string(int(kv.second.time))+"s;";
            }
        }
        st.extraScalars=scalarValues(g.machine.wrap(std::string("BCS_MainGameSubsystem")),"mg")+
                        scalarValues(ss,"ss")+scalarValues(prog,"pg");

        // canonical state key for deadlock/loop detection
        std::ostringstream k;
        k<<"map="<<st.map<<"|top="<<st.topCls<<":"<<st.topName<<"|vp=";
        for (auto& s:st.viewport) k<<s<<",";
        k<<"|nav="<<st.navCls<<":"<<st.navName<<"|chobi="<<st.scripts<<","<<st.chobiWait<<","<<st.chobiReveal<<","
         <<st.chobiChoice<<","<<st.choiceCount<<","<<st.choiceCur<<","<<st.chobiGlass<<","<<st.glassCount<<","<<st.glassCur<<","
         <<st.chobiGrowth<<","<<st.chobiGrowthDialog<<","<<st.chobiMovie<<","<<st.chobiBlocked<<","<<st.blockedTag<<","
         <<st.chobiItemGet<<","<<st.chobiModal
         <<"|match="<<st.matchState<<"|ab="<<st.abilities<<"|sel="<<st.selecting<<":"<<(st.glassFocus?st.glassFocus->cls:"-")
         <<":"<<st.glassCountBoard
         <<"|search="<<st.searchPhase<<","<<st.eventScene<<","<<st.searchWon<<","<<st.searchCount<<","<<st.searchMax
         <<","<<(st.searchFocus?st.searchFocus->cls:"-")
         <<"|walk="<<int(std::lround(st.walkX))<<","<<int(std::lround(st.walkY))<<","<<int(std::lround(st.walkYaw))
         <<"|pts=";
        for (auto* p:st.points) k<<(p?p->cls:"?")<<":"<<valInt(g.machine.get(p,"InteractPointID"),-1)<<",";
        k<<"|prog="<<st.level<<","<<st.round<<","<<st.cleared<<","<<st.coins<<","<<st.xp<<","<<st.playerLevel;
        for (auto id:st.endings) k<<","<<id;
        k<<"|media="<<st.media;
        k<<"|sc="<<st.extraScalars;
        st.key=k.str();

        std::ostringstream t;
        t<<"t="<<st.t<<" map="<<st.map<<" top="<<st.topCls<<(st.topName.empty()?"":":"+st.topName)
         <<" viewport=[";
        for (auto& s:st.viewport) t<<s<<" ";
        t<<"] nav="<<st.navCls<<":"<<st.navName
         <<" navFocused="<<st.navFocused<<" navList=["<<st.navListNames<<"]"
         <<" chobi(runs="<<st.scripts<<" wait="<<st.chobiWait<<" reveal="<<st.chobiReveal
         <<" choice="<<st.chobiChoice<<":"<<st.choiceCur<<"/"<<st.choiceCount
         <<" glass="<<st.chobiGlass<<":"<<st.glassCur<<"/"<<st.glassCount
         <<" growth="<<st.chobiGrowth<<" dialog="<<st.chobiGrowthDialog<<" movie="<<st.chobiMovie
         <<" blocked="<<st.chobiBlocked<<":"<<st.blockedTag<<")"
         <<" match="<<st.matchState<<" sel="<<st.selecting<<" glasses="<<st.glassCountBoard
         <<" search(phase="<<st.searchPhase<<" event="<<st.eventScene<<" active="<<st.searchActive
         <<" count="<<st.searchCount<<"/"<<st.searchMax<<" points="<<st.points.size()
         <<" focus="<<pointDesc(st.searchFocus)<<" walk="<<st.walkX<<","<<st.walkY<<","<<st.walkZ
         <<" yaw="<<st.walkYaw<<" pitch="<<st.walkPitch<<")"
         <<" prog(level="<<st.level<<" round="<<st.round<<" cleared="<<st.cleared
         <<" coins="<<st.coins<<" xp="<<st.xp<<" plvl="<<st.playerLevel<<")";
        st.text=t.str();
        return st;
    }

    void printSnapshot(const State& st,const char* why) {
        std::printf("[autoplay] --- %s ---\n",why);
        std::printf("[autoplay] %s\n",st.text.c_str());
        std::printf("[autoplay] chobi: waitInput=%d waitReveal=%d choice=%d(%d/%d) glassSelect=%d(%d/%d) growth=%d dialog=%d movie=%d blocked=%d:%s scripts=%d\n",
                    int(st.chobiWait),int(st.chobiReveal),int(st.chobiChoice),st.choiceCur,st.choiceCount,
                    int(st.chobiGlass),st.glassCur,st.glassCount,int(st.chobiGrowth),int(st.chobiGrowthDialog),
                    int(st.chobiMovie),int(st.chobiBlocked),st.blockedTag.c_str(),st.scripts);
        std::printf("[autoplay] match: state=%s selecting=%d focus=%s glasses=%d abilities=[%s]\n",
                    st.matchState.c_str(),int(st.selecting),pointDesc(st.glassFocus).c_str(),st.glassCountBoard,st.abilities.c_str());
        std::printf("[autoplay] search: phase=%d active=%d eventScene=%d won=%d count=%d/%d points=%zu walk=(%.1f,%.1f,%.1f) yaw=%.1f pitch=%.1f\n",
                    int(st.searchPhase),int(st.searchActive),int(st.eventScene),int(st.searchWon),
                    st.searchCount,st.searchMax,st.points.size(),st.walkX,st.walkY,st.walkZ,st.walkYaw,st.walkPitch);
        for (auto* p:st.points) std::printf("[autoplay]   point %p %s%s\n",(void*)p,pointDesc(p).c_str(),searchTried.count(p)?" tried":"");
        std::printf("[autoplay] state key: %s\n",st.key.c_str());
        std::printf("[autoplay] last trace (%zu lines):\n",g_traceRing.size());
        printRing(40);
        std::fflush(stdout);
    }

    void onTrace(const std::string& s) {
        if (opt.trace) { std::printf("[%.2f] %s\n",g.time,s.c_str()); }
        // Periodic noise: walking trace and the targeting task's per-tick re-request during
        // search (present even when input is blocked and nothing changes).
        if (s.rfind("search walk pos",0)==0) return;
        if (s.find("AbilityTask_PerformTargeting")!=std::string::npos) return;
        ringPush(g.time,s);
        meaningfulTrace++;
        if (s.rfind("accessed none",0)==0) {
            ++accessedNone;
            if (accessedNoneLogs<10) { ++accessedNoneLogs; logLine("accessed none at t=%.2f: %s",g.time,s.c_str()); }
        } else if (s.rfind("missing ",0)==0) {
            ++vmMissingTrace;
            auto bar=s.find('|');
            std::string kind=s.substr(8,bar==std::string::npos?s.size()-8:bar-8);
            if (vmMissingKinds.insert(kind).second) logLine("vm missing at t=%.2f: %s",g.time,s.c_str());
        } else if (s.rfind("chobi skip ",0)==0) {
            ++chobiSkipTrace;
            std::string cls=s.substr(11);
            if (chobiSkipKinds[cls]++==0) logLine("chobi skip at t=%.2f: %s",g.time,cls.c_str());
        } else if (s.rfind("ending achieved ",0)==0) {
            std::int64_t id=std::atoll(s.c_str()+16);
            ++endingEvents;
            endingEventIds.push_back(id);
            endingEventTimes.push_back(g.time);
            endingLog.push_back({g.time,id});
            logLine("ending achieved %lld at t=%.2f (total events %d)",(long long)id,g.time,endingEvents);
            loopSeen.clear();
            loopReported.clear();
        }
    }

    void checkEndingIds(const State& st) {
        for (auto id:st.endings) {
            bool known=false;
            for (auto x:allEndingIds) known|=x==id;
            if (!known) {
                allEndingIds.push_back(id);
                logLine("new ending id %lld reached at t=%.2f",(long long)id,g.time);
            }
        }
    }
    std::vector<std::int64_t> allEndingIds;

    void updateDetectors(const State& st) {
        checkEndingIds(st);
        // progress mark beyond cyclic state: ending events, level/round/cleared/coins/xp/player level
        std::ostringstream pm;
        pm<<endingEvents<<"|"<<st.level<<"|"<<st.round<<"|"<<st.cleared<<"|"<<st.coins<<"|"<<st.xp<<"|"<<st.playerLevel;
        std::string mark=pm.str();
        if (mark!=progressMark) {
            progressMark=mark;
            loopSeen.clear();
            loopReported.clear();
            history.clear();
        }
        bool changed=(st.key!=lastKey) || (meaningfulTrace!=lastTrace);
        if (changed) {
            if (st.key!=lastKey) {
                history.push_back(st.key);
                if (history.size()>80) history.pop_front();
                auto& seen=loopSeen[st.key];
                if (st.t-seen.second>15.0) seen.first=0;
                ++seen.first;
                seen.second=st.t;
                if (opt.verbose && std::getenv("PV_AP_KEYLOG"))
                    logLine("t=%.2f keychange %s",g.time,st.key.c_str());
            }
            lastKey=st.key;
            lastTrace=meaningfulTrace;
            lastProgress=st.t;
            reportedDeadlock.clear();
        }
        if (g.roll.playing()) lastProgress=st.t;            // the staff roll runs for two minutes
        if (st.t-lastProgress>opt.deadlock && reportedDeadlock!=st.key) {
            ++deadlocks;
            lastDeadlockLog=st.t;
            logLine("DEADLOCK #%d for %.1f s at t=%.2f",deadlocks,st.t-lastProgress,st.t);
            printSnapshot(st,"deadlock");
            reportedDeadlock=st.key;
            recoveryUntil=st.t+1.5;
        }
        // repeating state without global progress = loop
        for (const auto& kv:loopSeen) {
            if (kv.second.first>=12 && st.t-kv.second.second<15.0 && st.t-lastLoopLog>5.0) {
                auto it=loopReported.find(kv.first);
                if (it==loopReported.end() || st.t-it->second>60.0) {
                    loopReported[kv.first]=st.t;
                    ++loops;
                    lastLoopLog=st.t;
                    logLine("LOOP #%d state repeated %d times at t=%.2f",loops,kv.second.first,st.t);
                    printSnapshot(st,"infinite loop");
                    // force another branch at the next choice
                    recoveryUntil=st.t+1.0;
                }
            }
        }
        if (opt.ends>0 && endingEvents>=opt.ends) endRequested=true;
    }
    bool endRequested=false;
    int tipsSteps=0;

    void actAccept(double cd,const char* why) {
        if (g.time<nextAction) return;
        g.accept();
        nextAction=g.time+cd;
        if (opt.verbose) logLine("t=%.2f accept (%s) top=%s nav=%s",g.time,why,
            g.screen.topWidget()?g.screen.topWidget()->cls.c_str():"-",
            g.screen.navCurrent?g.screen.navCurrent->name(g.machine.objects).c_str():"-");
    }
    void actMove(int step,double cd,const char* why) {
        if (g.time<nextAction) return;
        g.move(step);
        nextAction=g.time+cd;
        if (opt.verbose) logLine("t=%.2f move %d (%s)",g.time,step,why);
    }
    void actAnyKey(double cd,const char* why) {
        if (g.time<nextAction) return;
        g.anyKey();
        nextAction=g.time+cd;
        if (opt.verbose) logLine("t=%.2f anyKey (%s)",g.time,why);
    }
    bool navHas(Widget* top,Widget* w) {
        if (!top || !w) return false;
        auto list=g.screen.navComponents(*top);
        for (auto* c:list) if (c==w) return true;
        return false;
    }

    void inputTitle(const State& st) {
        Widget* top=st.top;
        if (!top) return;
        Widget* ng=g.screen.find(*top,"Button_NewGame");
        Widget* cont=g.screen.find(*top,"Button_Continue");
        bool contOk=cont && (navHas(top,cont) || valTruth(g.screen.get(*cont,"bIsEnabled")));
        Widget* target=ng;
        if (opt.policy=="random") {
            if (cont&&contOk&&chance(1,2)) target=cont;
        } else {
            // first: New Game is the first item; Continue only if New Game is unavailable
            if (!ng && contOk) target=cont;
        }
        // Every second visit goes to the challenge, the others to the normal game.
        if (g.time-titleSeen>5) ++titleVisits;
        titleSeen=g.time;
        if (opt.challenge && titleVisits%2) if (Widget* ch=g.screen.find(*top,"Button_Challenge"); ch && navHas(top,ch)) target=ch;
        if (!target || !navHas(top,target)) {
            // fall back to the first nav component that is neither settings/exit nor challenge
            for (auto* c:st.navList) {
                std::string n=c->name(g.machine.objects);
                if (n.find("Exit")!=std::string::npos || n.find("Setting")!=std::string::npos ||
                    n.find("Challenge")!=std::string::npos || n.find("Delete")!=std::string::npos) continue;
                target=c;
                break;
            }
        }
        if (!target) return;
        if (g.screen.navCurrent!=target) {
            if (g.screen.navigateTo(target)) nextAction=g.time+0.05;
            return;
        }
        actAccept(0.35,"title button");
    }

    void inputDifficulty(const State& st) {
        Widget* top=st.top;
        if (!top) return;
        Widget* normal=g.screen.find(*top,"Card_Normal");
        Widget* hard=g.screen.find(*top,"Card_Hard");
        Widget* yes=g.screen.find(*top,"YesButton");
        if (!diffTop || diffTop!=top) {
            diffTop=top;
            diffCard=0;
            if (opt.policy=="random") diffCard=chance(1,2) && hard ? 1 : 0;
        }
        Widget* card=diffCard==1 && hard ? hard : normal;
        if (!card) card=normal?normal:hard;
        if (card && navHas(top,card) && g.screen.navCurrent!=card && g.screen.navCurrent!=yes) {
            if (g.screen.navigateTo(card)) nextAction=g.time+0.05;
            return;
        }
        if (yes && navHas(top,yes) && g.screen.navCurrent!=yes) {
            if (g.screen.navigateTo(yes)) nextAction=g.time+0.05;
            return;
        }
        actAccept(0.4,"difficulty confirm");
    }

    void inputChoice(const State& st) {
        if (!st.chobiChoice) { wasChoice=false; return; }
        if (!wasChoice) {
            wasChoice=true;
            choiceStart=g.time;
            choiceLastCount=st.choiceCount;
            if (opt.policy=="random") choiceTarget=uniform(st.choiceCount);
            else choiceTarget=0;
            if (recoveryUntil>g.time) choiceTarget=(choiceTarget+1)%std::max(1,st.choiceCount);
            if (opt.verbose) logLine("t=%.2f choice started count=%d target=%d",g.time,st.choiceCount,choiceTarget);
        }
        if (st.choiceCount!=choiceLastCount) { choiceLastCount=st.choiceCount; choiceTarget=std::min(choiceTarget,std::max(0,st.choiceCount-1)); }
        if (st.choiceCount<=0) return;
        if (st.choiceCur!=choiceTarget) {
            int dir=st.choiceCur<choiceTarget ? 1 : -1;
            if (st.choiceCur<0) dir=1;
            actMove(dir,0.05,"choice");
            return;
        }
        if (g.time<nextAction) return;
        actAccept(0.3,"choice confirm");
        wasChoice=false;
    }

    void inputGlassScript(const State& st) {
        if (!st.chobiGlass) { wasGlassScript=false; return; }
        if (!wasGlassScript) {
            wasGlassScript=true;
            glassScriptStart=g.time;
            glassScriptTarget=opt.policy=="random" ? uniform(std::max(1,st.glassCount)) : 0;
            if (recoveryUntil>g.time) glassScriptTarget=(glassScriptTarget+1)%std::max(1,st.glassCount);
            if (opt.verbose) logLine("t=%.2f glass script choice count=%d target=%d",g.time,st.glassCount,glassScriptTarget);
        }
        if (st.glassCount<=0) { actAccept(0.3,"glass next"); return; }
        if (st.glassCur!=glassScriptTarget) {
            int dir=glassScriptTarget>st.glassCur?1:-1;
            actMove(dir,0.05,"glass script select");
            return;
        }
        actAccept(0.3,"glass script confirm");
        wasGlassScript=false;
    }

    void inputChoiseWidget(const State& st) {
        Widget* top=st.top;
        if (!top || st.topCls!="WB_Choise_C") { choiseTop=nullptr; choiseLastPressed=nullptr; return; }
        if (choiseTop!=top) { choiseTop=top; choisePresses=0; choiseTarget=-1; choiseLastPressed=nullptr; }
        auto list=st.navList;
        if (list.empty()) {
            // buttons temporarily disabled (animation): wait; a permanent absence is caught as a deadlock
            return;
        }
        // Components other than the one just pressed: after one press a still-open menu is
        // answered with its other button (PlayDrinkToBoard: left = reroll, right = accept;
        // ending/game over menu: left = Title, right = Retry). Never spam the same button.
        std::vector<Widget*> candidates;
        for (auto* c:list) if (c!=choiseLastPressed) candidates.push_back(c);
        if (candidates.empty()) return;
        Widget* target=nullptr;
        if (choiseTarget>=0 && choiseTarget<int(list.size()) && list[std::size_t(choiseTarget)]!=choiseLastPressed)
            target=list[std::size_t(choiseTarget)];
        if (!target) {
            if (opt.policy=="random") target=candidates[std::size_t(uniform(int(candidates.size())))];
            else target=candidates.front();
            for (int i=0;i<int(list.size());++i) if (list[std::size_t(i)]==target) choiseTarget=i;
            if (recoveryUntil>g.time && candidates.size()>1)
                target=candidates[std::size_t((std::find(candidates.begin(),candidates.end(),target)-candidates.begin()+1)%candidates.size())];
        }
        if (g.screen.navCurrent!=target) {
            if (g.screen.navigateTo(target)) nextAction=std::min(nextAction,g.time+0.05);
            return;
        }
        if (g.time<nextAction) return;
        g.accept();
        choiseLastPressed=target;
        nextAction=g.time+1.5;
        ++choisePresses;
        if (opt.verbose) logLine("t=%.2f press WB_Choise %s (%s)",g.time,target->name(g.machine.objects).c_str(),st.topCls.c_str());
        // after a press pick the next candidate for a later attempt
        choiseTarget=-1;
    }

    void inputGlassSelect(const State& st) {
        if (!st.selecting) { wasGlassSelect=false; return; }
        if (st.glassCountBoard<=0) return;
        auto list=g.mainGame.glassList();
        if (list.empty()) return;
        // CheckGlassAlcohol (GA_SkillEffect_SelectGlass_CheckGlassAlcohol) sets WaitSelectForSkill
        // only on glasses that are not opened yet (opened ones lose collision) and binds OnSelected
        // only on those. Clicking an opened glass while some glass has WaitSelectForSkill=true
        // runs the normal pick (sets SelectedBy=Player) without advancing the skill; the skill
        // selection stays on and every glass ends up selected by the player, leaving
        // GA_Fam_SelectGlass with an empty Target Glasses (accessed none x3). Only click glasses
        // that accept the current selection.
        bool skillSelect=false;
        for (Instance* gl:list) if (gl && !gl->destroyed && valTruth(g.machine.get(gl,"WaitSelectForSkill"))) skillSelect=true;
        // A glass already selected by a drinker (IsSelected / SelectedBy) or hidden is not
        // selectable any more (BP_Glass.ReceiveActorOnClicked skips it): choose a fresh one.
        // This matters for SelectGlassTwice: the second selection must pick another glass.
        auto selectable=[&](Instance* glass)->bool {
            if (!glass || glass->destroyed) return false;
            // Instance value bHidden (Actor.SetActorHiddenInGame writes it per actor); the
            // global hiddenActors set is keyed by object index, which spawned actors share
            // with their class CDO, so it cannot identify one spawned glass.
            if (valTruth(g.machine.get(glass,"bHidden"))) return false;
            if (valTruth(g.machine.get(glass,"IsSelected"))) return false;
            const Value* sb=g.machine.get(glass,"SelectedBy");
            if (sb && sb->kind!=Kind::unknown && g.machine.instance(*sb)) return false;
            if (skillSelect && !valTruth(g.machine.get(glass,"WaitSelectForSkill"))) return false;
            if (skillSelect && valTruth(g.machine.get(glass,"bIsOpenedToPlayer"))) return false;
            return true;
        };
        std::vector<int> valid;
        for (int i=0;i<int(list.size());++i) if (selectable(list[std::size_t(i)])) valid.push_back(i);
        auto glassDump=[&]() {
            std::string why;
            for (int i=0;i<int(list.size());++i) {
                Instance* gl=list[std::size_t(i)];
                const Value* is=g.machine.get(gl,"IsSelected");
                const Value* sb=g.machine.get(gl,"SelectedBy");
                why+=" [g"+std::to_string(i)+" obj="+std::to_string(gl?gl->object:-9)
                    +" isSel="+(is?std::to_string(valInt(is,-1)):"-")
                    +" selBy="+(sb?std::to_string(valInt(sb,-1)):"-")
                    +" open="+std::string(valTruth(g.machine.get(gl,"bIsOpenedToPlayer"))?"1":"0")
                    +" wait="+std::string(valTruth(g.machine.get(gl,"WaitSelectForSkill"))?"1":"0")+"]";
            }
            return why;
        };
        if (valid.empty()) {
            if (opt.verbose && g.time>=nextAction) {
                nextAction=g.time+1.0;
                logLine("t=%.2f glass: no selectable glasses skillSelect=%d%s",g.time,int(skillSelect),glassDump().c_str());
            }
            return;   // all glasses taken/animating; wait
        }
        if (!wasGlassSelect) {
            wasGlassSelect=true;
            glassSelectStart=g.time;
            if (opt.policy=="random") glassTarget=valid[std::size_t(uniform(int(valid.size())))];
            else glassTarget=valid[std::size_t(valid.size()/2)];
            if (recoveryUntil>g.time) glassTarget=valid[std::size_t(uniform(int(valid.size())))];
            if (opt.verbose) logLine("t=%.2f glass select started count=%d valid=%zu target=%d skillSelect=%d%s",g.time,st.glassCountBoard,valid.size(),glassTarget,int(skillSelect),glassDump().c_str());
        }
        if (g.time<glassNextClick) return;   // let the previous click's pick animation/state transition run
        if (std::find(valid.begin(),valid.end(),glassTarget)==valid.end()) {
            // the previous target became taken or hidden: pick another fresh glass
            glassTarget=valid[std::size_t(opt.policy=="random"?uniform(int(valid.size())):0)];
            if (opt.verbose) logLine("t=%.2f glass target -> %d",g.time,glassTarget);
        }
        Instance* focus=g.mainGame.glassFocus();
        int cur=-1;
        for (std::size_t k=0;k<list.size();++k) if (list[k]==focus) cur=int(k);
        if (cur<0) {
            actMove(0,0.06,"glass focus default");
            return;
        }
        if (cur!=glassTarget) {
            int dir=glassTarget>cur?1:-1;
            actMove(dir,0.06,"glass move");
            return;
        }
        actAccept(0.5,"glass click");
        glassNextClick=g.time+1.5;
    }

    // ---- search mode ----
    int pointId(Instance* p) { return int(valInt(g.machine.get(p,"InteractPointID"),-1)); }
    bool isExitPoint(Instance* p) { return pointId(p)==13; }

    void resetSearchEpoch() {
        searchTried.clear();
        searchTarget=nullptr;
        searchWalkMode=false;
        searchTargetsTried=0;
        searchTargetAt=0;
    }

    Instance* chooseSearchTarget(const State& st) {
        std::vector<Instance*> fresh, exits;
        for (auto* p:st.points) {
            if (!p) continue;
            if (isExitPoint(p)) exits.push_back(p);
            else if (!searchTried.count(p)) fresh.push_back(p);
        }
        // count exhausted: only the stool (exit) can end the search
        bool noCount=st.searchCount<=0;
        if (!fresh.empty() && !noCount) {
            if (opt.policy=="random") {
                if (!exits.empty() && chance(1,6)) return exits[0];
                return fresh[std::size_t(uniform(int(fresh.size())))];
            }
            return fresh.front();
        }
        if (!exits.empty()) return exits.front();
        if (!fresh.empty()) return fresh.front();
        return nullptr;
    }

    void walkToward(Instance* target,const State& st,double& lx,double& ly,double& rx,double& ry) {
        lx=ly=rx=ry=0;
        double tp[3];
        if (g.mainGame.searchPointLocation(target,tp)) steer(tp,85,st,lx,ly,rx,ry);
    }
    // Turns to the place and walks until `stop` cm are left.
    void steer(const double tp[3],double stop,const State& st,double& lx,double& ly,double& rx,double& ry) {
        lx=ly=rx=ry=0;
        double dx=tp[0]-st.walkX, dy=tp[1]-st.walkY, dz=tp[2]-(st.walkZ+49.0);
        double wantYaw=std::atan2(dy,dx)*180.0/kPi;
        double err=wantYaw-st.walkYaw;
        while (err>180) err-=360;
        while (err<-180) err+=360;
        if (err>6) rx=std::min(1.0,err/25.0);
        else if (err<-6) rx=std::max(-1.0,err/25.0);
        double wantPitch=std::max(-35.0,std::min(15.0,std::atan2(dz,std::max(1.0,std::hypot(dx,dy)))*180.0/kPi));
        double perr=wantPitch-st.walkPitch;
        if (perr>3) ry=std::min(1.0,perr/20.0);
        else if (perr<-3) ry=std::max(-1.0,perr/20.0);
        double dist=std::hypot(dx,dy);
        if (dist>stop && std::fabs(err)<60.0) { ly=1.0; }
        else if (dist>stop+35.0) { ly=0.5; }
    }

    void inputSearch(const State& st) {
        if (!st.searchActive) return;
        if (st.points.empty()) return;
        if (st.searchFocus!=searchFocusSeen) { searchFocusSeen=st.searchFocus; searchFocusAt=g.time; }
        // target kept while enabled and not tried
        if (searchTarget) {
            bool present=false;
            for (auto* p:st.points) present|=p==searchTarget;
            if (!present) searchTarget=nullptr;
            if (!isExitPoint(searchTarget) && searchTried.count(searchTarget)) searchTarget=nullptr;
        }
        if (!searchTarget) {
            searchTarget=chooseSearchTarget(st);
            if (!searchTarget) return;
            searchTargetAt=g.time;
            if (opt.walk && opt.policy=="random" && chance(1,2) && !isExitPoint(searchTarget)) {
                searchWalkMode=true;
                searchWalkDeadline=g.time+4.0;
                searchWalkLastMove=g.time;
                searchWalkLastX=st.walkX; searchWalkLastY=st.walkY;
            } else {
                searchWalkMode=false;
            }
            if (opt.verbose) logLine("t=%.2f search target %s walk=%d count=%d",g.time,pointDesc(searchTarget).c_str(),int(searchWalkMode),st.searchCount);
        }
        Instance* target=searchTarget;
        // pad focus method
        if (!searchWalkMode) {
            clearStick();
            auto list=st.points;
            int at=-1, want=-1;
            for (std::size_t i=0;i<list.size();++i) {
                if (list[i]==st.searchFocus) at=int(i);
                if (list[i]==target) want=int(i);
            }
            if (want<0) { searchTarget=nullptr; return; }
            if (at<0) {
                if (g.time>=searchPadNext) {
                    g.move(0);
                    searchPadNext=g.time+0.08;
                }
                return;
            }
            if (at!=want) {
                if (g.time>=searchPadNext) {
                    int dir=want>at?1:-1;
                    g.move(dir);
                    searchPadNext=g.time+0.08;
                    if (opt.verbose && st.t-lastProgress<2.0) logLine("t=%.2f search cycle focus -> %s",g.time,pointDesc(g.mainGame.searchFocusPoint()).c_str());
                }
                return;
            }
            if (st.searchFocus==target) {
                // The Blueprint's targeting task polls every 0.1 s; give it a few frames to see
                // the new focus before sending Interact (otherwise the previous point is used).
                if (g.time>=nextAction && g.time>=searchFocusAt+0.3) {
                    g.accept();
                    nextAction=g.time+0.35;
                    if (opt.verbose) logLine("t=%.2f search interact %s",g.time,pointDesc(target).c_str());
                    if (!isExitPoint(target)) searchTried.insert(target);
                    searchTarget=nullptr;   // pick next after the script/(no-op) resolves; retried later if still enabled
                    // remember: if the interaction was refused (point still active and script never ran),
                    // chooseSearchTarget would pick a fresh point; if none left, the stool.
                }
            }
            return;
        }
        // stick walking method
        if (!st.searchActive) { searchWalkMode=false; clearStick(); return; }
        if (g.time>searchWalkDeadline) {
            // stuck walking: fall back to the pad method
            if (opt.verbose) logLine("t=%.2f search walk fallback -> pad for %s",g.time,pointDesc(target).c_str());
            searchWalkMode=false;
            clearStick();
            return;
        }
        double lx=0,ly=0,rx=0,ry=0;
        walkToward(target,st,lx,ly,rx,ry);
        g.stick(lx,ly,rx,ry);
        stickActive=true;
        if (st.searchFocus==target) {
            if (g.time>=nextAction && g.time>=searchFocusAt+0.3) {
                g.accept();
                nextAction=g.time+0.35;
                if (opt.verbose) logLine("t=%.2f search walk interact %s",g.time,pointDesc(target).c_str());
                if (!isExitPoint(target)) searchTried.insert(target);
                searchTarget=nullptr;
                searchWalkMode=false;
                clearStick();
            }
        }
    }
    void clearStick() {
        if (stickActive) { g.stick(0,0,0,0); stickActive=false; }
    }

    void inputGeneric(const State& st) {
        Widget* top=st.top;
        if (!top) {
            // nothing on screen: occasional confirm (level AnyKey) to advance
            actAccept(0.8,"no viewport");
            return;
        }
        // The trick-card hand comes back (WB_MainGame_BeforeStart_V2) while the previous trick
        // card's CheckGlassAlcohol ability is still finishing its 0.5-1.2 s tail. Starting the
        // next card in that window nests two CheckGlassAlcohol abilities: the older one's
        // OnEndAbility resets WaitSelectForSkill/collision on every glass, the new one loses its
        // skill-selection state, a normal pick sets SelectedBy=Player, and GA_Fam_SelectGlass
        // ends with an empty Target Glasses (accessed none x3; random seed 2 at t=1194.97).
        // Wait until the previous CheckGlassAlcohol has ended before pressing a hand card.
        if (st.topCls.find("WB_MainGame_BeforeStart_V2")!=std::string::npos &&
            st.abilities.find("GA_SkillEffect_SelectGlass_CheckGlassAlcohol_C")!=std::string::npos) {
            clearStick();
            return;
        }
        auto list=st.navList;
        if (!list.empty()) {
            std::ostringstream epoch;
            epoch<<std::size_t(top)<<":"<<list.size()<<":"<<st.topCls;
            std::string ep=epoch.str();
            if (ep!=navEpoch || navTop!=top) {
                navEpoch=ep;
                navTop=top;
                navPresses=0;
                navRefocus=0;
                navTarget=opt.policy=="random" ? uniform(int(list.size())) : 0;
                if (recoveryUntil>g.time) navTarget=uniform(int(list.size()));
                nextAction=std::max(nextAction,g.time+0.08);
                if (opt.verbose) logLine("t=%.2f nav epoch top=%s list=%zu target=%d names=[%s]",g.time,st.topCls.c_str(),list.size(),navTarget,st.navListNames.c_str());
            }
            if (navPresses>=4) {
                // no visible effect after several presses: try a different component
                if (list.size()>1) {
                    const int n=int(list.size());
                    navTarget=(navTarget+1+uniform(n-1))%n;
                } else navTarget=0;
                navPresses=0;
                navRefocus=0;
                nextAction=std::max(nextAction,g.time+0.1);
                if (opt.verbose) logLine("t=%.2f nav retry %s (%s/%d)",g.time,list[std::size_t(navTarget)]->name(g.machine.objects).c_str(),st.topCls.c_str(),navTarget);
            }
            navTarget=std::min(std::max(0,navTarget),int(list.size())-1);
            Widget* target=list[std::size_t(navTarget)];
            if (g.screen.navCurrent!=target) {
                if (opt.verbose) logLine("t=%.2f nav focus %s (was %s, Focused=%d)",g.time,target->name(g.machine.objects).c_str(),
                                         st.nav?st.nav->name(g.machine.objects).c_str():"none",focusFlag(target));
                if (g.screen.navigateTo(target)) nextAction=g.time+0.08;
                return;
            }
            if (g.time<nextAction) return;
            // A navigated component keeps its own Focused flag (set a frame after OnNavigatedTo);
            // if it is false the press is ignored (WB_ChoiseHandItem_Right). Re-enter it via another
            // component to fire OnNavigatedFrom/OnNavigatedTo again.
            const int focused=focusFlag(target);
            if (focused==0 && list.size()>1 && navRefocus<3) {
                Widget* other=list[std::size_t((navTarget+1)%list.size())];
                g.screen.navigateTo(other);
                g.screen.navigateTo(target);
                ++navRefocus;
                if (opt.verbose) logLine("t=%.2f nav refocus %s (Focused=false)",g.time,target->name(g.machine.objects).c_str());
                nextAction=g.time+0.12;
                return;
            }
            g.accept();
            // Long enough for a press animation (WB_ChoiseHandItem_Right: a 15-frame flipbook at
            // 15 fps + 0.15 s delay before OnPressedRight) to finish; pressing too often restarts it.
            nextAction=g.time+1.65;
            ++navPresses;
            if (opt.verbose) {
                std::string hs=handState();
                logLine("t=%.2f nav accept %s (%s/%d Focused=%d)%s%s",g.time,target->name(g.machine.objects).c_str(),
                        st.topCls.c_str(),navTarget,focused,hs.empty()?"":" ",hs.c_str());
            }
            return;
        }
        // no navigable components: confirm/AnyKey as the blind regression scripts do
        actAccept(0.8,"generic confirm");
    }

    void step(const State& st) {
        // The list of memos (tips.cpp): read the first one, then leave. The result of a soul: OK,
        // with tricks the ranks of the first card before it.
        if (g.chobi.windowOpen()) {
            if (g.time<nextAction) return;
            if (g.souls.open() || tipsSteps++==0) g.accept(); else g.action(pv::game::Game::Action::Back);
            if (tipsSteps==1 && g.gameMenu.resultOpen()) logLine("t=%.2f trick result open",g.time);
            nextAction=g.time+0.4;
            return;
        }
        tipsSteps=0;
        // The help windows of a new player (PV_TEST_BLIND=0): read and closed.
        if (g.help.open()) { clearStick(); actAccept(0.6,"help window ok"); return; }
        // 0. recovery after a reported deadlock/loop
        if (g.time<recoveryUntil) {
            clearStick();
            if (g.time>=nextAction) {
                if (chance(1,2)) g.accept(); else g.move(chance(1,2)?1:-1);
                nextAction=g.time+0.18;
            }
            return;
        }
        // 1. boot logo: skip with any key while the logo movie runs
        bool logo=false;
        for (auto& v:g.screen.viewport) if (v.second && v.second->values.count("@logoPlayer")) logo=true;
        if (logo) { clearStick(); actAnyKey(0.4,"boot logo skip"); return; }
        if (!st.chobiChoice) wasChoice=false;
        if (!st.chobiGlass) wasGlassScript=false;
        if (!st.selecting) wasGlassSelect=false;
        // 2. ChobiScript waits (highest input priority: Game::move/accept route here first)
        if (st.chobiChoice) { clearStick(); inputChoice(st); return; }
        if (st.chobiGlass) { clearStick(); inputGlassScript(st); return; }
        // A question of a script (skip the scenes of the first night?): either answer.
        if (g.chobi.waitingConfirm()) {
            clearStick();
            if (g.time<nextAction) return;
            // It opens without a selection (bStartWithoutSelection): the first press of a direction makes one.
            if (!g.screen.navCurrent || chance(1,3)) { g.move(chance(1,2) ? 1 : -1); nextAction=g.time+0.4; return; }
            actAccept(0.6,"question answered");
            return;
        }
        if (st.chobiGrowthDialog) { clearStick(); actAccept(0.35,"growth dialog ok"); return; }
        if (st.chobiWait) { clearStick(); actAccept(st.chobiReveal?0.12:0.25,st.chobiReveal?"dialogue reveal":"dialogue/input"); return; }
        if (st.chobiMovie) { clearStick(); actAccept(0.3,"skip movie wait"); return; }
        if (st.chobiBlocked) {
            double to[3], lx=0, ly=0, rx=0, ry=0;
            if (g.canWalk() && g.mainGame.eventVolume(to)) {
                steer(to,0,st,lx,ly,rx,ry);
                g.stick(lx,ly,rx,ry);
                stickActive=true;
                return;
            }
            clearStick();
            actAccept(0.3,("chobi wait event "+st.blockedTag).c_str());
            return;
        }
        if (st.chobiItemGet) { clearStick(); actAccept(0.3,"item get confirm"); return; }
        // 3. title / difficulty (also over the Boot map: the menu runs there); a Chobi script
        // started by New Game (CS_Title_NewGame) owns the title until the level change.
        if (!st.chobiRunning &&
            (st.topCls.find("WB_Title")!=std::string::npos || st.topNative=="BCS_TitleWidget")) {
            clearStick();
            titleTop=st.top;
            inputTitle(st);
            return;
        }
        if (!st.chobiRunning &&
            (st.topNative=="BCS_DifficultySelectDialog" || st.topCls.find("WB_DifficultySelect")!=std::string::npos)) {
            clearStick();
            inputDifficulty(st);
            return;
        }
        // The challenge slot exists: its round first, a new run second.
        if (!st.chobiRunning && opt.challenge && st.topCls=="WB_ChoiseSimple_C") { clearStick(); actAccept(0.4,"challenge slot"); return; }
        // "Are you sure?" of the title: it opens without a selection too.
        if (!st.chobiRunning && st.topCls=="WB_Setting_Confirm_C") {
            clearStick();
            if (g.time<nextAction) return;
            if (!g.screen.navCurrent || chance(1,3)) { g.move(chance(1,2) ? 1 : -1); nextAction=g.time+0.4; return; }
            actAccept(0.6,"confirm answered");
            return;
        }
        // 4. WB_Choise menus outside Chobi choices (ending/game over Title-Retry, rule/luck prompts)
        if (st.topCls=="WB_Choise_C") { clearStick(); inputChoiseWidget(st); return; }
        // 5. growth / game over screen: gauge runs by timer; WB_Choise above is handled before this
        if (st.chobiGrowth || st.topCls.find("WB_GameOver")!=std::string::npos ||
            (st.growthWidget && st.top==st.growthWidget)) {
            clearStick();
            return;
        }
        // 6. boot notice/logo/fade: wait for the logo player or the title
        if (st.map.find("Maps/Boot")!=std::string::npos) {
            clearStick();
            return;
        }
        // 7. a ChobiScript that is running by itself (waits/animations/latent commands)
        if (st.chobiRunning) {
            clearStick();
            return;
        }
        // 7. search phase
        if (st.searchPhase && !st.eventScene) {
            if (!wasSearchPhase) {
                wasSearchPhase=true;
                resetSearchEpoch();
                logLine("search phase started at t=%.2f map=%s count=%d/%d points=%zu",
                        g.time,st.map.c_str(),st.searchCount,st.searchMax,st.points.size());
            }
            if (st.searchActive) { inputSearch(st); return; }
            clearStick();
            return;
        } else if (wasSearchPhase && !st.searchPhase) {
            wasSearchPhase=false;
            resetSearchEpoch();
            clearStick();
            if (opt.verbose) logLine("t=%.2f search phase ended",g.time);
        }
        // 8. match glass selection with the pad
        if (st.selecting) { clearStick(); inputGlassSelect(st); return; }
        // 9. generic UMG navigation / confirm
        clearStick();
        inputGeneric(st);
    }
};

std::string dumpViewport(pv::game::Game& g) {
    std::string s="[";
    for (auto& v:g.screen.viewport) if (v.second) s+=v.second->cls+" ";
    s+="]";
    return s;
}

} // namespace

#ifdef _WIN32
static LONG WINAPI unhandledFilter(EXCEPTION_POINTERS* info) {
    std::printf("\n[autoplay] CRASH exception 0x%08lx at %p\n",
                info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionCode : 0ul,
                info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionAddress : nullptr);
    void* stack[32];
    USHORT n=CaptureStackBackTrace(0,32,stack,nullptr);
    std::printf("[autoplay] stack (%u frames):\n",unsigned(n));
    for (USHORT i=0;i<n;++i) std::printf("  #%u %p\n",unsigned(i),stack[i]);
    std::printf("[autoplay] last trace:\n");
    printRing(60);
    std::fflush(stdout);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

// --shuffle N (R086): once three different drinks are on the board and no scene moves them, the glasses
// are shuffled N times; every order must come equally often, the cards that keep glasses open must hold,
// and seeds must give deals of their own. -1: not yet, 0: passed, 1: failed.
int checkShuffle(pv::game::Game& game,int deals) {
    using namespace pv::vm;
    Machine& vm=game.machine;
    const std::vector<Instance*> glasses=game.mainGame.glasses();
    if (glasses.size()!=3 || !game.mainGame.actorScenes.empty()) return -1;
    auto drinks=[&] {
        std::vector<Instance*> d;
        for (Instance* g:glasses) d.push_back(vm.instance(*vm.get(g,"DrinkData")));
        return d;
    };
    const std::vector<Instance*> first=drinks();
    if (!first[0] || !first[1] || !first[2] || first[0]==first[1] || first[0]==first[2] || first[1]==first[2]) return -1;
    const auto trace=vm.trace;
    vm.trace=nullptr;
    auto shuffle=[&] {
        Value arrange=makeBool(false), result;
        std::vector<Value*> args{&arrange};
        const std::string name="Shuffle";
        Call call{vm,nullptr,args,result,name};
        vm.natives.at("BCS_GlassPlacementHandler.Shuffle")(call);
    };
    // Where the drink of each place went: 0..5 for the six orders.
    auto deal=[&] {
        const std::vector<Instance*> was=drinks();
        shuffle();
        const std::vector<Instance*> is=drinks();
        int at[3]={-1,-1,-1};
        for (int k=0;k<3;++k) for (int j=0;j<3;++j) if (is[std::size_t(j)]==was[std::size_t(k)]) at[k]=j;
        if (at[0]<0 || at[1]<0 || at[2]<0 || at[0]==at[1] || at[0]==at[2] || at[1]==at[2]) return -1;
        return at[0]*2+(at[1]>at[2] ? 1 : 0);
    };
    auto opened=[&] {
        std::string s;
        for (Instance* g:glasses) s+=truth(*vm.get(g,"bIsOpenedToPlayer")) ? "1" : "0";
        return s;
    };
    bool ok=true;
    auto expect=[&](const char* what,const std::string& got,const std::string& want) {
        std::printf("[shuffle] %s: %s%s\n",what,got.c_str(),got==want ? "" : (" expected "+want).c_str());
        ok=ok && got==want;
    };
    int count[6]={}, lost=0;
    for (int k=0;k<deals;++k) { const int d=deal(); if (d<0) ++lost; else ++count[d]; }
    double chi=0;
    const double mean=deals/6.0;
    for (int n:count) chi+=(n-mean)*(n-mean)/mean;
    std::printf("[shuffle] deals %d orders %d %d %d %d %d %d lost %d chi2 %.2f (5 degrees, limit 20.5)\n",
                deals,count[0],count[1],count[2],count[3],count[4],count[5],lost,chi);
    ok=ok && !lost && chi<20.5;
    auto openAll=[&] { for (Instance* g:glasses) vm.event(g,"OpenToPlayer",{makeBool(false),makeObject(nullptr)}); };
    const std::string all="Bacchus.SkillEffect.Glass.All.Alcohol.Open", centre="Bacchus.SkillEffect.Glass.Center.Alcohol.Open";
    openAll(); shuffle();
    expect("opened glasses are closed",opened(),"000");
    game.mainGame.addTag(all); openAll(); shuffle();
    expect("card: all stay open",opened(),"111");
    game.mainGame.removeTag(all); shuffle();
    expect("without the card",opened(),"000");
    game.mainGame.addTag(centre); shuffle();
    expect("card: the centre is opened",opened(),"010");
    game.mainGame.removeTag(centre); shuffle();
    expect("without the card",opened(),"000");
    std::set<std::string> runs;
    std::string again;
    for (int seed=1;seed<=20;++seed) {
        game.reseed(std::uint64_t(seed));
        std::string s;
        for (int k=0;k<24;++k) s+=char('A'+deal());
        if (seed<=4) std::printf("[shuffle] seed %d: %s\n",seed,s.c_str());
        if (seed==1) again=s;
        runs.insert(s);
    }
    expect("different deals of 20 seeds",std::to_string(runs.size()),"20");
    game.reseed(1);
    std::string s;
    for (int k=0;k<24;++k) s+=char('A'+deal());
    expect("seed 1 again",s,again);
    vm.trace=trace;
    std::printf("shuffle summary %s\n",ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

int main(int argc,char** argv) {
    if (argc<3) {
        std::printf("usage: autoplay <Paks> <schema> [language] [--policy first|random] [--seed N] [--time s] [--ends N] [--deadlock s] [--save file] [--walk] [--game-seed N] [--shuffle N] [--verbose] [--trace]\n");
        return 0;
    }
    Options opt;
    bool languageSet=false;
    for (int a=3;a<argc;++a) {
        const char* arg=argv[a];
        if (arg[0]!='-' && !languageSet && a==3) { opt.language=arg; languageSet=true; continue; }
        if (!std::strcmp(arg,"--policy") && a+1<argc) { opt.policy=argv[++a]; continue; }
        if (!std::strcmp(arg,"--seed") && a+1<argc) { opt.seed=std::strtoull(argv[++a],nullptr,10); continue; }
        if (!std::strcmp(arg,"--time") && a+1<argc) { opt.time=std::atof(argv[++a]); continue; }
        if (!std::strcmp(arg,"--ends") && a+1<argc) { opt.ends=std::atoi(argv[++a]); continue; }
        if (!std::strcmp(arg,"--deadlock") && a+1<argc) { opt.deadlock=std::atof(argv[++a]); continue; }
        if (!std::strcmp(arg,"--save") && a+1<argc) { opt.save=argv[++a]; continue; }
        if (!std::strcmp(arg,"--game-seed") && a+1<argc) { opt.gameSeed=std::strtoull(argv[++a],nullptr,10); continue; }
        if (!std::strcmp(arg,"--shuffle") && a+1<argc) { opt.shuffle=std::atoi(argv[++a]); continue; }
        if (!std::strcmp(arg,"--shots") && a+1<argc) {
            std::istringstream list(argv[++a]);
            for (std::string t;std::getline(list,t,',');) opt.shots.push_back(std::atof(t.c_str()));
            std::sort(opt.shots.begin(),opt.shots.end());
            continue;
        }
        if (!std::strcmp(arg,"--shot-prefix") && a+1<argc) { opt.shotPrefix=argv[++a]; continue; }
        if (!std::strcmp(arg,"--memory")) { opt.memory=true; continue; }
        if (!std::strcmp(arg,"--draw")) { opt.draw=true; continue; }
        if (!std::strcmp(arg,"--take") && a+1<argc) { opt.take=argv[++a]; continue; }
        if (!std::strcmp(arg,"--take-nth") && a+1<argc) { opt.takeNth=std::atoi(argv[++a]); continue; }
        if (!std::strcmp(arg,"--act") && a+2<argc) { const double at=std::atof(argv[++a]); opt.acts.emplace_back(at,argv[++a]); continue; }
        if (!std::strcmp(arg,"--verbose")) { opt.verbose=true; continue; }
        if (!std::strcmp(arg,"--trace")) { opt.trace=true; continue; }
        if (!std::strcmp(arg,"--walk")) { opt.walk=true; continue; }
        if (!std::strcmp(arg,"--challenge")) { opt.challenge=true; continue; }
        if (arg[0]!='-' && !languageSet) { opt.language=arg; languageSet=true; continue; }
    }
    if (opt.policy!="random") opt.policy="first";
    std::printf("[autoplay] policy=%s seed=%llu time=%.1f ends=%d deadlock=%.1f language=%s\n",
                opt.policy.c_str(),(unsigned long long)opt.seed,opt.time,opt.ends,opt.deadlock,opt.language.c_str());
    std::fflush(stdout);
#ifdef _WIN32
    SetUnhandledExceptionFilter(unhandledFilter);
#endif
    static pv::io::Mount mount;
    mount.begin(argv[1],argv[2]);
    while (mount.step()) {}
    if (mount.report().phase!=pv::io::Phase::mounted || !mount.objects()) {
        std::printf("[autoplay] mount failed\n");
        return 1;
    }
    int exitCode=0;
    try {
        pv::game::Game game(mount,opt.language,opt.save);
        game.mainGame.padFocus=true;            // the interact points by the pad; the way to the bar on foot
        Auto autoPlayer(game,opt);
        autoPlayer.lastProgress=game.time;
        double taken=-1;
        int seen=0;
        game.machine.trace=[&](const std::string& s) {
            autoPlayer.onTrace(s);
            if (taken>=0 || opt.take.empty() || s.find(opt.take)==std::string::npos || ++seen<opt.takeNth) return;
            taken=game.time;
            for (auto& at:opt.shots) at+=taken;
            for (auto& act:opt.acts) act.first+=taken;
        };
        std::size_t acted=0;
        if (opt.gameSeed) game.reseed(opt.gameSeed);
        if (!game.start()) {
            std::printf("[autoplay] game.start failed\n");
            return 1;
        }
        double lastLogT=-100, nextMemory=0;
        std::vector<pv::io::Byte> canvas;
        std::size_t shot=0;
        int drawn=0;
        while (game.time<opt.time-1e-9) {
            if (autoPlayer.endRequested) { logLine("requested endings reached (%d events)",autoPlayer.endingEvents); break; }
            State st=autoPlayer.readState();
            autoPlayer.updateDetectors(st);
            if (autoPlayer.endRequested) { logLine("requested endings reached (%d events)",autoPlayer.endingEvents); break; }
            if (taken<0) autoPlayer.step(st);
            else for (;acted<opt.acts.size() && game.time>=opt.acts[acted].first;++acted) {
                using Act=pv::game::Game::Action;
                static const std::map<std::string,Act> known={{"up",Act::Up},{"down",Act::Down},{"left",Act::Left},{"right",Act::Right},
                    {"cross",Act::Confirm},{"circle",Act::Back},{"l",Act::PrevTab},{"r",Act::NextTab},{"start",Act::Pause},{"select",Act::Skip},
                    {"triangle",Act::ViewHand},{"square",Act::ViewStatus}};
                const auto it=known.find(opt.acts[acted].second);
                if (it!=known.end()) game.action(it->second);
                std::printf("[autoplay] act %s at %.2f%s current %s\n",opt.acts[acted].second.c_str(),game.time,it==known.end() ? " unknown" : "",
                            game.screen.navCurrent ? game.screen.navCurrent->name(game.machine.objects).c_str() : "none");
            }
            pv::audio::silentClock(DT); game.update(DT);
#ifdef _WIN32
            if (opt.memory && game.time>=nextMemory) {
                nextMemory=game.time+300;
                PROCESS_MEMORY_COUNTERS_EX m{};
                K32GetProcessMemoryInfo(GetCurrentProcess(),reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m),sizeof(m));
                std::printf("[autoplay] memory at %.0f: %.1f MB, %s timers %zu owned %zu collected %zu in %zu rounds, the last %.1f ms\n",game.time,double(m.PrivateUsage)/1048576,
                            game.screen.counts().c_str(),game.machine.timers.size(),game.mainGame.owned.size(),game.collected,game.collections,game.collectTime);
            }
#endif
            // The two seconds before a picture are drawn as well: what is loaded and faded by the drawing.
            if (shot<opt.shots.size() && (opt.take.empty() || taken>=0) && game.time>=opt.shots[shot]-2) {
                canvas.resize(960*540*4);
                const bool now=game.time>=opt.shots[shot]-1e-9;
                if (now || ++drawn%10==0) game.render(canvas.data(),960,540,0.5f);
                if (now) {
                    char name[32];
                    std::snprintf(name,sizeof(name),"_%06.1f.png",opt.shots[shot]);
                    if (!pvtest::png((opt.shotPrefix+name).c_str(),canvas.data(),960,540)) std::printf("[autoplay] picture not written\n");
                    ++shot;
                }
            }
            // Every tenth step drawn, no picture: what the drawing loads during a match.
            if (opt.draw && ++drawn%10==0) { canvas.resize(960*540*4); game.render(canvas.data(),960,540,0.5f); }
            if (opt.shuffle>0) if (const int result=checkShuffle(game,opt.shuffle);result>=0) return result;
            if (opt.verbose && game.time>=lastLogT+10.0) {
                lastLogT=game.time;
                logLine("t=%.1f %s",game.time,st.text.c_str());
            }
        }
        autoPlayer.clearStick();
        State st=autoPlayer.readState();
        std::printf("[autoplay] finished at t=%.2f map=%s top=%s\n",game.time,game.map.c_str(),st.topCls.c_str());
        std::printf("[autoplay] viewport %s\n",dumpViewport(game).c_str());
        std::printf("[autoplay] counts: %s %s objects %zu timers %zu latent %zu\n",game.mainGame.counts().c_str(),game.screen.counts().c_str(),
                    game.machine.objects.all.size(),game.machine.timers.size(),game.machine.latent.size());
        {
            std::map<std::string,int> who;
            for (const auto& t:game.machine.timers) {
                bool shown=false;
                for (auto& [z,w]:game.screen.viewport) shown|=static_cast<Instance*>(w)==t.target;
                std::string place;
                for (auto& w:game.screen.created) if (static_cast<Instance*>(w.get())==t.target)
                    place=std::string(w->constructed ? " constructed" : "")+(w->parent ? " in "+w->parent->cls : "")+" checks "+std::to_string(t.orphan);
                ++who[(t.target ? t.target->cls : "none")+"."+t.function+(t.loop ? " loop" : "")+(t.paused ? " paused" : "")+(shown ? " shown" : "")+(place.empty() ? " not of the list" : place)];
            }
            for (auto& [name,n]:who) std::printf("[autoplay] timer %s x%d\n",name.c_str(),n);
            std::map<std::string,int> made;
            for (auto& w:game.screen.created) ++made[w->cls+(w->parent ? " in a panel" : "")];
            for (auto& [name,n]:made) if (n>3) std::printf("[autoplay] created %s x%d\n",name.c_str(),n);
        }
        // error summaries from machine/chobi/screen
        std::printf("[autoplay] endings events %d ids [",autoPlayer.endingEvents);
        for (std::size_t i=0;i<autoPlayer.allEndingIds.size();++i)
            std::printf("%s%lld",i?",":"",(long long)autoPlayer.allEndingIds[i]);
        std::printf("]\n");
        std::printf("[autoplay] ending events log:");
        for (auto& e:autoPlayer.endingLog) std::printf(" (%.1f->%lld)",e.first,(long long)e.second);
        std::printf("\n");
        int accessed=0, vmMissing=0, chobiSkip=0, stepLimit=0;
        for (const auto& kv:game.machine.missing) {
            if (kv.first=="accessed none") accessed+=kv.second;
            else {
                vmMissing+=kv.second;
                if (kv.first=="step limit") stepLimit+=kv.second;
                std::printf("[autoplay] vm missing entry: %s x%d\n",kv.first.c_str(),kv.second);
            }
        }
        for (const auto& kv:game.chobi.skipped) {
            chobiSkip+=kv.second;
            std::printf("[autoplay] chobi skipped: %s x%d\n",kv.first.c_str(),kv.second);
        }
        std::set<std::string> missingUi(game.screen.missing.begin(),game.screen.missing.end());
        for (auto& m:missingUi) std::printf("[autoplay] missing ui: %s\n",m.c_str());
        std::printf("[autoplay] accessed none=%d (trace %d) vm missing=%d chobi skip=%d deadlocks=%d loops=%d\n",
                    accessed,autoPlayer.accessedNone,vmMissing,chobiSkip,autoPlayer.deadlocks,autoPlayer.loops);
        std::printf("autoplay summary endings [");
        for (std::size_t i=0;i<autoPlayer.allEndingIds.size();++i)
            std::printf("%s%lld",i?",":"",(long long)autoPlayer.allEndingIds[i]);
        std::printf("] deadlocks %d loops %d accessed_none %d vm_missing %d chobi_skip %d ending_events %d time %.1f\n",
                    autoPlayer.deadlocks,autoPlayer.loops,accessed,vmMissing,chobiSkip,
                    autoPlayer.endingEvents,game.time);
        std::fflush(stdout);
    } catch (const std::exception& e) {
        std::printf("\n[autoplay] CRASH exception: %s\n",e.what());
        std::printf("[autoplay] last trace:\n");
        printRing(60);
        std::fflush(stdout);
        exitCode=2;
    } catch (...) {
        std::printf("\n[autoplay] CRASH unknown exception\n");
        std::printf("[autoplay] last trace:\n");
        printRing(60);
        std::fflush(stdout);
        exitCode=2;
    }
    return exitCode;
}

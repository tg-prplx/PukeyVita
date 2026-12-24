// Fam animations (R035): ChooserFunctionLibrary (MakeChooserEvaluationContext, AddChooser*Input,
// EvaluateObjectChooserBase, MakeEvaluateChooser) and BCS_AsyncAction_PlayFamAnimation: which
// animation (movie / flipbook) Fam plays, its length and the completion events.
//
// Data measured on the game assets and the x64 code:
//   * DA_MainGameRule.FamAnimationChooserTable = CT_MovieSource_Fam_V3 (full game),
//     BP ShuffleDrinksOnBoard evaluates CT_MovieSource_Fam_V3_Demo directly.
//     Root table: GameplayTagColumn (input = GameplayTagContainer context 0) -> nested
//     sub-table or AssetChooser. Sub-tables: FloatRangeColumn (AlcoholCurrent context 1,
//     CurrentGameLevel context 2), BoolColumn (bIsMultipleOfTenRound context 2), and Idle
//     has OutputFloatColumn (MainGameSubsystem.CurrentPhase context 3).
//   * PlayFamAnimation(WorldContext, Tag, DelayFrames) creates the async action; Activate
//     resolves MainGameRule.FamAnimationChooserTable (or Bartender.AnimationChooserTable),
//     evaluates it with context [GameplayTagContainer{tag}, Bartender.DrinkerStatus,
//     BCS_PlayerProgressSubsystem, BCS_MainGameSubsystem] and temporarily sets
//     PlayerProgress.CurrentGameLevel to GetFamTableLevel (x64 0x144E0AE40, 0x144D4A040).
//     The chosen BCS_FamAnimationDataAsset holds BCS_FamAnimationData_MediaSource (MediaSource,
//     MediaPlayerOptions.Loop, bReopenOnReplay) or BCS_FamAnimationData_Flipbook
//     (FlipbookFront/Back, bLooping). Media length comes from the mp4 header (MediaPlayer);
//     flipbook length is sum(FrameRun)/FramesPerSecond. OnPlayed fires when playback starts,
//     OnFinished only for non-looping animations (x64 0x144DAEAD0; looping media never finishes),
//     OnResumed after DelayFrames/24 s when the third parameter is positive (x64 0x144DAFB80).
//     The Fam actor keeps @famAnimation (chosen asset path) and @famAnimationTime (current time).
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace pv::game {
using namespace pv::vm;
using pv::io::Kind;
using pv::io::Value;

namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }
void set(Instance* i,const char* n,Value v) { if (!i) return; v.name=n; i->values[n]=std::move(v); }

std::string leafOf(const std::string& path) {
    std::string s=path;
    if (const auto colon=s.find(':'); colon!=std::string::npos) s=s.substr(colon+1);
    const auto slash=s.find_last_of('/');
    const auto dot=s.find_last_of('.');
    if (dot!=std::string::npos && (slash==std::string::npos || dot>slash)) return s.substr(dot+1);
    if (slash!=std::string::npos) return s.substr(slash+1);
    return s;
}
std::string nameOf(const Machine& vm,const Value& v) {
    if (v.object>=0) return vm.objects.all[std::size_t(v.object)].name;
    if (v.instance) return v.instance->cls.empty() ? std::string("object") : v.instance->cls;
    if (!v.s.empty() && v.s!="None") return leafOf(v.s);
    return "none";
}

int resolveRef(Machine& vm,const Value& v) {
    if (v.object>=0) return v.object;
    if (v.instance && v.instance->object>=0) return v.instance->object;
    if (v.s.empty() || v.s=="None") return -1;
    if (v.s.compare(0,6,"/Game/")==0) return vm.resolve(v);
    return -1;
}
bool readProp(Machine& vm,Instance* inst,const std::string& name,Value& out) {
    if (!inst) return false;
    if (const auto it=inst->values.find(name); it!=inst->values.end() && it->second.kind!=Kind::unknown) {
        out=it->second; out.name.clear(); return true;
    }
    if (inst->object>=0) {
        const Value* p=vm.objects.property(inst->object,name.c_str());
        if (p && p->kind!=Kind::unknown) { out=*p; out.name.clear(); return true; }
    }
    return false;
}
std::string tagOf(const Value& v) {
    if (const Value* f=v.field("TagName")) {
        if (!f->s.empty()) return f->s;
        if (const Value* g=f->field("TagName"); g && !g->s.empty()) return g->s;
    }
    if ((v.kind==Kind::name || v.kind==Kind::str) && !v.s.empty()) return v.s;
    if (!v.s.empty()) return v.s;
    const auto tags=tagNames(v);
    return tags.empty() ? std::string() : tags.front();
}
Value tagContainer(const std::string& tag) {
    Value v; v.kind=Kind::structure; v.type="GameplayTagContainer";
    Value tags; tags.kind=Kind::array; tags.name="GameplayTags";
    Value t; t.kind=Kind::name; t.s=tag;
    tags.items.push_back(t);
    v.items.push_back(tags);
    return v;
}

// ---- Chooser evaluation context -----------------------------------------------------------
// The Blueprint context value keeps its inputs in items, in the order AddChooser*Input was
// called: each item is a structure ChooserInput {Kind 0=struct/1=object, Data = original value}.
struct ChooserInput { bool object=false; Value value; };
void addContextInput(Value& ctx,bool object,const Value& v) {
    if (ctx.kind==Kind::unknown) { ctx.kind=Kind::structure; ctx.type="ChooserEvaluationContext"; }
    Value w; w.kind=Kind::structure; w.type="ChooserInput"; w.name="Input";
    Value k=makeInt(object ? 1 : 0); k.name="Kind"; w.items.push_back(k);
    Value d=v; d.name="Data"; w.items.push_back(d);
    ctx.items.push_back(std::move(w));
}
std::vector<ChooserInput> decodeContext(const Value& ctx) {
    std::vector<ChooserInput> out;
    for (const Value& item:ctx.items) {
        ChooserInput in;
        if (item.type=="ChooserInput") {
            const Value* k=item.field("Kind");
            const Value* d=item.field("Data");
            if (!k || !d) continue;
            in.object=integer(*k)!=0;
            in.value=*d;
        } else {
            in.object=item.kind==Kind::object || item.instance!=nullptr;
            in.value=item;
        }
        in.value.name.clear();
        out.push_back(std::move(in));
    }
    return out;
}

struct Binding { std::vector<std::string> chain; int index=0; bool root=true; };
bool bindingOf(const Value& column,Binding& out) {
    const Value* input=column.field("InputValue");
    if (!input) return false;
    const Value* b=input->field("Binding");
    const Value* src=b ? b : input;
    if (const Value* ch=src->field("PropertyBindingChain"))
        for (const Value& n:ch->items) if (!n.s.empty()) out.chain.push_back(n.s);
    if (const Value* ci=src->field("ContextIndex")) out.index=int(integer(*ci));
    if (const Value* rt=src->field("IsBoundToRoot")) out.root=truth(*rt);
    return true;
}
bool readBinding(Machine& vm,const std::vector<ChooserInput>& ctx,const Binding& b,Value& out) {
    if (b.index<0 || std::size_t(b.index)>=ctx.size()) return false;
    const ChooserInput& in=ctx[std::size_t(b.index)];
    if (!in.object) {
        Value cur=in.value;
        for (const std::string& n:b.chain) {
            const Value* nx=cur.field(n.c_str());
            if (!nx) return false;
            cur=*nx; cur.name.clear();
        }
        out=std::move(cur); out.name.clear();
        return true;
    }
    Instance* inst=vm.instance(in.value);
    if (!inst) return false;
    if (b.chain.empty()) { out=in.value; out.name.clear(); return true; }
    Value cur;
    if (!readProp(vm,inst,b.chain[0],cur)) {
        // A first new game in this engine applies the level row without setting these two
        // fields (ResetProgressForNewGame does): their C++ defaults are 1 and false.
        if (b.chain.size()==1 && b.chain[0]=="CurrentGameLevel") { out=makeInt(1); return true; }
        // Story scenes play Fam animations before any match has filled the drinker status.
        if (b.chain.size()==1 && b.chain[0]=="AlcoholCurrent") { out=makeFloat(0); return true; }
        if (b.chain.size()==1 && b.chain[0]=="bIsMultipleOfTenRound") { out=makeBool(false); return true; }
        return false;
    }
    for (std::size_t k=1;k<b.chain.size();++k) {
        if (const Value* f=cur.field(b.chain[k].c_str())) { cur=*f; cur.name.clear(); continue; }
        Instance* next=vm.instance(cur);
        if (!next || !readProp(vm,next,b.chain[k],cur)) return false;
    }
    out=std::move(cur);
    return true;
}
bool writeBinding(Machine& vm,const std::vector<ChooserInput>& ctx,const Binding& b,const Value& val) {
    if (b.index<0 || std::size_t(b.index)>=ctx.size()) return false;
    const ChooserInput& in=ctx[std::size_t(b.index)];
    if (!in.object) return false;
    Instance* inst=vm.instance(in.value);
    if (!inst || b.chain.empty()) return false;
    if (b.chain.size()==1) {
        Value v=val; v.name=b.chain[0];
        inst->values[b.chain[0]]=std::move(v);
        return true;
    }
    return false;
}

// FGameplayTagContainer::HasTag: an element answers a wanted tag that equals it or is its parent
// ("Cheers.1frame" has "Cheers", not the other way round).
bool inlineTagMatch(const std::string& wanted,const std::string& element,bool exact) {
    if (wanted==element) return true;
    if (exact) return false;
    auto child=[](const std::string& x,const std::string& y) {
        return x.size()>y.size() && !x.compare(0,y.size(),y) && x[y.size()]=='.';
    };
    return child(element,wanted);
}
bool tagColumnMatches(const Value& col,const std::vector<std::string>& input,int row) {
    const Value* rows=col.field("RowValues");
    if (!rows || row<0 || std::size_t(row)>=rows->items.size()) return false;
    const std::vector<std::string> rv=tagNames(rows->items[std::size_t(row)]);
    int matchType=0; if (const Value* f=col.field("TagMatchType")) matchType=int(integer(*f));
    int direction=1; if (const Value* f=col.field("TagMatchDirection")) direction=int(integer(*f));
    bool exact=false; if (const Value* f=col.field("bMatchExact")) exact=truth(*f);
    bool invert=false; if (const Value* f=col.field("bInvertMatchingLogic")) invert=truth(*f);
    bool match=false;
    if (direction==1) {                                 // InputInRowValue: input tags are looked for in the row container
        if (matchType==1) {
            match=true;
            for (const std::string& t:input) {
                bool hit=false;
                for (const std::string& r:rv) if (inlineTagMatch(t,r,exact)) { hit=true; break; }
                if (!hit) { match=false; break; }
            }
        } else {
            for (const std::string& t:input)
                for (const std::string& r:rv) if (inlineTagMatch(t,r,exact)) { match=true; break; }
        }
    } else {                                            // RowValueInInput: row tags are looked for in the input container
        if (matchType==1) {
            match=true;
            for (const std::string& r:rv) {
                bool hit=false;
                for (const std::string& t:input) if (inlineTagMatch(r,t,exact)) { hit=true; break; }
                if (!hit) { match=false; break; }
            }
        } else {
            for (const std::string& r:rv)
                for (const std::string& t:input) if (inlineTagMatch(r,t,exact)) { match=true; break; }
        }
    }
    return invert ? !match : match;
}
bool columnMatches(Machine& vm,const Value& col,const std::vector<ChooserInput>& ctx,int row) {
    const std::string& type=col.type;
    if (!type.compare(0,6,"Output")) return true;       // output columns do not take part in row matching
    Binding b;
    if (!bindingOf(col,b)) return false;
    Value val;
    const bool have=readBinding(vm,ctx,b,val);
    if (type=="GameplayTagColumn") {
        return have && tagColumnMatches(col,tagNames(val),row);
    }
    if (type=="FloatRangeColumn" || type=="FloatDistanceColumn") {
        if (!have) return false;
        const Value* rows=col.field("RowValues");
        if (!rows || row<0 || std::size_t(row)>=rows->items.size()) return false;
        double x=number(val);
        if (const Value* wrap=col.field("bWrapInput"); wrap && truth(*wrap)) {
            const Value* lo=col.field("MinValue");
            const Value* hi=col.field("MaxValue");
            const double a=lo ? number(*lo) : 0.0, z=hi ? number(*hi) : 0.0;
            const double span=z-a;
            if (span>0) {
                double y=std::fmod(x-a,span);
                if (y<0) y+=span;
                x=a+y;
            }
        }
        const Value& cell=rows->items[std::size_t(row)];
        const Value* min=cell.field("Min"), *max=cell.field("Max");
        const Value* noMin=cell.field("bNoMin"), *noMax=cell.field("bNoMax");
        if (!noMin || !truth(*noMin)) if (min && x<number(*min)) return false;
        if (!noMax || !truth(*noMax)) if (max && x>number(*max)) return false;
        return true;
    }
    if (type=="BoolColumn" || type=="ChooserColumnBool") {
        const bool v=have && truth(val);
        const Value* rows=col.field("RowValuesWithAny");
        if (!rows) rows=col.field("RowValues");
        if (!rows || row<0 || std::size_t(row)>=rows->items.size()) return false;
        const std::int64_t cell=integer(rows->items[std::size_t(row)]);
        if (cell==2) return true;                       // MatchAny
        if (cell==1) return v;                          // MatchTrue
        return !v;                                      // MatchFalse
    }
    return true;                                        // unsupported column: no restriction
}
void applyOutput(Machine& vm,const Value& col,const std::vector<ChooserInput>& ctx,int row) {
    if (col.type!="OutputFloatColumn" && col.type!="OutputBoolColumn" && col.type!="OutputGameplayTagColumn")
        return;
    Binding b;
    if (!bindingOf(col,b)) return;
    Value val;
    if (col.type=="OutputBoolColumn") {
        const Value* rows=col.field("RowValues");
        bool x=false;
        if (rows && row>=0 && std::size_t(row)<rows->items.size()) x=truth(rows->items[std::size_t(row)]);
        else if (const Value* fb=col.field("FallbackValue")) x=truth(*fb);
        val=makeBool(x);
    } else if (col.type=="OutputFloatColumn") {
        const Value* rows=col.field("RowValues");
        double x=0;
        if (rows && row>=0 && std::size_t(row)<rows->items.size()) x=number(rows->items[std::size_t(row)]);
        else if (const Value* fb=col.field("FallbackValue")) x=number(*fb);
        // CurrentPhase is an Int32 property of BCS_MainGameSubsystem (row values are whole numbers).
        val=makeInt(static_cast<std::int64_t>(std::llround(x)));
    } else {
        const Value* rows=col.field("RowValues");
        if (!rows || row<0 || std::size_t(row)>=rows->items.size()) return;
        val=rows->items[std::size_t(row)];
    }
    writeBinding(vm,ctx,b,val);
}

Value resolveAssetValue(Machine& vm,const Value& a) {
    if (a.instance || a.object>=0) { Value v=a; v.name.clear(); return v; }
    if (!a.s.empty() && a.s!="None") {
        Value ref=a; ref.name.clear();
        const int id=vm.resolve(ref);
        if (id>=0) { Value v; v.kind=Kind::object; v.object=id; return v; }
        return ref;
    }
    return Value{};
}
Value evaluateChooser(Machine& vm,int tableObj,const std::vector<ChooserInput>& ctx,int depth,bool& ok);

Value evaluateChooserResult(Machine& vm,const Value& res,const std::vector<ChooserInput>& ctx,int depth,bool& ok) {
    if (depth>16) return {};
    if (const Value* ch=res.field("Chooser")) {
        const int next=resolveRef(vm,*ch);
        if (next<0) return {};
        return evaluateChooser(vm,next,ctx,depth+1,ok);
    }
    if (const Value* asset=res.field("Asset")) {
        Value v=resolveAssetValue(vm,*asset);
        ok=v.object>=0 || v.instance!=nullptr;
        return v;
    }
    return {};
}
Value evaluateChooser(Machine& vm,int tableObj,const std::vector<ChooserInput>& ctx,int depth,bool& ok) {
    ok=false;
    if (tableObj<0 || depth>16) return {};
    const auto& o=vm.objects;
    const Value* cooked=o.property(tableObj,"CookedResults");
    const Value* columns=o.property(tableObj,"ColumnsStructs");
    const Value* fallback=o.property(tableObj,"FallbackResult");
    const int rows=cooked ? int(cooked->items.size()) : 0;
    int chosen=-1;
    for (int r=0;r<rows && chosen<0;++r) {
        bool match=true;
        if (columns) for (const Value& col:columns->items) {
            if (col.kind!=Kind::structure) continue;
            if (!columnMatches(vm,col,ctx,r)) { match=false; break; }
        }
        if (match) chosen=r;
    }
    if (chosen>=0) {
        if (columns) for (const Value& col:columns->items)
            if (col.kind==Kind::structure) applyOutput(vm,col,ctx,chosen);
        if (cooked && std::size_t(chosen)<cooked->items.size())
            return evaluateChooserResult(vm,cooked->items[std::size_t(chosen)],ctx,depth,ok);
        return {};
    }
    if (fallback) return evaluateChooserResult(vm,*fallback,ctx,depth,ok);
    return {};
}

// ---- Fam helper data ----------------------------------------------------------------------
std::int64_t famTableLevelOf(Machine& vm) {
    auto propInt=[&vm](Instance* i,const char* n,std::int64_t def)->std::int64_t {
        Value v;
        return readProp(vm,i,n,v) ? integer(v) : def;
    };
    Instance* p=vm.wrap(std::string("BCS_PlayerProgressSubsystem"));
    const std::int64_t cur=std::max<std::int64_t>(1,propInt(p,"CurrentGameLevel",1));
    vm.require("/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule");
    const int rule=vm.objects.find("/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule","DA_MainGameRule");
    if (rule>=0) {
        const Value* levels=vm.objects.property(rule,"GameLevelDatas");
        if (levels && cur>=1 && cur<=std::int64_t(levels->items.size())) {
            const Value& level=levels->items[std::size_t(cur-1)];
            const int levelObj=resolveRef(vm,level);
            const Value* rounds=levelObj>=0 ? vm.objects.property(levelObj,"Rounds") : nullptr;
            if (rounds && !rounds->items.empty()) {
                std::int64_t idx=std::max<std::int64_t>(1,propInt(p,"CurrentLevelWinCount",0)+1);
                idx=std::min<std::int64_t>(idx,std::int64_t(rounds->items.size()));
                const Value& round=rounds->items[std::size_t(idx-1)];
                const Value* f=round.field("FamTableLevel");
                const std::int64_t table=f ? integer(*f) : 0;
                // The challenge: the first match of an internal level is one of level 4 (0x144E0ADD0).
                if (cur==std::int64_t(levels->items.size()) && propInt(p,"bChallengeBattleUsesLevel4",0) && propInt(p,"ChallengeBattleRound",0)==propInt(p,"CurrentLevelWinCount",0)+1) return 4;
                if (table>0) return table;
            }
        }
    }
    return cur;
}
} // namespace
std::int64_t MainGame::famTableLevel() const { return famTableLevelOf(*vm); }
namespace {
Value resolvedObjectValue(Machine& vm,const Value& v) {
    if (v.object>=0 || v.instance) return v;
    if (!v.s.empty()) {
        Value ref; ref.s=v.s;
        const int id=vm.resolve(ref);
        if (id>=0) { Value out; out.kind=Kind::object; out.object=id; return out; }
    }
    return v;
}
double mediaDurationOf(Machine& vm,const Value& sourceArg) {
    Value source=resolvedObjectValue(vm,sourceArg);
    if (source.object<0) return 0.0;
    Instance* player=vm.wrap(std::string("FamDurationMediaPlayer"));
    auto invoke=[&vm](const char* key,Instance* self,Value* a0,Value& r)->bool {
        const auto it=vm.natives.find(key);
        if (it==vm.natives.end()) return false;
        std::vector<Value*> args;
        if (a0) args.push_back(a0);
        const std::string k=key;
        const std::string name=k.substr(k.find('.')==std::string::npos ? 0 : k.find('.')+1);
        Call c{vm,self,args,r,name,&k};
        it->second(c);
        return true;
    };
    Value r;
    if (!invoke("MediaPlayer.OpenSource",player,&source,r)) return 0.0;
    Value d; d.kind=Kind::float64; d.f=0;
    invoke("MediaPlayer.GetDuration",player,nullptr,d);
    const double seconds=number(d);
    Value ignored;
    invoke("MediaPlayer.Close",player,nullptr,ignored);
    return seconds;
}
double flipbookDurationOf(Machine& vm,const Value& flipbookArg) {
    const Value fb=resolvedObjectValue(vm,flipbookArg);
    const int obj=resolveRef(vm,fb);
    if (obj<0) return 0.0;
    double fps=15.0;
    if (const Value* rate=vm.objects.property(obj,"FramesPerSecond"))
        if (rate->kind!=Kind::unknown && number(*rate)>0) fps=number(*rate);
    double frames=0;
    if (const Value* keys=vm.objects.property(obj,"KeyFrames"))
        for (const Value& e:keys->items) {
            const Value* run=e.field("FrameRun");
            frames+=run ? number(*run) : 1.0;
        }
    return frames/fps;
}
}

pv::vm::Instance* MainGame::famBartender() {
    Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
    Value v;
    if (sub && readProp(*vm,sub,"Bartender",v)) {
        if (Instance* a=vm->instance(v)) return a;
    }
    for (Instance* a:actors)
        if (a && !a->destroyed && (a->cls=="BP_BT0000_C" || vm->isA(a,"BCS_Drinker_Bartender"))) return a;
    return nullptr;
}

void MainGame::tickFam(double dt) {
    if (!vm) return;
    // State update and event collection are separate: a Blueprint handler can start or replace
    // another playback from inside the broadcast, which would invalidate references into the list.
    std::vector<std::pair<Instance*,const char*>> events;
    // The ability task always ends with OnFinished, after OnPlayed (0x144D43C60): also without an
    // animation and when another one has taken its place. The async action says nothing then.
    auto taskEnds=[&](Instance* a,bool played) {
        if (!a || a->cls!="BCS_AbilityTask_PlayFamAnimation") return;
        if (!played) events.push_back({a,"OnPlayed"});
        events.push_back({a,"OnFinished"});
    };
    for (Instance* a:famFailed) taskEnds(a,false);
    famFailed.clear();
    const bool late=famPictureLate;
    famPictureLate=false;
    for (std::size_t k=0;k<famPlaybacks.size();) {
        FamPlayback& p=famPlaybacks[k];
        if (p.superseded || p.done || (p.actor && std::find(actors.begin(),actors.end(),p.actor)==actors.end())) {
            if (!p.done) taskEnds(p.action,p.played);
            famPlaybacks.erase(famPlaybacks.begin()+std::ptrdiff_t(k));
            continue;
        }
        if (!p.played) {
            p.played=true;
            p.elapsed=0;
            // First frame (HandlePlayed of PlayFamAnimNoVoice/KeepCamera): start the separate
            // Script flow, the player hand animation and apply CameraOffsetOnPlay at once.
            famObjectsStart(p);
            if (p.script>=0 && chobi) chobi->start(p.script,p.scriptArgs,true);
            if (!p.playerAnimPath.empty()) playPlayerAnim(p.playerAnimPath,p.playerAnimMaxFrame,false,p.playerAnimAutoRemove);
            if (p.cameraOffsetOnPlay && chobi) {
                for (int i=0;i<3;++i) chobi->camOffset[i]=p.cameraOffset[i];
                for (int i=0;i<6;++i) { chobi->camFrom[i]=chobi->camOffset[i]; chobi->camTo[i]=chobi->camOffset[i]; }
                chobi->camTime=0; chobi->camLength=0; chobi->playerMoved=true;
            }
            events.push_back({p.action,"OnPlayed"});
            if (p.delayFrames>0) p.resumeAt=double(p.delayFrames)/24.0;
        } else if (late && p.elapsed<=0 && p.waited<famPictureWait) {
            p.waited+=dt;                                   // a movie starts with its first picture
        } else {
            p.elapsed+=dt;
        }
        if (p.resumeAt>=0 && !p.resumed && p.elapsed>=p.resumeAt) {
            p.resumed=true;
            events.push_back({p.action,"OnResumed"});
        }
        if (p.actor) {
            double t=p.elapsed;
            if (p.duration>0) {
                if (p.loop) { t=std::fmod(t,p.duration); if (t<0) t+=p.duration; }
                else if (t>p.duration) t=p.duration;
            }
            Value tv=makeFloat(t); tv.name="@famAnimationTime";
            p.actor->values["@famAnimationTime"]=std::move(tv);
        }
        if (!p.loop && p.elapsed>=p.duration && !p.done) {
            p.done=true;
            if (vm->trace) vm->trace("fam animation done "+p.asset);
            events.push_back({p.action,"OnFinished"});
            famPlaybacks.erase(famPlaybacks.begin()+std::ptrdiff_t(k));
            continue;
        }
        ++k;
    }
    famObjectsTick(dt);
    for (auto& [action,event]:events) {
        if (!action || action->destroyed) continue;
        const bool isTask=action->cls=="BCS_AbilityTask_PlayFamAnimation";
        if (isTask && !taskOf(action)) continue;            // its ability has ended
        const bool last=isTask && event==std::string("OnFinished");
        if (last) for (std::size_t k=0;k<pending.size();++k) if (pending[k].task==action) {
            pending.erase(pending.begin()+std::ptrdiff_t(k));
            break;
        }
        const auto it=action->values.find(event);
        if (it==action->values.end()) continue;
        if (isTask && vm->trace) vm->trace("task "+action->cls+" "+event);
        const Value delegate=it->second;
        vm->broadcast(delegate);
    }
}

// ---- AnimationObjects of the data asset (R087) -------------------------------------------------
// Each object runs a gameplay ability on the actor of Fam. What these abilities do is read off
// their Blueprints: GA_MainGame_FamAnim_Offset moves the actor by Offset and back at its end,
// _Timeline adds a CurveVector to its place (again and again with bLoop), _RunEventScript runs
// BP_EventScriptCommand_Camera_PlayOffsetAnimation, the curve of the camera offset times Scale.
// BCS_FamAnimationObject_DisplayTransform moves and scales the picture components from StartTime
// on (linear blends: an assumption, the native code was not found). An object ends with the first
// frame of the next animation, or with its own one without bKeepAliveUntilNextPlayback.
void MainGame::famObjectsStart(const FamPlayback& p) {
    famObjects.clear();                                     // 0x144D9EEC0
    if (p.dataAsset<0 || p.noObjects) return;
    const Value* refs=vm->objects.property(p.dataAsset,"AnimationObjects");
    if (!refs) return;
    std::vector<int> list;
    for (const Value& v:refs->items) list.push_back(resolveRef(*vm,v));
    for (int object:list) {
        if (object<0) continue;
        const std::string cls=vm->objects.all[std::size_t(object)].cls;
        Value self;
        self.kind=Kind::object;
        self.object=object;
        Instance* o=vm->instance(self);
        if (!o) continue;
        auto real=[&](const char* n,double other) { Value v; return readProp(*vm,o,n,v) ? number(v) : other; };
        auto flag=[&](const char* n,bool other) { Value v; return readProp(*vm,o,n,v) ? truth(v) : other; };
        auto vec=[&](const char* n,double* out) {
            Value v;
            if (!readProp(*vm,o,n,v)) return;
            const char* axis[3]={"X","Y","Z"};
            for (int i=0;i<3;++i) if (const Value* f=v.field(axis[i])) out[i]=number(*f);
        };
        auto curve=[&](Instance* from,const char* n,FamObject& to) {
            Value v;
            const int asset=readProp(*vm,from,n,v) ? resolveRef(*vm,v) : -1;
            if (asset<0 || !timelineDecodeCurve(asset,1,to.keys)) return false;
            for (const auto& keys:to.keys) if (!keys.empty()) to.length=std::max(to.length,keys.back().time);
            return to.length>0;
        };
        FamObject f;
        if (cls=="BP_FamAnim_Offset_C") { f.kind=1; f.keep=flag("bKeepAliveUntilNextPlayback",true); vec("Offset",f.offset); }
        else if (cls=="BP_FamAnim_Timeline_C") {
            f.kind=curve(o,"CurveVector",f) ? 2 : 0;
            f.keep=flag("bKeepAliveUntilNextPlayback",true);
            f.loop=flag("bLoop",false);
        } else if (cls=="BCS_FamAnimationObject_DisplayTransform") {
            f.kind=3;
            f.keep=flag("bKeepAliveUntilNextPlayback",false);
            f.start=real("StartTime",0);
            f.end=real("EndTime",0);
            f.in=real("BlendInTime",0.1);
            f.out=real("BlendOutTime",0.1);
            f.scale=real("ScaleMultiplier",1);
            vec("LocationOffset",f.offset);
        } else if (cls=="BP_FamAnim_RunEventScript_C" && !p.keepCamera) {
            Value v;
            const int script=readProp(*vm,o,"EventScript",v) ? resolveRef(*vm,v) : -1;
            const Value* commands=script>=0 ? vm->objects.property(script,"Commands") : nullptr;
            std::vector<Value> found;
            if (commands) found.assign(commands->items.begin(),commands->items.end());
            for (const Value& c:found) {
                Instance* command=vm->instance(c);
                FamObject shake;
                Value scale;
                if (!command || !curve(command,"Camera Offset Cuve",shake)) continue;
                shake.kind=4;
                shake.scale=readProp(*vm,command,"Scale",scale) ? number(scale) : 1;
                famCamera=std::move(shake);
            }
        }
        if (vm->trace) vm->trace("fam object "+cls+(f.kind ? "" : " (no place)")+(f.length>0 ? " curve "+std::to_string(f.length)+" s" : ""));
        if (f.kind) famObjects.push_back(std::move(f));
    }
}
void MainGame::famObjectsTick(double dt) {
    bool playing=false;
    for (const auto& p:famPlaybacks) playing|=!p.done && !p.superseded;
    const double before[7]={famShift[0],famShift[1],famShift[2],famPart[0],famPart[1],famPart[2],famScale};
    for (int i=0;i<3;++i) famShift[i]=famPart[i]=0;
    famScale=1;
    for (std::size_t k=0;k<famObjects.size();) {
        FamObject& f=famObjects[k];
        if (!playing && !f.keep) { famObjects.erase(famObjects.begin()+std::ptrdiff_t(k)); continue; }
        f.time+=dt;
        if (f.kind==1) for (int i=0;i<3;++i) famShift[i]+=f.offset[i];
        if (f.kind==2) {
            const double t=f.loop && f.length>0 ? std::fmod(f.time,f.length) : std::min(f.time,f.length);
            for (std::size_t i=0;i<3 && i<f.keys.size();++i) if (!f.keys[i].empty()) famShift[i]+=timelineEval(f.keys[i],t);
        }
        if (f.kind==3) {
            double a=f.time<f.start ? 0 : f.in>0 ? std::min(1.0,(f.time-f.start)/f.in) : 1;
            if (f.end>f.start && f.time>f.end) a=f.out>0 ? std::max(0.0,1-(f.time-f.end)/f.out) : 0;
            for (int i=0;i<3;++i) famPart[i]+=f.offset[i]*a;
            famScale*=1+(f.scale-1)*a;
        }
        ++k;
    }
    famMoving=before[6]!=famScale;
    for (int i=0;i<3;++i) famMoving|=before[i]!=famShift[i] || before[3+i]!=famPart[i];
    if (famCamera.kind==4 && chobi) {
        famCamera.time=std::min(famCamera.length,famCamera.time+dt);
        for (std::size_t i=0;i<3 && i<famCamera.keys.size();++i)
            chobi->camOffset[i]=famCamera.keys[i].empty() ? 0 : timelineEval(famCamera.keys[i],famCamera.time)*famCamera.scale;
        chobi->playerMoved=true;
        if (famCamera.time>=famCamera.length) famCamera.kind=0;
    }
}
void MainGame::famPreopen(Instance*) {}
void MainGame::famActivate(Instance* action) {
    const auto it=vm->natives.find("BCS_AsyncAction_PlayFamAnimation.Activate");
    if (!action || it==vm->natives.end()) return;
    std::vector<Value*> none;
    Value result;
    const std::string key=it->first;
    Call c{*vm,action,none,result,"Activate",&key};
    it->second(c);
    if (action->values.count("@famFinished")) famFailed.push_back(action);
}

void MainGame::attachFam() {
    Machine& m=*vm;
    auto sub=[this] { return vm->wrap(std::string("BCS_MainGameSubsystem")); };
    auto progress=[this] { return vm->wrap(std::string("BCS_PlayerProgressSubsystem")); };
    auto famActor=[this] { return famBartender(); };
    auto statusOf=[this,famActor]() -> Instance* {
        Instance* a=famActor();
        Value v;
        if (a && readProp(*vm,a,"DrinkerStatus",v)) if (Instance* s=vm->instance(v)) return s;
        return vm->wrap(std::string("BCS_DrinkerStatusComponent"));
    };
    auto chooserTable=[this,famActor]() -> int {
        const std::string ruleFor="/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule";
        vm->require(ruleFor);
        const int rule=vm->objects.find(ruleFor,"DA_MainGameRule");
        if (rule>=0) if (const Value* t=vm->objects.property(rule,"FamAnimationChooserTable")) {
            const int id=resolveRef(*vm,*t);
            if (id>=0) return id;
        }
        if (Instance* a=famActor()) {
            Value v;
            if (readProp(*vm,a,"AnimationChooserTable",v)) return resolveRef(*vm,v);
        }
        return -1;
    };
    auto evaluateTop=[this](int table,const std::vector<ChooserInput>& inputs) -> Value {
        Value res; bool ok=false;
        if (table>=0) res=evaluateChooser(*vm,table,inputs,0,ok);
        if (vm->trace) {
            const std::string tn=table>=0 ? vm->objects.all[std::size_t(table)].name : std::string("none");
            vm->trace("chooser "+tn+" -> "+nameOf(*vm,res));
        }
        return res;
    };

    // ---- ChooserFunctionLibrary ------------------------------------------------------------
    m.natives["ChooserFunctionLibrary.MakeChooserEvaluationContext"]=[](Call& c) {
        Value v; v.kind=Kind::structure; v.type="ChooserEvaluationContext";
        c.result=std::move(v);
    };
    m.natives["ChooserFunctionLibrary.AddChooserStructInput"]=[this](Call& c) {
        if (c.args.empty() || !c.args[0]) return;
        addContextInput(*c.args[0],false,arg(c,1));
    };
    m.natives["ChooserFunctionLibrary.AddChooserObjectInput"]=[this](Call& c) {
        if (c.args.empty() || !c.args[0]) return;
        addContextInput(*c.args[0],true,arg(c,1));
    };
    m.natives["ChooserFunctionLibrary.MakeEvaluateChooser"]=[this](Call& c) {
        Value v; v.kind=Kind::structure; v.type="EvaluateChooser";
        Value ch=arg(c,0); ch.name="Chooser"; v.items.push_back(std::move(ch));
        c.result=std::move(v);
    };
    m.natives["ChooserFunctionLibrary.EvaluateObjectChooserBase"]=[this,evaluateTop](Call& c) {
        const Value& ctx=arg(c,0);
        const Value& eval=arg(c,1);
        const Value* cv=eval.field("Chooser");
        const int table=cv ? resolveRef(*vm,*cv) : resolveRef(*vm,eval);
        const std::vector<ChooserInput> inputs=decodeContext(ctx);
        c.result=evaluateTop(table,inputs);
    };

    // ---- BCS_AsyncAction_PlayFamAnimation --------------------------------------------------
    auto makeAction=[this](const Value& tag,const Value& overrideAsset,std::int64_t delayFrames) -> Instance* {
        Instance* a=make(-1,-1,"BCS_AsyncAction_PlayFamAnimation");
        set(a,"@animTag",makeString(tagOf(tag)));
        set(a,"@delayFrames",makeInt(std::max<std::int64_t>(0,delayFrames)));
        if (overrideAsset.kind!=Kind::unknown || overrideAsset.object>=0 || overrideAsset.instance || !overrideAsset.s.empty()) {
            Value ov=overrideAsset; ov.name="@overrideDataAsset";
            a->values["@overrideDataAsset"]=std::move(ov);
        }
        return a;
    };
    m.natives["BCS_AsyncAction_PlayFamAnimation.PlayFamAnimation"]=[this,makeAction](Call& c) {
        const std::int64_t frames=integer(arg(c,2));
        c.result=makeObject(makeAction(arg(c,1),Value{},frames));
    };
    m.natives["BCS_AsyncAction_PlayFamAnimation.PlayFamAnimationByDataAsset"]=[this,makeAction](Call& c) {
        const std::int64_t frames=integer(arg(c,2));
        c.result=makeObject(makeAction(Value{},arg(c,1),frames));
    };
    m.natives["BCS_AsyncAction_PlayFamAnimation.Activate"]=[this,sub,progress,famActor,statusOf,chooserTable,evaluateTop](Call& c) {
        Instance* action=c.self;
        if (!action || action->values.count("@famActivated")) return;
        action->values["@famActivated"]=makeBool(true);
        const Value* ov=action->values.count("@overrideDataAsset") ? &action->values["@overrideDataAsset"] : nullptr;
        Value chosen;
        if (ov && (ov->object>=0 || ov->instance || !ov->s.empty())) {
            chosen=*ov;
        } else {
            Value tv; tv.kind=Kind::name; tv.s=action->values.count("@animTag") ? action->values["@animTag"].s : std::string();
            std::vector<ChooserInput> inputs;
            ChooserInput in0; in0.object=false; in0.value=tagContainer(tagOf(tv)); inputs.push_back(std::move(in0));
            ChooserInput in1; in1.object=true; in1.value=makeObject(statusOf()); inputs.push_back(std::move(in1));
            ChooserInput in2; in2.object=true; in2.value=makeObject(progress()); inputs.push_back(std::move(in2));
            ChooserInput in3; in3.object=true; in3.value=makeObject(sub()); inputs.push_back(std::move(in3));
            const int table=chooserTable();
            // x64 0x144D4A040: during the evaluation CurrentGameLevel is temporarily replaced by
            // GetFamTableLevel (0x144E0AE40) and restored afterwards.
            Instance* p=progress();
            Value saved; const bool had=readProp(*vm,p,"CurrentGameLevel",saved);
            set(p,"CurrentGameLevel",makeInt(famTableLevelOf(*vm)));
            chosen=evaluateTop(table,inputs);
            if (had) set(p,"CurrentGameLevel",saved);
            else p->values.erase("CurrentGameLevel");
        }
        const int assetObj=resolveRef(*vm,chosen);
        if (assetObj<0 || !vm->objects.isA(vm->objects.all[std::size_t(assetObj)].cls,"BCS_FamAnimationDataAsset")) {
            action->values["@famFinished"]=makeBool(true);
            return;
        }
        const Value* data=vm->objects.property(assetObj,"FamAnimationData");
        if (!data) { action->values["@famFinished"]=makeBool(true); return; }
        const std::string kind=data->type;
        bool loop=false;
        double duration=0;
        if (kind=="BCS_FamAnimationData_MediaSource") {
            if (const Value* src=data->field("MediaSource")) duration=mediaDurationOf(*vm,*src);
            int loopOpt=0;
            if (const Value* opts=data->field("MediaPlayerOptions"))
                if (const Value* l=opts->field("Loop")) loopOpt=int(integer(*l));
            if (loopOpt==1) loop=true;
            else if (loopOpt==2) loop=false;
            else loop=false;                               // MediaPlayer asset default Loop=false
        } else if (kind=="BCS_FamAnimationData_Flipbook") {
            const Value* front=data->field("FlipbookFront");
            const Value* back=data->field("FlipbookBack");
            if (front) duration=flipbookDurationOf(*vm,*front);
            if (duration<=0 && back) duration=flipbookDurationOf(*vm,*back);
            if (const Value* l=data->field("bLooping")) loop=truth(*l);
        } else {
            action->values["@famFinished"]=makeBool(true);
            return;
        }
        const std::string assetName=vm->objects.all[std::size_t(assetObj)].name;
        const std::string assetPath=vm->objects.fullName(assetObj);
        Instance* actor=famActor();
        if (actor) {
            set(actor,"@famAnimation",makeString(assetPath));
            set(actor,"@famAnimationTime",makeFloat(0.0));
            set(actor,"@famAnimationDuration",makeFloat(duration));
            set(actor,"@famAnimationLoop",makeBool(loop));
        }
        famPlaybacks.erase(std::remove_if(famPlaybacks.begin(),famPlaybacks.end(),
            [](const FamPlayback& p) { return p.superseded || p.done; }),famPlaybacks.end());
        for (auto& p:famPlaybacks) p.superseded=true;
        FamPlayback pb;
        pb.action=action;
        pb.actor=actor;
        pb.asset=assetName;
        pb.path=assetPath;
        pb.dataAsset=assetObj;
        if (const Value* own=vm->objects.property(assetObj,"Script")) pb.script=resolveRef(*vm,*own);
        if (const Value* own=vm->objects.property(assetObj,"ScriptArgs")) pb.scriptArgs=*own;
        pb.duration=duration;
        pb.loop=loop;
        pb.delayFrames=int(std::max<std::int64_t>(0,integer(action->values.count("@delayFrames") ? action->values["@delayFrames"] : makeInt(0))));
        famPlaybacks.push_back(std::move(pb));
        if (vm->trace) vm->trace("fam animation "+assetName+" "+std::to_string(duration)+" s");
    };

    // ---- Chobi conditions of the Fam table / phase (R048) ----------------------------------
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
    chobiConditions["BCS_ChobiCondition_CurrentPhase"]=[this,sub,compareOp](int object) {
        const Value* cp=sub() ? vm->get(sub(),"CurrentPhase") : nullptr;
        const std::int64_t phase=cp && cp->kind!=Kind::unknown ? integer(*cp) : 0;
        const Value* value=vm->objects.property(object,"Value");
        const Value* op=vm->objects.property(object,"Op");
        const std::int64_t target=value && value->kind!=Kind::unknown ? integer(*value) : 0;
        const std::int64_t code=op && op->kind!=Kind::unknown ? integer(*op) : 0;
        return compareOp(phase,code,target);
    };
    chobiConditions["BCS_ChobiCondition_FamTableLevel"]=[this,compareOp](int object) {
        const std::int64_t level=famTableLevelOf(*vm);
        const Value* value=vm->objects.property(object,"Value");
        const Value* op=vm->objects.property(object,"Op");
        const std::int64_t target=value && value->kind!=Kind::unknown ? integer(*value) : 0;
        const std::int64_t code=op && op->kind!=Kind::unknown ? integer(*op) : 0;
        return compareOp(level,code,target);
    };
    // Value is a percentage, Op a comparison: >= 50 by default (native constructor, R083).
    chobiConditions["BCS_ChobiCondition_FamAlcoholPercent"]=[this,statusOf,compareOp](int object) {
        Instance* s=statusOf();
        const Value* cur=s ? vm->get(s,"AlcoholCurrent") : nullptr;
        const Value* mx=s ? vm->get(s,"AlcoholMax") : nullptr;
        const std::int64_t c=cur && cur->kind!=Kind::unknown ? integer(*cur) : 0;
        const std::int64_t m=mx && mx->kind!=Kind::unknown ? integer(*mx) : 0;
        const Value* value=vm->objects.property(object,"Value");
        const Value* op=vm->objects.property(object,"Op");
        const std::int64_t target=value && value->kind!=Kind::unknown ? integer(*value) : 50;
        const std::int64_t code=op && op->kind!=Kind::unknown ? integer(*op) : 5;
        return m>0 && compareOp(c*100,code,target*m);
    };

    m.tickers.push_back([this](double dt) { if (!vm->paused) tickFam(dt); });
}
}

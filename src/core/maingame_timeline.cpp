// TimelineComponent of Blueprint actors (R035): PlayFromStart, Play, Reverse, ReverseFromEnd,
// Stop, SetNewTime, SetPlayRate, SetPlaybackPosition and the per-tick update of float, vector and
// linear colour tracks into the Blueprint's variables, then the update and finished functions.
// The timeline state is built from the level component's TheTimeline struct (level actors) or
// from the class's TimelineTemplate (spawned actors, see MainGame::createComponents). Curve keys
// are read from the export body: the cooked RichCurveKey array stores packed 27-byte records
// (3 enum bytes + 6 floats), which the general property loader does not decode. RichCurve
// evaluation is constant/linear/cubic Hermite by key interpolation mode, clamped at the ends.
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace pv::game {
using namespace pv::vm;
using pv::io::Byte;
using pv::io::Kind;
using pv::io::Objects;
using pv::io::Object;
using pv::io::Value;

namespace {
Value& arg(Call& c,std::size_t i) { static Value none; none=Value{}; return i<c.args.size() && c.args[i] ? *c.args[i] : none; }

std::string timelineLabel(const Instance* actor,const std::string& name) {
    return (actor ? actor->cls : std::string("?"))+"."+name;
}

// ---- raw RichCurve export reader ----------------------------------------------------------
struct RawKey { double time=0,value=0,arrive=0,leave=0; int interp=0; };
struct RawCurve { std::vector<RawKey> keys; };

struct Cursor {
    const Byte* p=nullptr;
    const Byte* end=nullptr;
    bool ok=true;
    bool need(std::size_t k) { if (!ok || std::size_t(end-p)<k) { ok=false; return false; } return true; }
    unsigned u16() { if (!need(2)) return 0; const unsigned v=unsigned(p[0])|(unsigned(p[1])<<8); p+=2; return v; }
    unsigned u8() { if (!need(1)) return 0; return *p++; }
    std::int32_t i32() {
        if (!need(4)) return 0;
        const std::uint32_t v=std::uint32_t(p[0])|(std::uint32_t(p[1])<<8)|(std::uint32_t(p[2])<<16)|(std::uint32_t(p[3])<<24);
        p+=4;
        return std::int32_t(v);
    }
    float f32() { if (!need(4)) return 0; float f=0; std::memcpy(&f,p,4); p+=4; return f; }
};
float readF32(const Byte* p) { float f=0; std::memcpy(&f,p,4); return f; }
struct Frag { int skip; bool zero; int count; };
struct Header { std::vector<Frag> frags; std::vector<Byte> mask; };

bool readHeader(Cursor& c,Header& h) {
    for (;;) {
        const unsigned v=c.u16();
        if (!c.ok) return false;
        h.frags.push_back({int(v&0x7f),(v&0x80)!=0,int(v>>9)});
        if (v&0x100) break;
        if (h.frags.size()>4096) return false;
    }
    std::size_t zeroBits=0;
    for (auto& f:h.frags) if (f.zero) zeroBits+=std::size_t(f.count);
    if (zeroBits) {
        const std::size_t width=zeroBits<=8 ? 1 : zeroBits<=16 ? 2 : 4*((zeroBits+31)/32);
        if (!c.need(width)) return false;
        h.mask.assign(c.p,c.p+width);
        c.p+=width;
    }
    return true;
}
template <class F>
bool eachProperty(const Header& h,F f) {
    std::size_t index=0,bit=0;
    for (auto& fr:h.frags) {
        index+=std::size_t(fr.skip);
        for (int k=0;k<fr.count;++k) {
            bool zero=false;
            if (fr.zero) {
                if (bit/8<h.mask.size()) zero=((h.mask[bit/8]>>(bit%8))&1)!=0;
                ++bit;
            }
            if (!f(int(index),zero)) return false;
            ++index;
        }
    }
    return true;
}

// A RichCurve struct: unversioned header of [Keys, DefaultValue, PreInfinityExtrap,
// PostInfinityExtrap]; only the keys matter for timeline playback. Their array elements are
// packed native FRichCurveKey records, no per-element header:
//   u8 InterpMode, u8 TangentMode, u8 TangentWeightMode, float Time, Value, ArriveTangent,
//   ArriveTangentWeight, LeaveTangent, LeaveTangentWeight (27 bytes).
bool parseRichCurve(Cursor& c,RawCurve& out) {
    Header h;
    if (!readHeader(c,h)) return false;
    bool ok=true;
    if (!eachProperty(h,[&](int index,bool zero) {
        if (zero) return true;
        if (index==0) {
            const std::int32_t n=c.i32();
            if (!c.ok || n<0 || n>1000000) return false;
            out.keys.reserve(std::size_t(n));
            for (std::int32_t i=0;i<n && c.ok;++i) {
                if (!c.need(27)) return false;
                const Byte* q=c.p;
                c.p+=27;
                RawKey key;
                key.interp=q[0];
                key.time=readF32(q+3);
                key.value=readF32(q+7);
                key.arrive=readF32(q+11);
                key.leave=readF32(q+19);
                out.keys.push_back(key);
            }
            return c.ok;
        }
        if (index==1) { c.f32(); return c.ok; }
        if (index==2 || index==3) { c.u8(); return c.ok; }
        return false;
    })) ok=false;
    if (!ok || !c.ok) return false;
    std::stable_sort(out.keys.begin(),out.keys.end(),[](const RawKey& a,const RawKey& b) { return a.time<b.time; });
    return true;
}

bool decodeRawCurve(const std::string& cls,const Byte* data,std::size_t size,int kind,
                    std::vector<std::vector<RawKey>>& out) {
    const std::size_t count=kind==0 ? 1 : kind==1 ? 3 : 4;
    out.assign(count,{});
    Cursor c{data,data+size,true};
    Header h;
    if (!readHeader(c,h)) return false;
    bool ok=true;
    if (!eachProperty(h,[&](int index,bool zero) {
        if (zero) return true;
        if (cls=="CurveFloat") {
            if (index==0) {
                RawCurve rc;
                if (!parseRichCurve(c,rc)) return false;
                out[0]=std::move(rc.keys);
                return true;
            }
            if (index==1) { c.u8(); return c.ok; }
        } else if (cls=="CurveVector") {
            if (index>=0 && index<3) {
                RawCurve rc;
                if (!parseRichCurve(c,rc)) return false;
                out[std::size_t(index)]=std::move(rc.keys);
                return true;
            }
        } else if (cls=="CurveLinearColor") {
            if (index>=0 && index<4) {
                RawCurve rc;
                if (!parseRichCurve(c,rc)) return false;
                out[std::size_t(index)]=std::move(rc.keys);
                return true;
            }
            if (index>=4 && index<11) { c.f32(); return c.ok; }
        }
        return false;
    })) ok=false;
    return ok && c.ok;
}

void readParsedKeys(const Value* keys,std::vector<RawKey>& out) {
    if (!keys) return;
    for (const Value& item:keys->items) {
        RawKey key;
        if (const Value* v=item.field("Time")) key.time=number(*v);
        if (const Value* v=item.field("Value")) key.value=number(*v);
        if (const Value* v=item.field("InterpMode")) key.interp=int(integer(*v));
        if (const Value* v=item.field("ArriveTangent")) key.arrive=number(*v);
        if (const Value* v=item.field("LeaveTangent")) key.leave=number(*v);
        out.push_back(key);
    }
    std::stable_sort(out.begin(),out.end(),[](const RawKey& a,const RawKey& b) { return a.time<b.time; });
}

bool decodeValueCurve(const Objects& o,int object,int kind,std::vector<std::vector<RawKey>>& out) {
    if (object<0 || std::size_t(object)>=o.all.size()) return false;
    const Object& ob=o.all[std::size_t(object)];
    const std::size_t count=kind==0 ? 1 : kind==1 ? 3 : 4;
    out.assign(count,{});
    if (ob.cls=="CurveFloat") {
        for (const Value& v:ob.props) if (v.name=="FloatCurve") readParsedKeys(v.field("Keys"),out[0]);
        return true;
    }
    if (ob.cls=="CurveVector" || ob.cls=="CurveLinearColor") {
        std::size_t next=0;
        for (const Value& v:ob.props) {
            if (v.name.compare(0,11,"FloatCurves")!=0) continue;
            std::size_t index=next;
            const auto open=v.name.find('[');
            if (open!=std::string::npos) index=std::size_t(std::atoi(v.name.c_str()+open+1));
            next=index+1;
            if (index<count) readParsedKeys(v.field("Keys"),out[index]);
        }
        return true;
    }
    return false;
}
}

// ---- state lookup and construction ----------------------------------------------------------
bool MainGame::timelineDecodeCurve(int object,int kind,std::vector<std::vector<TimelineKey>>& channels) {
    const std::size_t count=kind==0 ? 1 : kind==1 ? 3 : 4;
    channels.assign(count,{});
    const Objects& o=vm->objects;
    if (object<0 || std::size_t(object)>=o.all.size()) return false;
    const Object& ob=o.all[std::size_t(object)];
    std::vector<std::vector<RawKey>> raw;
    bool decoded=false;
    const std::vector<Byte>* bytes=nullptr;
    int fallback=-1;
    for (std::size_t k=0;k<o.all.size() && !bytes;++k) {
        const Object& f=o.all[k];
        if (f.package!=ob.package || f.cls!="Function") continue;
        if (f.name.compare(0,16,"ExecuteUbergraph")==0) {
            if (const Function* fn=vm->load(int(k)); fn && fn->data && !fn->data->empty()) bytes=fn->data.get();
        } else if (fallback<0) fallback=int(k);
    }
    if (!bytes && fallback>=0)
        if (const Function* fn=vm->load(fallback); fn && fn->data && !fn->data->empty()) bytes=fn->data.get();
    if (bytes && ob.body<=bytes->size() && ob.size<=bytes->size()-ob.body)
        decoded=decodeRawCurve(ob.cls,bytes->data()+ob.body,ob.size,kind,raw);
    if (!decoded) decoded=decodeValueCurve(o,object,kind,raw);
    if (!decoded) return false;
    for (std::size_t i=0;i<raw.size() && i<channels.size();++i)
        for (const RawKey& rk:raw[i]) {
            TimelineKey key;
            key.time=rk.time; key.value=rk.value; key.arrive=rk.arrive; key.leave=rk.leave; key.interp=rk.interp;
            channels[i].push_back(key);
        }
    return true;
}

bool MainGame::timelineInit(Instance* comp,TimelineState& st) {
    const Objects& o=vm->objects;
    if (!comp || comp->object<0 || std::size_t(comp->object)>=o.all.size()) return false;
    const Object& co=o.all[std::size_t(comp->object)];
    st.comp=comp;
    st.name=co.name;
    if (co.cls=="TimelineTemplate" && st.name.size()>9 && st.name.compare(st.name.size()-9,9,"_Template")==0)
        st.name.resize(st.name.size()-9);
    auto prop=[&](int object,const char* name)->const Value* { return o.property(object,name); };
    auto num=[](const Value* v,double def) { return v && v->kind!=Kind::unknown ? number(*v) : def; };
    auto boo=[](const Value* v,bool def) { return v && v->kind!=Kind::unknown ? truth(*v) : def; };
    auto nam=[](const Value* v) { return v ? v->s : std::string(); };
    auto objOf=[&](const Value* v) {
        if (!v) return -1;
        if (v->object>=0) return v->object;
        if (!v->s.empty() && v->s[0]=='/') return vm->resolve(*v);
        return -1;
    };
    auto addTracks=[&](const char* arrayName,const char* curveField,const char* propertyField,int kind) {
        const Value* arr=prop(comp->object,arrayName);
        if (!arr) return;
        for (const Value& item:arr->items) {
            const Value* pv=item.field(propertyField);
            if (!pv || pv->s.empty()) continue;
            TimelineTrack track;
            track.property=pv->s;
            track.kind=kind;
            if (const int curve=objOf(item.field(curveField)); curve>=0)
                timelineDecodeCurve(curve,kind,track.channels);
            st.tracks.push_back(std::move(track));
        }
    };
    if (co.cls=="TimelineTemplate") {
        st.actor=comp->outer;
        st.length=num(prop(comp->object,"TimelineLength"),5.0);
        if (const Value* v=prop(comp->object,"LengthMode")) st.lengthMode=int(integer(*v));
        st.loop=boo(prop(comp->object,"bLoop"),false);
        st.autoPlay=boo(prop(comp->object,"bAutoPlay"),false);
        st.directionProp=nam(prop(comp->object,"DirectionPropertyName"));
        st.updateFunc=nam(prop(comp->object,"UpdateFunctionName"));
        st.finishedFunc=nam(prop(comp->object,"FinishedFunctionName"));
        st.updateTarget=st.actor;
        st.finishedTarget=st.actor;
        addTracks("FloatTracks","CurveFloat","PropertyName",0);
        addTracks("VectorTracks","CurveVector","PropertyName",1);
        addTracks("LinearColorTracks","CurveLinearColor","PropertyName",2);
        if (const Value* arr=prop(comp->object,"EventTracks")) for (const Value& item:arr->items) {
            const Value* fn=item.field("FunctionName");
            if (!fn || fn->s.empty()) continue;
            const int curve=objOf(item.field("CurveKeys"));
            if (curve<0) continue;
            std::vector<std::vector<TimelineKey>> keys;
            if (!timelineDecodeCurve(curve,0,keys) || keys.empty()) continue;
            for (const TimelineKey& key:keys[0]) st.events.push_back({key.time,fn->s,st.actor});
        }
    } else {
        const Value* tl=vm->get(comp,"TheTimeline");
        if (!tl || tl->kind==Kind::unknown) return false;
        auto sf=[tl](const char* name)->const Value* { return tl->field(name); };
        st.length=num(sf("Length"),5.0);
        if (const Value* v=sf("LengthMode")) st.lengthMode=int(integer(*v));
        st.loop=boo(sf("bLooping"),false);
        st.playing=boo(sf("bPlaying"),false);
        st.reverse=boo(sf("bReversePlayback"),false);
        st.playRate=num(sf("PlayRate"),1.0);
        st.position=num(sf("Position"),0.0);
        st.directionProp=nam(sf("DirectionPropertyName"));
        if (const Value* pso=sf("PropertySetObject"); pso && pso->object>=0) {
            st.actor=vm->instance(*pso);
        }
        if (const Value* d=sf("TimelinePostUpdateFunc")) {
            st.updateFunc=d->s;
            if (d->object>=0) {
                st.updateTarget=vm->instance(*d);
                if (!st.actor) st.actor=st.updateTarget;
            }
        }
        if (const Value* d=sf("TimelineFinishedFunc")) {
            st.finishedFunc=d->s;
            if (d->object>=0) {
                st.finishedTarget=vm->instance(*d);
                if (!st.actor) st.actor=st.finishedTarget;
            }
        }
        if (!st.actor) st.actor=comp->outer;
        if (!st.updateTarget) st.updateTarget=st.actor;
        if (!st.finishedTarget) st.finishedTarget=st.actor;
        auto addLevelTracks=[&](const char* arrayName,const char* curveField,const char* propertyField,int kind) {
            const Value* arr=sf(arrayName);
            if (!arr) return;
            for (const Value& item:arr->items) {
                const Value* pv=item.field(propertyField);
                if (!pv || pv->s.empty()) continue;
                TimelineTrack track;
                track.property=pv->s;
                track.kind=kind;
                if (const int curve=objOf(item.field(curveField)); curve>=0)
                    timelineDecodeCurve(curve,kind,track.channels);
                st.tracks.push_back(std::move(track));
            }
        };
        addLevelTracks("InterpFloats","FloatCurve","FloatPropertyName",0);
        addLevelTracks("InterpVectors","VectorCurve","VectorPropertyName",1);
        addLevelTracks("InterpLinearColors","LinearColorCurve","LinearColorPropertyName",2);
        if (const Value* arr=sf("Events")) for (const Value& item:arr->items) {
            const Value* ef=item.field("EventFunc");
            if (!ef || ef->s.empty()) continue;
            const Value* tm=item.field("Time");
            Instance* target=st.actor;
            if (ef->object>=0) {
                target=vm->instance(*ef);
                if (!st.actor) st.actor=target;
            }
            st.events.push_back({tm ? number(*tm) : 0.0,ef->s,target});
        }
    }
    std::stable_sort(st.events.begin(),st.events.end(),[](const TimelineEvent& a,const TimelineEvent& b) { return a.time<b.time; });
    return true;
}

void MainGame::timelineRecomputeLength(TimelineState& st) {
    double last=0;
    for (const auto& track:st.tracks)
        for (const auto& keys:track.channels)
            if (!keys.empty()) last=std::max(last,keys.back().time);
    for (const auto& ev:st.events) last=std::max(last,ev.time);
    if (last>0) st.length=last;
}

MainGame::TimelineState* MainGame::timelineOf(Instance* comp) {
    if (!vm || !comp) return nullptr;
    auto it=timelines.find(comp);
    if (it!=timelines.end() && comp->values.count("@tlInit")) return &it->second;
    TimelineState st;
    if (!timelineInit(comp,st)) {
        st=TimelineState{};
        st.comp=comp;
        st.actor=comp->outer;
        st.name=comp->cls;
        st.length=5.0;
    }
    if (st.lengthMode==1) timelineRecomputeLength(st);
    Value flag=makeBool(true);
    flag.name="@tlInit";
    comp->values["@tlInit"]=flag;
    auto& slot=timelines[comp];
    slot=std::move(st);
    if (slot.autoPlay) timelineStart(slot,0.0,false,"auto play");
    return &slot;
}

// ---- curve evaluation and updates -----------------------------------------------------------
double MainGame::timelineEval(const std::vector<TimelineKey>& keys,double t) const {
    if (keys.empty()) return 0.0;
    if (t<=keys.front().time) return keys.front().value;
    if (t>=keys.back().time) return keys.back().value;
    std::size_t lo=0,hi=keys.size()-1;
    while (lo+1<hi) {
        const std::size_t mid=(lo+hi)/2;
        if (keys[mid].time<=t) lo=mid; else hi=mid;
    }
    const TimelineKey& a=keys[lo];
    const TimelineKey& b=keys[hi];
    const double span=b.time-a.time;
    if (span<=0) return b.value;
    const double alpha=(t-a.time)/span;
    if (a.interp==1) return a.value;                          // RCIM_Constant
    if (a.interp==2) {                                        // RCIM_Cubic (Hermite)
        const double m0=a.leave*span,m1=b.arrive*span;
        const double a2=alpha*alpha,a3=a2*alpha;
        return (2*a3-3*a2+1)*a.value+(a3-2*a2+alpha)*m0+(-2*a3+3*a2)*b.value+(a3-a2)*m1;
    }
    return a.value+(b.value-a.value)*alpha;                   // RCIM_Linear (and None)
}

void MainGame::timelineApply(TimelineState& st) {
    if (!st.actor || st.actor->destroyed) return;
    for (const TimelineTrack& track:st.tracks) {
        if (track.property.empty()) continue;
        auto channel=[&](std::size_t i) {
            return i<track.channels.size() ? timelineEval(track.channels[i],st.position) : 0.0;
        };
        Value& slot=st.actor->values[track.property];
        if (track.kind==0) {
            Value v=makeFloat(channel(0));
            v.name=track.property;
            pv::vm::assign(slot,v);
            slot.name=track.property;
            continue;
        }
        // Vector X,Y,Z or LinearColor R,G,B,A: an existing value only gets new numbers (R078).
        static const char* const fields[2][4]={{"X","Y","Z",nullptr},{"R","G","B","A"}};
        const auto& names=fields[track.kind==1 ? 0 : 1];
        const std::size_t count=track.kind==1 ? 3 : 4;
        const char* const type=track.kind==1 ? "Vector" : "LinearColor";
        bool same=slot.kind==Kind::structure && slot.type==type && slot.items.size()==count && slot.name==track.property;
        for (std::size_t i=0;same && i<count;++i) same=slot.items[i].kind==Kind::float64 && slot.items[i].name==names[i];
        if (!same) {
            Value v;
            v.kind=Kind::structure;
            v.type=type;
            v.name=track.property;
            for (std::size_t i=0;i<count;++i) {
                Value f=makeFloat(0);
                f.name=names[i];
                v.items.push_back(std::move(f));
            }
            slot=std::move(v);
        }
        for (std::size_t i=0;i<count;++i) slot.items[i].f=channel(i);
    }
    if (st.updateFunc.empty()) return;
    Instance* target=st.updateTarget ? st.updateTarget : st.actor;
    if (target && !target->destroyed) vm->event(target,st.updateFunc);
}

void MainGame::timelineEvents(TimelineState& st,double from,double to) {
    if (from==to) return;
    const bool backwards=to<from;
    for (const TimelineEvent& ev:st.events) {
        const bool hit=backwards ? (from>ev.time && to<=ev.time) : (from<ev.time && to>=ev.time);
        if (!hit) continue;
        Instance* target=ev.target ? ev.target : (st.updateTarget ? st.updateTarget : st.actor);
        if (target && !target->destroyed && !ev.function.empty()) vm->event(target,ev.function);
    }
}

void MainGame::timelineDirection(TimelineState& st) {
    if (!st.actor || st.actor->destroyed || st.directionProp.empty()) return;
    Value v=makeInt(st.reverse ? 1 : 0);
    v.kind=Kind::byte;
    v.name=st.directionProp;
    st.actor->values[st.directionProp]=std::move(v);
}

void MainGame::timelineSetPosition(TimelineState& st,double next,bool fireEvents,bool fireUpdate) {
    const double old=st.position;
    next=std::max(0.0,std::min(st.length,next));
    st.position=next;
    if (fireEvents) timelineEvents(st,old,next);
    if (fireUpdate) timelineApply(st);
}

void MainGame::timelineStart(TimelineState& st,double position,bool reverse,const char* how) {
    st.position=std::max(0.0,std::min(st.length,position));
    st.reverse=reverse;
    st.playing=true;
    timelineDirection(st);
    if (vm && vm->trace) {
        char length[64];
        std::snprintf(length,sizeof(length),"%.3f",st.length);
        vm->trace("timeline start "+timelineLabel(st.actor,st.name)+" ("+how+", "+std::string(length)+" s)");
    }
}

// ---- natives and tick -----------------------------------------------------------------------
void MainGame::attachTimelines() {
    Machine& m=*vm;
    auto state=[this](Call& c)->TimelineState* { return c.self ? timelineOf(c.self) : nullptr; };
    m.natives["TimelineComponent.PlayFromStart"]=[this,state](Call& c) {
        if (TimelineState* s=state(c)) timelineStart(*s,0.0,false,"play from start");
    };
    m.natives["TimelineComponent.Play"]=[this,state](Call& c) {
        if (TimelineState* s=state(c)) timelineStart(*s,s->position,false,"play");
    };
    m.natives["TimelineComponent.Reverse"]=[this,state](Call& c) {
        if (TimelineState* s=state(c)) timelineStart(*s,s->position,true,"reverse");
    };
    m.natives["TimelineComponent.ReverseFromEnd"]=[this,state](Call& c) {
        if (TimelineState* s=state(c)) timelineStart(*s,s->length,true,"reverse from end");
    };
    m.natives["TimelineComponent.Stop"]=[this,state](Call& c) {
        if (TimelineState* s=state(c)) {
            s->playing=false;
            if (vm->trace) vm->trace("timeline stop "+timelineLabel(s->actor,s->name));
        }
    };
    m.natives["TimelineComponent.SetNewTime"]=[this,state](Call& c) {
        if (TimelineState* s=state(c)) timelineSetPosition(*s,number(arg(c,0)),false,true);
    };
    m.natives["TimelineComponent.SetPlayRate"]=[state](Call& c) {
        if (TimelineState* s=state(c)) s->playRate=number(arg(c,0));
    };
    m.natives["TimelineComponent.GetPlaybackPosition"]=[state](Call& c) {
        TimelineState* s=state(c);
        c.result=makeFloat(s ? s->position : 0.0);
    };
    m.natives["TimelineComponent.IsPlaying"]=[state](Call& c) {
        TimelineState* s=state(c);
        c.result=makeBool(s && s->playing);
    };
    m.natives["TimelineComponent.IsReversing"]=[state](Call& c) {
        TimelineState* s=state(c);
        c.result=makeBool(s && s->reverse);
    };
    m.natives["TimelineComponent.SetTimelineLength"]=[this,state](Call& c) {
        if (TimelineState* s=state(c)) {
            s->length=std::max(0.0,number(arg(c,0)));
            if (s->position>s->length) s->position=s->length;
        }
    };
    m.natives["TimelineComponent.GetTimelineLength"]=[state](Call& c) {
        TimelineState* s=state(c);
        c.result=makeFloat(s ? s->length : 0.0);
    };
    m.natives["TimelineComponent.SetTimelineLengthMode"]=[this,state](Call& c) {
        if (TimelineState* s=state(c)) {
            s->lengthMode=int(integer(arg(c,0)));
            if (s->lengthMode==1) timelineRecomputeLength(*s);
        }
    };
    m.natives["TimelineComponent.SetLooping"]=[state](Call& c) {
        if (TimelineState* s=state(c)) s->loop=truth(arg(c,0));
    };
    m.natives["TimelineComponent.SetPlaybackPosition"]=[this,state](Call& c) {
        if (TimelineState* s=state(c)) {
            const bool events=c.args.size()>1 && c.args[1] && truth(*c.args[1]);
            const bool update=c.args.size()>2 && c.args[2] ? truth(*c.args[2]) : true;
            timelineSetPosition(*s,number(arg(c,0)),events,update);
        }
    };
}

void MainGame::tickTimelines(double dt) {
    if (!vm) return;
    // Components of the known actors are initialized once (also starts auto-play templates).
    // Components are created together with their actor or added as new values, so an actor is
    // searched again only when its values have grown; every 32nd frame it is searched anyway.
    ++timelineTick;
    for (std::size_t k=0;k<actors.size();++k) {
        Instance* a=actors[k];
        if (!a || a->destroyed) continue;
        if (a->timelineScan==a->values.inserts+1 && ((timelineTick+k)&31u)!=0) continue;
        a->timelineScan=a->values.inserts+1;
        for (auto& entry:a->values) {
            Instance* comp=nullptr;
            Value& v=entry.second;
            if (v.instance && v.instance->cls=="TimelineComponent") comp=v.instance;
            else if (!v.instance && v.object>=0 && std::size_t(v.object)<vm->objects.all.size() &&
                     vm->objects.all[std::size_t(v.object)].cls=="TimelineComponent") comp=vm->wrap(v.object);
            if (comp && comp->values.find("@tlInit")==comp->values.end()) timelineOf(comp);
        }
    }
    for (auto it=timelines.begin();it!=timelines.end();) {
        Instance* comp=it->first;
        TimelineState& st=it->second;
        const bool live=comp && comp->values.count("@tlInit") && st.actor && !st.actor->destroyed &&
                        std::find(actors.begin(),actors.end(),st.actor)!=actors.end();
        if (!live) {
            if (st.actor) st.actor->timelineScan=0;
            it=timelines.erase(it);
            continue;
        }
        if (st.playing) {
            const double old=st.position;
            double next=old+dt*st.playRate*(st.reverse ? -1.0 : 1.0);
            bool finished=false,wrapped=false;
            if (st.loop && st.length>0) {
                if (next>=st.length || next<0) {
                    wrapped=true;
                    next=std::fmod(next,st.length);
                    if (next<0) next+=st.length;
                }
            } else {
                if (next<=0) { if (st.reverse) finished=true; next=0; }
                if (next>=st.length) { if (!st.reverse) finished=true; next=st.length; }
            }
            if (finished) st.playing=false;
            st.position=next;
            if (wrapped) {
                if (!st.reverse) { timelineEvents(st,old,st.length); timelineEvents(st,0,next); }
                else { timelineEvents(st,old,0); timelineEvents(st,st.length,next); }
            } else timelineEvents(st,old,next);
            timelineApply(st);
            if (finished) {
                Instance* target=st.finishedTarget ? st.finishedTarget : st.actor;
                if (target && !target->destroyed && !st.finishedFunc.empty()) vm->event(target,st.finishedFunc);
                if (vm->trace) vm->trace("timeline end "+timelineLabel(st.actor,st.name));
            }
        }
        ++it;
    }
}

// ---- BCS_AbilityTask_TimelineFloat / TimelineVector (R087) -------------------------------------
// FTimeline over the curve asset: its length is the time of the last key, OnTimelineUpdate every
// frame, OnTimelineFinished with the value at the end, then the task is done.
void MainGame::curveTaskStart(Instance* task) {
    if (!task) return;
    CurveTask c;
    c.task=task;
    const auto it=task->values.find("@curve");
    const int asset=it==task->values.end() ? -1 : it->second.object>=0 ? it->second.object : vm->resolve(it->second);
    if (asset>=0) timelineDecodeCurve(asset,task->cls=="BCS_AbilityTask_TimelineVector" ? 1 : 0,c.keys);
    for (const auto& keys:c.keys) if (!keys.empty()) c.length=std::max(c.length,keys.back().time);
    if (vm->trace) vm->trace("curve task "+(asset>=0 ? vm->objects.all[std::size_t(asset)].name : std::string("none"))+" "+std::to_string(c.length)+" s");
    curveTasks.push_back(std::move(c));
}
void MainGame::tickCurveTasks(double dt) {
    struct Event { Instance* task; const char* name; Value value; bool last; };
    std::vector<Event> events;                              // a handler can start the next task
    for (std::size_t k=0;k<curveTasks.size();) {
        CurveTask& c=curveTasks[k];
        if (!taskOf(c.task)) { curveTasks.erase(curveTasks.begin()+std::ptrdiff_t(k)); continue; }
        c.time=std::min(c.length,c.time+dt);
        auto at=[&](std::size_t i) { return i<c.keys.size() && !c.keys[i].empty() ? timelineEval(c.keys[i],c.time) : 0.0; };
        Value v;
        if (c.task->cls=="BCS_AbilityTask_TimelineVector") {
            v.kind=Kind::structure;
            v.type="Vector";
            const char* axis[3]={"X","Y","Z"};
            for (std::size_t i=0;i<3;++i) { Value f=makeFloat(at(i)); f.name=axis[i]; v.items.push_back(std::move(f)); }
        } else v=makeFloat(at(0));
        events.push_back({c.task,"OnTimelineUpdate",v,false});
        const bool done=c.time>=c.length;
        if (done) events.push_back({c.task,"OnTimelineFinished",v,true});
        if (done) curveTasks.erase(curveTasks.begin()+std::ptrdiff_t(k));
        else ++k;
    }
    for (auto& e:events) {
        if (!taskOf(e.task)) continue;
        if (e.last) for (std::size_t k=0;k<pending.size();++k) if (pending[k].task==e.task) {
            pending.erase(pending.begin()+std::ptrdiff_t(k));
            break;
        }
        const auto it=e.task->values.find(e.name);
        if (it==e.task->values.end()) continue;
        if (e.last && vm->trace) vm->trace("task "+e.task->cls+" "+e.name);
        const Value delegate=it->second;
        vm->broadcast(delegate,{&e.value});
    }
}
}
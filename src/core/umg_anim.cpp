// Widget animations (R022): UWidgetAnimation -> MovieScene -> object bindings -> tracks ->
// sections -> channels. Float tracks set the bound property (RenderOpacity, ...); 2D transform
// tracks set RenderTransform. Channels are evaluated like FMovieSceneFloatChannel: constant
// extrapolation outside the keys, constant / linear / cubic (Bezier from tangents) between.
#include "core/umg.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>

namespace pv::ui {
using namespace pv::io;
namespace {
const Value* field(const Value* v,const char* n) { return v ? v->field(n) : nullptr; }
// Channel value at time t seconds. False when the channel has no keys and no default.
bool evaluate(const Value& channel,double t,double& out) {
    std::vector<const Value*> keys;
    for (auto& k:channel.items) if (k.name.empty() && k.field("Time")) keys.push_back(&k);
    if (keys.empty()) {
        const Value* has=channel.field("HasDefault");
        if (has && has->i) { out=channel.f; return true; }
        return false;
    }
    const Value* tick=channel.field("TickResolution");
    const Value* den=channel.field("TickDenominator");
    const double rate=(tick && tick->i ? double(tick->i) : 60000.0)/(den && den->i ? double(den->i) : 1.0);
    const double frame=t*rate;
    auto time=[](const Value* k) { return double(k->field("Time")->i); };
    auto value=[](const Value* k) { return k->field("Value")->f; };
    if (frame<=time(keys.front())) { out=value(keys.front()); return true; }
    if (frame>=time(keys.back())) { out=value(keys.back()); return true; }
    std::size_t i=0;
    while (i+1<keys.size() && time(keys[i+1])<=frame) ++i;
    const Value* a=keys[i];
    const Value* b=keys[i+1];
    const double t0=time(a), t1=time(b), diff=t1-t0;
    const double u=diff>0 ? (frame-t0)/diff : 0;
    const std::int64_t interp=a->field("Interp")->i;
    const double v0=value(a), v1=value(b);
    if (interp==1) { out=v0; return true; }                      // RCIM_Constant
    if (interp!=2) { out=v0+(v1-v0)*u; return true; }           // RCIM_Linear
    const double p1=v0+a->field("Leave")->f*diff/3.0;            // RCIM_Cubic
    const double p2=v1-b->field("Arrive")->f*diff/3.0;
    const double s=1-u;
    out=s*s*s*v0+3*s*s*u*p1+3*s*u*u*p2+u*u*u*v1;
    return true;
}
// Byte/enum channel (e.g. ESlateVisibility): keys are step values, no interpolation.
bool evaluateByte(const Value& curve,double t,double& out) {
    const Value* times=curve.field("Times");
    const Value* values=curve.field("Values");
    if (!times || !values || times->items.empty() || values->items.empty()) {
        const Value* has=curve.field("bHasDefaultValue");
        if (has && has->i) if (const Value* d=curve.field("DefaultValue")) { out=double(d->i); return true; }
        return false;
    }
    const Value* tick=curve.field("TickResolution");
    const Value* den=curve.field("TickDenominator");
    const double rate=(tick && tick->i ? double(tick->i) : 60000.0)/(den && den->i ? double(den->i) : 1.0);
    const double frame=t*rate;
    const std::size_t n=std::min(times->items.size(),values->items.size());
    auto scalar=[](const Value& v) { return v.kind==Kind::float32 || v.kind==Kind::float64 ? v.f : double(v.i); };
    std::size_t k=0;
    while (k+1<n && scalar(times->items[k+1])<=frame) ++k;
    out=scalar(values->items[k]);
    return true;
}
// MovieSceneFrameRange as hex of (u8 bound type, i32 value) twice -> upper value.
double upperBound(const std::string& hex) {
    if (hex.size()<20) return 0;
    U v=0;
    for (int k=3;k>=0;--k) v=(v<<8)|U(std::strtoul(hex.substr(12+2*std::size_t(k),2).c_str(),nullptr,16));
    return double(std::int32_t(v));
}
bool layoutPath(const std::string& p) {
    static const char* const paintOnly[]={"RenderTransform","RenderOpacity","ColorAndOpacity",
        "ForegroundColor","BrushColor","SliderBarColor","SliderHandleColor","FillColorAndOpacity",
        "ShadowColorAndOpacity","ShadowOffset","TintColor"};
    for (const char* n:paintOnly) {
        const std::size_t len=std::strlen(n);
        if (p.compare(0,len,n)==0 && (p.size()==len || p[len]=='.' || p[len]=='[')) return false;
    }
    return true;
}
Value* path(Widget& w,const Screen& s,const std::string& p) {
    // First component is a widget value (copied from the template on first write).
    const auto dot=p.find('.');
    const std::string head=p.substr(0,dot);
    auto it=w.values.find(head);
    if (it==w.values.end()) {
        Value v;
        if (const Value* t=s.get(w,head.c_str())) v=*t;
        v.name=head;
        it=w.values.emplace(head,v).first;
    }
    Value* v=&it->second;
    std::size_t at=dot;
    while (at!=std::string::npos) {
        const auto next=p.find('.',at+1);
        v=pv::vm::member(*v,p.substr(at+1,next==std::string::npos ? std::string::npos : next-at-1).c_str());
        at=next;
    }
    return v;
}
bool sameAs(const Value& v,double d,std::int64_t i,bool integer) {
    if (integer) {
        if (v.kind==Kind::float32 || v.kind==Kind::float64) return false;
        return v.kind!=Kind::unknown && v.i==i;
    }
    if (v.kind==Kind::float32 || v.kind==Kind::float64) return v.f==d;
    return v.kind!=Kind::unknown && double(v.i)==d;
}
bool setNumber(Value& v,double d) {
    if (sameAs(v,d,0,false)) return false;
    const std::string n=v.name; v=pv::vm::makeFloat(d); v.name=n;
    return true;
}
bool setInteger(Value& v,std::int64_t i) {
    if (sameAs(v,0,i,true)) return false;
    const std::string n=v.name; v=pv::vm::makeInt(i); v.name=n;
    return true;
}
}

Screen::Player* Screen::play(Widget& owner,int animation,double startAt,int loops,int mode,double speed) {
    if (animation<0) return nullptr;
    stop(owner,animation);
    Player p;
    p.owner=&owner;
    p.animation=animation;
    p.loops=loops;
    p.mode=mode;
    p.speed=speed>0 ? speed : 1;
    // Length: the MovieScene playback range in ticks of the first channel's resolution.
    double rate=60000;
    const Value* scene=o.property(animation,"MovieScene");
    if (scene && scene->object>=0) {
        if (const Value* range=o.property(scene->object,"PlaybackRange")) p.end=upperBound(range->s);
        for (std::size_t k=std::size_t(scene->object);k<o.all.size() && o.all[k].package==o.all[std::size_t(animation)].package;++k)
            for (auto& v:o.all[k].props) if (const Value* tick=v.field("TickResolution")) if (tick->i) { rate=double(tick->i); goto found; }
        found:;
    }
    p.end/=rate;
    p.start=std::min(std::max(0.0,startAt),p.end);
    p.reverse=mode==1;
    p.time=p.reverse ? p.end-p.start : p.start;
    players.push_back(p);
    apply(players.back());
    return &players.back();
}
void Screen::stop(Widget& owner,int animation) {
    for (auto& p:players) if (p.owner==&owner && p.animation==animation) p.done=true;
}
bool Screen::playing(const Widget& owner,int animation) const {
    for (auto& p:players) if (!p.done && p.owner==&owner && p.animation==animation) return true;
    return false;
}
bool Screen::animating() const {
    for (auto& p:players) if (!p.done) return true;
    return machine && !machine->latent.empty();
}
void Screen::apply(const Player& p) {
    Widget& owner=*p.owner;
    const Value* scene=o.property(p.animation,"MovieScene");
    const Value* bindings=o.property(p.animation,"AnimationBindings");
    if (!scene || scene->object<0 || !bindings) return;
    const Value* objectBindings=o.property(scene->object,"ObjectBindings");
    if (!objectBindings) return;
    for (auto& b:bindings->items) {
        const Value* name=b.field("WidgetName");
        const Value* guid=b.field("AnimationGuid");
        const Value* root=b.field("bIsRootWidget");
        Widget* target=root && root->i ? (owner.tree ? owner.tree.get() : &owner)
                                       : (owner.tree && name ? find(*owner.tree,name->s) : nullptr);
        if (!target || !guid) continue;
        const std::string id=o.format(*guid,1);
        for (auto& ob:objectBindings->items) {
            const Value* og=ob.field("ObjectGuid");
            const Value* tracks=ob.field("Tracks");
            if (!og || !tracks || o.format(*og,1)!=id) continue;
            for (auto& tr:tracks->items) {
                if (tr.object<0) continue;
                const std::string& cls=o.all[std::size_t(tr.object)].cls;
                const Value* binding=o.property(tr.object,"PropertyBinding");
                const Value* prop=field(binding,"PropertyPath");
                const Value* sections=o.property(tr.object,"Sections");
                if (!sections) continue;
                for (auto& sec:sections->items) {
                    if (sec.object<0) continue;
                    if (cls=="MovieSceneFloatTrack" && prop) {
                        const Value* curve=o.property(sec.object,"FloatCurve");
                        double v;
                        if (curve && evaluate(*curve,p.time,v)) {
                            if (setNumber(*path(*target,*this,prop->s),v))
                                target->touch(layoutPath(prop->s));
                        }
                    } else if (cls=="MovieSceneByteTrack" && prop) {
                        const Value* curve=o.property(sec.object,"ByteCurve");
                        double v;
                        if (curve && evaluateByte(*curve,p.time,v)) {
                            if (setInteger(*path(*target,*this,prop->s),std::int64_t(v)))
                                target->touch(layoutPath(prop->s));
                        }
                    } else if (cls=="MovieScene2DTransformTrack") {
                        Value* t=path(*target,*this,prop ? prop->s : std::string("RenderTransform"));
                        bool changed=false;
                        struct Map { const char* channel; const char* a; const char* b; };
                        const Map maps[]={{"Translation[0]","Translation","X"},{"Translation[1]","Translation","Y"},
                            {"Scale[0]","Scale","X"},{"Scale[1]","Scale","Y"},{"Shear[0]","Shear","X"},{"Shear[1]","Shear","Y"},
                            {"Rotation","Angle",nullptr},{"Rotation[0]","Angle",nullptr}};
                        for (auto& m:maps) {
                            const Value* ch=o.property(sec.object,m.channel);
                            double v;
                            if (!ch || !evaluate(*ch,p.time,v)) continue;
                            Value* d=pv::vm::member(*t,m.a);
                            if (m.b) d=pv::vm::member(*d,m.b);
                            if (setNumber(*d,v)) changed=true;
                        }
                        if (changed) target->touch(false);
                    } else if (machine && machine->trace) machine->trace("animation track "+cls);
                }
            }
        }
    }
}
bool channelValue(const Value& channel,double seconds,double& out) { return evaluate(channel,seconds,out); }
bool Screen::tick(double dt) {
    pv::watchdog::Scope animScope("umg/anim");
    bool changed=false;
    // Native BCS_StatusCheckButton (R078): View Status belongs to the glass choice, View Hand to
    // the board choice; outside its phase the button is away, without cards View Hand is dimmed
    // (DisabledColor). It slides in and out over SlideOffsetX.
    if (statusButton) {
        std::function<void(Widget&)> walk=[&](Widget& w) {
            if (w.tree) walk(*w.tree);
            for (auto& ch:w.children) if (ch) walk(*ch);
            if (menuButton && w.cls=="WB_GameMenu_OpenButton_C") {
                const Value* cur=get(w,"Visibility");
                const int have=cur && cur->kind!=Kind::unknown ? int(pv::vm::number(*cur)) : 0;
                Value& away=w.values["@away"];          // the visibility to return to, plus one
                const int kept=away.kind==Kind::unknown ? 0 : int(pv::vm::number(away));
                const bool shown=menuButton();
                if (shown==(kept==0)) return;
                away=pv::vm::makeInt(shown ? 0 : have+1);
                Value v=pv::vm::makeInt(shown ? kept-1 : 2);
                v.name="Visibility";
                w.values["Visibility"]=std::move(v);
                w.touch();
                changed=true;
                return;
            }
            const bool hand=w.cls=="WB_MainGame_HandCheckButton_C";
            if (!hand && w.cls!="WB_MainGame_StatusCheckButton_C") return;
            const ButtonState state=statusButton(hand);
            Value& out=w.values["@out"];                // 1 away, 0 in place
            const double was=out.kind==Kind::unknown ? 1.0 : pv::vm::number(out);
            // 0x144E89550 and 0x144E88990: comes in 0.3 s after its phase begins, along a smooth step.
            constexpr double out_=0.15, in=0.3, pause=0.3, offset=500;
            Value& waited=w.values["@waited"];
            const double wait=state==ButtonState::Hidden ? 0 : (waited.kind==Kind::unknown ? 0 : pv::vm::number(waited))+dt;
            if (wait<=pause+dt) waited=pv::vm::makeFloat(wait);
            const double now=state==ButtonState::Hidden ? std::min(1.0,was+dt/out_)
                : wait<pause ? was : std::max(0.0,was-dt/in);
            const int want=now>=1.0 ? 1 : now>0 ? 3 : 0;
            const Value* cur=get(w,"Visibility");
            const int have=cur && cur->kind!=Kind::unknown ? int(pv::vm::number(*cur)) : 0;
            const double opacity=std::min(1.0,3*(1-now));
            Value& dim=w.values["@dim"];
            const bool grey=state==ButtonState::Disabled, greyed=dim.kind!=Kind::unknown && pv::vm::truth(dim);
            if (out.kind!=Kind::unknown && now==was && have==want && (want==1 || grey==greyed)) return;
            out=pv::vm::makeFloat(now);
            Value v=pv::vm::makeInt(want);
            v.name="Visibility";
            w.values["Visibility"]=std::move(v);
            Value o=pv::vm::makeFloat(opacity);
            o.name="RenderOpacity";
            w.values["RenderOpacity"]=std::move(o);
            if (state!=ButtonState::Hidden && grey!=greyed) {
                dim=pv::vm::makeBool(grey);
                Value tint;                             // DisabledColor
                tint.kind=Kind::structure;
                tint.type="LinearColor";
                tint.name="ColorAndOpacity";
                const char* const names[]={"R","G","B","A"};
                for (int i=0;i<4;++i) { tint.items.push_back(pv::vm::makeFloat(!grey ? 1.0 : i==3 ? 0.6 : 0.5)); tint.items.back().name=names[i]; }
                w.values["ColorAndOpacity"]=std::move(tint);
            }
            const double t=1-now;
            Value x=pv::vm::makeFloat(offset*(1-t*t*(3-2*t))), y=pv::vm::makeFloat(0), move, transform;
            x.name="X"; y.name="Y";
            move.kind=transform.kind=Kind::structure;
            move.type="Vector2D"; move.name="Translation";
            move.items={x,y};
            transform.type="WidgetTransform"; transform.name="RenderTransform";
            transform.items={move};
            w.values["RenderTransform"]=std::move(transform);
            w.touch();
            changed=true;
        };
        for (auto& v:viewport) if (v.second) walk(*v.second);
    }
    if (machine && !machine->paused && machine->now>=orphansAt) { orphansAt=machine->now+10; dropOrphanTimers(); }
    if (machine) {
        const std::size_t before=machine->latent.size();
        // R047: Machine::tick restarts a looping timer at now+rate, dropping the fraction
        // between its nominal period and the frame; at 30 Hz a 0.04 s text-reveal timer then
        // fires every 2 frames (halved) and "Lost in thought?" is still typed mid-word.
        // Keep the nominal phase (old at + rate) so the average rate matches UE's manager.
        std::vector<std::pair<std::int64_t,double>> loops;
        for (auto& t:machine->timers) if (t.loop && !t.paused) loops.push_back({t.handle,t.at});
        const double nowAfter=machine->now+dt;
        machine->tick(dt);
        if (!machine->paused) for (auto& t:machine->timers) if (t.loop && !t.paused)
            for (auto& l:loops) if (l.first==t.handle) {
                if (l.second<=nowAfter) t.at=l.second+t.rate;
                break;
            }
        changed|=before!=machine->latent.size();
    }
    for (std::size_t k=0;k<players.size();++k) {
        if (players[k].done) continue;
        Player& p=players[k];
        const double step=dt*p.speed;
        p.time+=p.reverse ? -step : step;
        bool finished=false;
        if (p.time>=p.end || p.time<=0) {
            ++p.played;
            const bool more=!p.loops || p.played<p.loops;
            if (p.mode==2 && more) { p.reverse=!p.reverse; p.time=std::max(0.0,std::min(p.end,p.time)); }
            else if (more) p.time=p.reverse ? p.end : 0;
            else { p.time=p.reverse ? 0 : p.end; finished=true; }
        }
        apply(p);
        changed=true;
        if (!finished) continue;
        players[k].done=true;
        Instance* proxy=players[k].proxy;
        if (proxy && machine) {
            auto it=proxy->values.find("Finished");
            if (it!=proxy->values.end()) {
                const std::vector<Value> bound=it->second.items;
                for (auto& b:bound) if (b.instance)
                    if (const pv::vm::Function* f=machine->find(b.instance->classObject,b.s)) {
                        std::vector<Value*> none;
                        Value r;
                        machine->call(b.instance,*f,none,&r);
                    }
            }
        }
    }
    players.erase(std::remove_if(players.begin(),players.end(),[](const Player& p){ return p.done; }),players.end());
    return changed;
}
}

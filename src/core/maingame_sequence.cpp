// Level sequences of the event scripts (R083): PlaySequence (0x144D673B0) runs a LevelSequence and the
// script goes on when it ends. LS_PukePlayer is the scene after a lost match: ten seconds of the camera
// over the toilet and the candles, with fades, a sound and the event that puts out a candle.
// Played here: the camera cut with the transform track and the focal length of the camera, the fade
// track, the audio sections, the event triggers (functions of the director Blueprint) and the shakes of
// the hand camera as a slow sway. Depth of field and other bindings are not.
// ShowDeathCall / HideDeathCall (0x144D85C10 / 0x144D7EE70): the words of a deadly ending on black.
// LS_GlassShuffle (R086) runs through a LevelSequencePlayer: the glasses bound by tag are lifted, meet
// in the middle in the dark, are closed by an event and go back one after another.
#include "core/maingame.hpp"
#include "core/audio.hpp"
#include "core/umg.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace pv::game {
using namespace pv::vm;
using pv::io::Kind;
using pv::io::Value;

namespace {
constexpr double kPi=3.14159265358979323846;
Value named(Value v,const char* name) { v.name=name; return v; }
Value structure(const char* name,std::vector<Value> items) {
    Value v;
    v.kind=Kind::structure;
    v.name=name;
    v.items=std::move(items);
    return v;
}
Value pair(const char* name,double x,double y) { return structure(name,{named(makeFloat(x),"X"),named(makeFloat(y),"Y")}); }
// Slot of a canvas between two anchors; size and alignment matter for a point anchor only.
Value layout(double x0,double y0,double x1,double y1,double top,double height,double align) {
    return structure("LayoutData",{
        structure("Offsets",{named(makeFloat(0),"Left"),named(makeFloat(top),"Top"),named(makeFloat(0),"Right"),named(makeFloat(height),"Bottom")}),
        structure("Anchors",{pair("Minimum",x0,y0),pair("Maximum",x1,y1)}),pair("Alignment",align,align)});
}
Value colour(const char* name,double r,double g,double b,double a) {
    return structure(name,{named(makeFloat(r),"R"),named(makeFloat(g),"G"),named(makeFloat(b),"B"),named(makeFloat(a),"A")});
}
double linear(double byte) {
    const double c=byte/255;
    return c<=0.04045 ? c/12.92 : std::pow((c+0.055)/1.055,2.4);
}
// FFrameNumberRange kept as hex: a bound type and a number, twice.
double bound(const std::string& hex,int which) {
    const std::size_t at=which ? 12 : 2;
    if (hex.size()<at+8) return 0;
    std::uint32_t v=0;
    for (int k=3;k>=0;--k) v=(v<<8)|std::uint32_t(std::strtoul(hex.substr(at+2*std::size_t(k),2).c_str(),nullptr,16));
    return double(std::int32_t(v));
}
// A curve of a scene: its keys count ticks of the scene; the resolution written in the curve itself is a
// default the engine does not read here (60000 in the brightness of LS_GlassShuffle).
Value sceneCurve(const Value& curve,double rate) {
    Value c=curve;
    for (Value& f:c.items) {
        if (f.name=="TickResolution") f.i=std::int64_t(rate);
        if (f.name=="TickDenominator") f.i=1;
    }
    return c;
}
bool bounded(const std::string& hex,int which) { return hex.size()>=20 && hex.compare(which ? 10 : 0,2,"02")!=0; }
}

// The scene of a LevelSequence: ticks per second and the end of its playback range.
int MainGame::sceneOf(int asset,double& rate,double& length) const {
    auto prop=[this](int object,const char* n) { return object>=0 ? vm->objects.property(object,n) : nullptr; };
    const Value* ref=prop(asset,"MovieScene");
    const int scene=ref ? ref->object : -1;
    const Value* tick=prop(scene,"TickResolution");
    const Value* numerator=tick ? tick->field("Numerator") : nullptr;
    rate=numerator && number(*numerator)>0 ? number(*numerator) : 24000;
    const Value* playback=prop(scene,"PlaybackRange");
    length=playback ? bound(playback->s,1)/rate : 0;
    return scene;
}
std::vector<int> MainGame::sceneSections(int track,const char* key) const {
    std::vector<int> out;
    const Value* list=track>=0 ? vm->objects.property(track,key) : nullptr;
    if (list) for (const Value& v:list->items) if (v.object>=0) out.push_back(v.object);
    return out;
}
void MainGame::sceneEvents(int track,double rate,std::vector<SequenceEvent>& out) const {
    for (int sec:sceneSections(track,"Sections")) {
        const Value* channel=vm->objects.property(sec,"EventChannel");
        const Value* times=channel ? channel->field("KeyTimes") : nullptr;
        const Value* values=channel ? channel->field("KeyValues") : nullptr;
        if (!times || !values) continue;
        for (std::size_t k=0;k<times->items.size() && k<values->items.size();++k) {
            const Value* ptrs=values->items[k].field("Ptrs");
            const Value* f=ptrs ? ptrs->field("Function") : nullptr;
            if (!f) continue;
            SequenceEvent e;
            e.at=number(times->items[k])/rate;
            e.function=f->object>=0 ? vm->objects.all[std::size_t(f->object)].name : f->s;
            out.push_back(std::move(e));
        }
    }
}
// A cooked asset may name no DirectorClass: the class stands next to it in the package.
Instance* MainGame::sceneDirector(int asset) {
    const auto& a=vm->objects.all[std::size_t(asset)];
    const std::string name=a.name+"_DirectorBP_C";
    const int c=vm->objects.find(a.package,name);
    return c>=0 ? make(-1,c,name) : nullptr;
}

// ---- LevelSequencePlayer (R086) ------------------------------------------------------------
// The actors come from SetBindingByTag ("@bind:<tag>" of the sequence actor); a binding group gives
// the tag its binding, a binding its tracks: transform (around the actor of the attach track) and
// properties, set as the engine does through Set<Property>.
double MainGame::playActors(Instance* player) {
    const Value* ref=vm->get(player,"@sequence");
    const Value* holder=vm->get(player,"@actor");
    const int asset=ref ? vm->resolve(*ref) : -1;
    Instance* actor=holder ? vm->instance(*holder) : nullptr;
    ActorScene s;
    double rate=24000;
    const int scene=asset>=0 ? sceneOf(asset,rate,s.length) : -1;
    if (scene<0 || s.length<=0) return 2.0;
    auto prop=[this](int object,const char* n) { return object>=0 ? vm->objects.property(object,n) : nullptr; };
    const auto& all=vm->objects.all;
    if (const Value* tracks=prop(scene,"Tracks")) for (const Value& t:tracks->items)
        if (t.object>=0 && all[std::size_t(t.object)].cls=="MovieSceneEventTrack") sceneEvents(t.object,rate,s.events);
    if (!s.events.empty()) s.director=sceneDirector(asset);
    std::map<std::string,Instance*> bound;                  // guid -> actor
    if (const Value* groups=prop(scene,"BindingGroups")) for (const Value& g:groups->items) {
        if (g.items.size()<2 || !actor) continue;
        auto it=actor->values.find("@bind:"+g.items[0].s);
        const Value* ids=g.items[1].field("IDs");
        if (it==actor->values.end() || !ids) continue;
        for (std::size_t k=0;k<ids->items.size() && k<it->second.items.size();++k)
            if (const Value* guid=ids->items[k].field("Guid")) bound[guid->s]=vm->instance(it->second.items[k]);
    }
    if (const Value* bindings=prop(scene,"ObjectBindings")) for (const Value& b:bindings->items) {
        const Value* guid=b.field("ObjectGuid");
        const Value* tracks=b.field("Tracks");
        auto who=guid ? bound.find(guid->s) : bound.end();
        if (who==bound.end() || !who->second || !tracks) continue;
        ActorScene::Part p;
        p.actor=who->second;
        for (const Value& t:tracks->items) {
            if (t.object<0) continue;
            const std::string& cls=all[std::size_t(t.object)].cls;
            if (cls=="MovieScene3DTransformTrack") {
                for (int sec:sceneSections(t.object,"Sections")) for (int k=0;k<3;++k)
                    if (const Value* c=prop(sec,("Translation["+std::to_string(k)+"]").c_str())) p.place[k]=sceneCurve(*c,rate);
            } else if (cls=="MovieScene3DAttachTrack") {
                for (int sec:sceneSections(t.object,"ConstraintSections")) {
                    const Value* to=prop(sec,"ConstraintBindingID");
                    const Value* id=to ? to->field("Guid") : nullptr;
                    auto root=id ? bound.find(id->s) : bound.end();
                    if (root!=bound.end()) p.root=root->second;
                }
            } else if (cls=="MovieSceneDoubleTrack" || cls=="MovieSceneFloatTrack") {
                const Value* binding=prop(t.object,"PropertyBinding");
                const Value* name=binding ? binding->field("PropertyName") : nullptr;
                const char* key=cls=="MovieSceneDoubleTrack" ? "DoubleCurve" : "FloatCurve";
                if (name) for (int sec:sceneSections(t.object,"Sections")) if (const Value* c=prop(sec,key)) {
                    ActorScene::Part::Track track;
                    track.setter="Set"+name->s;
                    track.curve=sceneCurve(*c,rate);
                    p.tracks.push_back(std::move(track));
                }
            }
        }
        double v=0;
        if (!p.root || !pv::ui::channelValue(p.place[0],0,v)) continue;   // the root itself does not move
        auto home=p.actor->values.find("@transform");
        if (home!=p.actor->values.end()) p.home=home->second;
        s.parts.push_back(std::move(p));
    }
    if (vm->trace) vm->trace("level sequence "+all[std::size_t(asset)].name+" "+std::to_string(s.length)+" s, actors "+
                             std::to_string(s.parts.size())+", events "+std::to_string(s.events.size())+(s.director ? "" : " (no director)")+" (t="+std::to_string(vm->now)+")");
    const double length=s.length;
    actorScenes.push_back(std::move(s));
    return length;
}
bool MainGame::tickActorScenes(double dt) {
    if (actorScenes.empty()) return false;
    std::vector<ActorScene> running;
    running.swap(actorScenes);                              // an event may start another scene
    for (ActorScene& s:running) {
        s.time+=dt;
        const bool over=s.time>=s.length;
        const double t=std::min(s.time,s.length);
        for (ActorScene::Part& p:s.parts) {
            if (!p.actor || p.actor->destroyed) continue;
            for (auto& track:p.tracks) {
                double v=0;
                if (!pv::ui::channelValue(track.curve,t,v) || v==track.last) continue;
                track.last=v;
                vm->event(p.actor,track.setter,{makeFloat(v)});
            }
            if (over) {
                if (p.home.kind!=Kind::unknown) p.actor->values["@transform"]=p.home;
                continue;
            }
            double at[3]={};
            for (int k=0;k<3;++k) pv::ui::channelValue(p.place[k],t,at[k]);
            placeAround(p.actor,p.root,at);
        }
        for (SequenceEvent& e:s.events) if (!e.done && t>=e.at) {
            e.done=true;
            const bool ran=s.director && vm->event(s.director,e.function);
            if (vm->trace) vm->trace("sequence event "+e.function+(ran ? "" : " not run"));
        }
        if (over) { if (s.director) s.director->destroyed=true; }
        else actorScenes.push_back(std::move(s));
    }
    return true;
}

void MainGame::attachSequence() {
    auto trace=[this](const std::string& s) { if (vm->trace) vm->trace(s); };
    auto prop=[this](int object,const std::string& n)->const Value* { return object>=0 ? vm->objects.property(object,n.c_str()) : nullptr; };
    chobiCommands["BCS_ChobiCommand_PlaySequence"]=[=](int object) {
        const Value* ref=prop(object,"Sequence");
        const Value* path=ref ? ref->field("Path") : nullptr;
        const int asset=ref ? vm->resolve(path ? *path : *ref) : -1;
        double rate=24000, length=0;
        const int scene=asset>=0 ? sceneOf(asset,rate,length) : -1;
        if (scene<0) { trace("sequence not found"); return; }
        const auto& all=vm->objects.all;
        auto range=[&](int section,double& from,double& to) {
            const Value* r=prop(section,"SectionRange");
            from=r && bounded(r->s,0) ? bound(r->s,0)/rate : 0;
            to=r && bounded(r->s,1) ? bound(r->s,1)/rate : 1e9;
        };
        sequence=Sequence{};
        Sequence& s=sequence;
        s.length=length;
        auto sections=[this](int track,const char* key) { return sceneSections(track,key); };
        if (const Value* tracks=prop(scene,"Tracks")) for (const Value& t:tracks->items) {
            if (t.object<0) continue;
            const std::string& cls=all[std::size_t(t.object)].cls;
            if (cls=="MovieSceneFadeTrack") {
                for (int sec:sections(t.object,"Sections")) if (const Value* c=prop(sec,"FloatCurve")) { s.fade=sceneCurve(*c,rate); s.hasFade=true; }
            } else if (cls=="MovieSceneAudioTrack") {
                for (int sec:sections(t.object,"AudioSections")) {
                    SequenceSound a;
                    double to=0;
                    range(sec,a.at,to);
                    const Value* sound=prop(sec,"Sound");
                    const int id=sound ? vm->resolve(*sound) : -1;
                    if (id<0) continue;
                    a.sound.kind=Kind::object;
                    a.sound.object=id;
                    s.sounds.push_back(std::move(a));
                }
            } else if (cls=="MovieSceneEventTrack") {
                sceneEvents(t.object,rate,s.events);
            }
        }
        // The camera: the binding with a transform track, and its component with the focal length.
        double focal=0;
        if (const Value* bindings=prop(scene,"ObjectBindings")) for (const Value& b:bindings->items) {
            const Value* tracks=b.field("Tracks");
            if (tracks) for (const Value& t:tracks->items) {
                if (t.object<0) continue;
                const std::string& cls=all[std::size_t(t.object)].cls;
                if (cls=="MovieScene3DTransformTrack") {
                    for (int sec:sections(t.object,"Sections")) for (int k=0;k<3;++k) {
                        const std::string at="["+std::to_string(k)+"]";
                        if (const Value* c=prop(sec,"Translation"+at)) s.place[k]=sceneCurve(*c,rate);
                        if (const Value* c=prop(sec,"Rotation"+at)) s.turn[k]=sceneCurve(*c,rate);
                    }
                } else if (cls=="MovieSceneFloatTrack") {
                    const Value* binding=prop(t.object,"PropertyBinding");
                    const Value* name=binding ? binding->field("PropertyPath") : nullptr;
                    if (name && name->s=="CurrentFocalLength") for (int sec:sections(t.object,"Sections"))
                        if (const Value* c=prop(sec,"FloatCurve")) pv::ui::channelValue(*c,0,focal);
                } else if (cls=="MovieSceneCameraShakeTrack") {
                    for (int sec:sections(t.object,"CameraShakeSections")) {
                        Sequence::Shake shake;
                        range(sec,shake.from,shake.to);
                        const Value* data=prop(sec,"ShakeData");
                        const Value* scale=data ? data->field("PlayScale") : nullptr;
                        shake.scale=scale ? number(*scale) : 1;
                        s.shakes.push_back(shake);
                    }
                }
            }
        }
        if (const Value* cut=prop(scene,"CameraCutTrack")) for (int sec:sections(cut->object,"Sections")) {
            double to=0;
            range(sec,s.cutFrom,to);
        }
        // The film back of a cine camera is 23.76 mm wide, its lens 35 mm unless the track says more.
        s.fov=2*std::atan(23.76/2/(focal>1 ? focal : 35.0))*180/kPi;
        if (!s.events.empty()) s.director=sceneDirector(asset);
        if (s.length<=0) { sequence=Sequence{}; trace("sequence without a length"); return; }
        s.active=true;
        s.before=chobi->cameraBlack;
        chobi->commandWait=s.length;
        trace("sequence "+all[std::size_t(asset)].name+" "+std::to_string(s.length)+" s, fov "+std::to_string(s.fov)+
              ", sounds "+std::to_string(s.sounds.size())+", events "+std::to_string(s.events.size())+(s.director ? "" : " (no director)"));
        tickSequence(0);
    };

    // ShowDeathCall: the words in the middle of the black screen come in FadeSeconds and grow to Scale
    // in ScaleSeconds. Size and BandHeight are taken as percents of the screen height (R083-EYE).
    chobiCommands["BCS_ChobiCommand_ShowDeathCall"]=[=](int object) {
        auto num=[&](const char* n) { const Value* v=prop(object,n); return v && v->kind!=Kind::unknown ? number(*v) : 0.0; };
        auto flag=[&](const char* n) { const Value* v=prop(object,n); return v && truth(*v); };
        auto tint=[&](const char* n,const char* as,double r,double g,double b,double a) {
            const Value* v=prop(object,n);
            auto c=[&](const char* k,double otherwise) { const Value* f=v ? v->field(k) : nullptr; return f ? number(*f) : otherwise; };
            return colour(as,linear(c("R",r)),linear(c("G",g)),linear(c("B",b)),c("A",a)/255);
        };
        std::string text;
        if (const Value* t=prop(object,"Text")) if (!vm->objects.localize(*t,vm->language,text)) text=t->s;
        pv::ui::Widget* root=screen ? screen->createNative("CanvasPanel") : nullptr;
        pv::ui::Widget* words=screen ? screen->createNative("TextBlock") : nullptr;
        if (!root || !words) return;
        auto put=[&](pv::ui::Widget& w,const char* n,Value v) { v.name=n; w.values[n]=std::move(v); w.touch(); };
        auto plate=[&](Value c,double y0,double y1) {
            pv::ui::Widget* w=screen->createNative("Image");
            if (!w) return;
            w=screen->adopt(*root,*w,"CanvasPanelSlot");
            w->slotInstance.values["LayoutData"]=layout(0,y0,1,y1,0,0,0);
            put(*w,"ColorAndOpacity",std::move(c));
        };
        if (flag("Background")) plate(colour("ColorAndOpacity",0,0,0,1),0,1);
        if (flag("Band")) {
            const double half=num("BandHeight")/200;
            plate(tint("BandColor","ColorAndOpacity",0x28,4,4,0xD9),0.5-half,0.5+half);
        }
        Value font;
        if (const Value* f=prop(object,"Font")) {
            const Value* path=f->field("Path");
            if (const int id=vm->resolve(path ? *path : *f);id>=0) { font.kind=Kind::object; font.object=id; }
        }
        Value face=makeString("Default");
        if (const Value* t=prop(object,"Typeface")) if (!t->s.empty() && t->s!="None") face=*t;
        const double pixels=num("Size")/100*1080;
        put(*words,"Text",makeString(text));
        put(*words,"Font",structure("Font",{named(font,"FontObject"),named(face,"TypefaceFontName"),
            named(makeFloat(pixels*72/96),"Size"),named(makeFloat(num("LetterSpacing")),"LetterSpacing")}));
        put(*words,"ColorAndOpacity",structure("ColorAndOpacity",{tint("Color","SpecifiedColor",255,0,0,255)}));
        put(*words,"RenderTransformPivot",pair("RenderTransformPivot",0.5,0.5));
        words=screen->adopt(*root,*words,"CanvasPanelSlot");
        words->slotInstance.values["bAutoSize"]=named(makeBool(true),"bAutoSize");
        words->slotInstance.values["LayoutData"]=layout(0.5,0.5,0.5,0.5,0,0,0.5);
        if (deathCall) screen->removeFromViewport(*deathCall);
        put(*root,"RenderOpacity",makeFloat(0));
        screen->addToViewport(*root,900);
        deathCall=root;
        deathText=words;
        deathTime=0;
        deathScale=num("Scale");
        deathScaleTime=num("ScaleSeconds");
        chobi->fadeOpacity(root,1,num("FadeSeconds"));
        if (flag("Wait")) chobi->commandWait=num("FadeSeconds");
        if (const Value* sound=prop(object,"Sound")) {
            const Value* path=sound->field("Path");
            Value v;
            v.kind=Kind::object;
            v.object=vm->resolve(path ? *path : *sound);
            if (v.object>=0) pv::audio::uiSound(*vm,&v,float(num("Volume")));
        }
        trace("death call shown");
    };
    chobiCommands["BCS_ChobiCommand_HideDeathCall"]=[=](int object) {
        if (!deathCall) return;
        const Value* v=prop(object,"FadeSeconds");
        const Value* wait=prop(object,"Wait");
        const double seconds=v ? number(*v) : 0;
        chobi->fadeOpacity(deathCall,0,seconds);
        chobi->leave(deathCall,seconds);
        if (wait && truth(*wait)) chobi->commandWait=seconds;
        deathCall=deathText=nullptr;
        trace("death call hidden");
    };
}
void MainGame::tickSequence(double dt) {
    if (deathText && deathScaleTime>0 && deathTime<deathScaleTime) {
        deathTime=std::min(deathScaleTime,deathTime+dt);
        const double k=1+(deathScale-1)*deathTime/deathScaleTime;
        deathText->values["RenderTransform"]=structure("RenderTransform",{pair("Scale",k,k)});
        deathText->touch(false);
    }
    if (!sequence.active) return;
    Sequence& s=sequence;
    s.time+=dt;
    if (s.hasFade) {
        double black=0;
        if (pv::ui::channelValue(s.fade,s.time,black)) {
            black=std::min(1.0,std::max(0.0,black));
            chobi->cameraFade(black,black,0);
        }
    }
    for (auto& a:s.sounds) if (!a.done && s.time>=a.at) { a.done=true; pv::audio::uiSound(*vm,&a.sound); }
    for (std::size_t k=0;k<s.events.size();++k) if (!s.events[k].done && s.time>=s.events[k].at) {
        s.events[k].done=true;
        const std::string name=s.events[k].function;
        const bool ran=s.director && vm->event(s.director,name);
        if (vm->trace) vm->trace("sequence event "+name+(ran ? "" : " not run"));
    }
    if (s.time>=s.length) {
        const double before=s.before;
        sequence=Sequence{};
        chobi->cameraFade(before,before,0);
        chobi->playerMoved=true;                                // the camera of the player again
        if (vm->trace) vm->trace("sequence ends");
    }
}
bool MainGame::sequenceCamera(pv::scene::Camera& c) const {
    const Sequence& s=sequence;
    if (!s.active) return false;
    double v[6]={};
    for (int k=0;k<3;++k) {
        pv::ui::channelValue(s.place[k],s.time,v[k]);
        pv::ui::channelValue(s.turn[k],s.time,v[3+k]);
    }
    c.x=v[0]; c.y=v[1]; c.z=v[2];
    c.roll=v[3]; c.pitch=v[4]; c.yaw=v[5];
    c.fov=s.fov;
    for (const auto& shake:s.shakes) if (s.time>=shake.from && s.time<shake.to) {
        // A camera held in a hand (R083-EYE): BP_CameraShake_CameraHand is not evaluated.
        const double t=s.time-shake.from, ease=std::min(1.0,std::min(t,shake.to-s.time)*4)*shake.scale;
        c.pitch+=ease*std::sin(t*2*kPi*0.9);
        c.yaw+=ease*std::sin(t*2*kPi*0.6+1);
        break;
    }
    return true;
}
}

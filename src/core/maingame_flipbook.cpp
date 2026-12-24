// Paper2D flipbooks of the actors and their per-frame events (R083): what UPaperFlipbookComponent does
// between two frames of the picture (play, stop, end of a book, OnFinishedPlaying), SetVisibility with
// its children, and ReceiveTick of the two actors that turn to the camera (BP_LPCandle_C, the flame, and
// BP_LookPlayerCamera_C, Fam behind the counter in the search). The drawing is maingame_draw.cpp.
#include "core/maingame.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>
#include <functional>

namespace pv::game {
using pv::vm::Instance;
using pv::vm::Call;
using pv::vm::Machine;
using pv::vm::makeBool;
using pv::vm::makeFloat;
using pv::vm::makeObject;
using pv::vm::makeInt;
using pv::vm::number;
using pv::vm::truth;
using pv::vm::integer;
using pv::io::Value;
using pv::io::Kind;

namespace {
double kept(const Instance* c,const char* name,double otherwise) {
    auto it=c->values.find(name);
    return it!=c->values.end() && it->second.kind!=Kind::unknown ? number(it->second) : otherwise;
}
void keep(Instance* c,const char* name,Value v) { v.name=name; c->values[name]=std::move(v); }
Value vec3(double x,double y,double z) {
    Value v;
    v.kind=Kind::structure;
    const std::pair<const char*,double> f[3]={{"X",x},{"Y",y},{"Z",z}};
    for (const auto& [name,value]:f) { Value e=makeFloat(value); e.name=name; v.items.push_back(std::move(e)); }
    return v;
}
bool playing(const Instance* c) {
    auto it=c->values.find("@playing");
    return it==c->values.end() || truth(it->second);        // UPaperFlipbookComponent: bPlaying is true from the start
}
} // namespace

double MainGame::bookLength(int book) const {
    if (book<0) return 0;
    auto it=bookLengths.find(book);
    if (it!=bookLengths.end()) return it->second;
    double frames=0, fps=15;
    if (const Value* k=vm->objects.property(book,"KeyFrames")) for (const auto& e:k->items) {
        const Value* run=e.field("FrameRun");
        frames+=run && run->kind!=Kind::unknown ? number(*run) : 1;
    }
    if (const Value* r=vm->objects.property(book,"FramesPerSecond"); r && r->kind!=Kind::unknown && number(*r)>0) fps=number(*r);
    return bookLengths[book]=frames/fps;
}
// The position of a component in its flipbook: it plays from its creation, looping, until told otherwise.
double MainGame::bookTime(const Instance* c,int book) const {
    const double length=bookLength(book);
    if (length<=0) return 0;
    double t=vm->now;
    bool loop=true;
    if (c) {
        t=playing(c) ? vm->now-kept(c,"@playFrom",0) : kept(c,"@playAt",0);
        if (const Value* l=vm->get(const_cast<Instance*>(c),"bLooping")) if (l->kind!=Kind::unknown) loop=truth(*l);
    }
    if (t<0) return 0;
    return loop ? std::fmod(t,length) : std::min(t,length-1e-6);
}
int MainGame::bookOf(Instance* c) const {
    const Value* v=c ? vm->get(c,"SourceFlipbook") : nullptr;
    if (!v) return -1;
    if (v->object>=0) return v->object;
    if (v->instance) return v->instance->object;
    return v->s.empty() || v->s=="None" ? -1 : vm->resolve(*v);
}

void MainGame::attachFlipbooks() {
    Machine& m=*vm;
    auto watch=[this](Instance* c) { if (std::find(books.begin(),books.end(),c)==books.end()) books.push_back(c); };
    // SetFlipbook: another book starts from its first frame, the playback state stays; true when it changed.
    for (const char* key:{"PaperFlipbookComponent.SetFlipbook","SetFlipbook"})
        m.natives[key]=[this,watch](Call& call) {
            if (!call.self) return;
            const int before=bookOf(call.self);
            Value v=call.args.empty() ? Value{} : *call.args[0];
            keep(call.self,"SourceFlipbook",v);
            const bool changed=bookOf(call.self)!=before;
            if (changed) { keep(call.self,"@playFrom",makeFloat(vm->now)); keep(call.self,"@playAt",makeFloat(0)); }
            watch(call.self);
            call.result=makeBool(changed);
        };
    m.natives["PaperFlipbookComponent.SetLooping"]=[watch](Call& call) {
        if (!call.self || call.args.empty()) return;
        keep(call.self,"bLooping",makeBool(truth(*call.args[0])));
        watch(call.self);
    };
    m.natives["PaperFlipbookComponent.PlayFromStart"]=[this,watch](Call& call) {
        if (!call.self) return;
        keep(call.self,"@playFrom",makeFloat(vm->now));
        keep(call.self,"@playing",makeBool(true));
        watch(call.self);
    };
    m.natives["PaperFlipbookComponent.Play"]=[this,watch](Call& call) {
        if (!call.self) return;
        if (!playing(call.self)) keep(call.self,"@playFrom",makeFloat(vm->now-kept(call.self,"@playAt",0)));
        keep(call.self,"@playing",makeBool(true));
        watch(call.self);
    };
    m.natives["PaperFlipbookComponent.Stop"]=[this](Call& call) {
        if (!call.self) return;
        keep(call.self,"@playAt",makeFloat(bookTime(call.self,bookOf(call.self))));
        keep(call.self,"@playing",makeBool(false));
    };
    m.natives["PaperFlipbookComponent.IsPlaying"]=[](Call& call) { call.result=makeBool(call.self && playing(call.self)); };
    // SetVisibility(bNewVisibility, bPropagateToChildren): the glass hides its number and label this way.
    m.natives["SceneComponent.SetVisibility"]=[this](Call& call) {
        Instance* c=call.self;
        if (!c || call.args.empty()) return;
        const bool on=truth(*call.args[0]);
        keep(c,"bVisible",makeBool(on));
        if (call.args.size()<2 || !truth(*call.args[1]) || !c->outer) return;
        std::vector<Instance*> parts;
        for (auto& [name,v]:c->outer->values) if (v.kind==Kind::object && v.instance && v.instance!=c && v.instance->outer==c->outer) parts.push_back(v.instance);
        for (Instance* part:parts) {
            Instance* up=part;
            for (int guard=0;guard<16 && up && up!=c;++guard) { const Value* p=vm->get(up,"AttachParent"); up=p ? vm->instance(*p) : nullptr; }
            if (up==c) keep(part,"bVisible",makeBool(on));
        }
    };
    // What BP_LookPlayerCamera needs: her picture, its size, the direction to the camera.
    m.natives["KismetSystemLibrary.LoadAsset_Blocking"]=[this](Call& call) {
        call.result=makeObject(nullptr);
        if (call.args.empty() || call.args[0]->s.empty()) { if (!call.args.empty() && call.args[0]->object>=0) call.result=*call.args[0]; return; }
        const int object=vm->resolve(*call.args[0]);
        if (object>=0) call.result=makeObject(vm->wrap(object));
    };
    m.natives["Texture.Blueprint_GetBuiltTextureSize"]=[this](Call& call) {
        int w=0, h=0;
        const int texture=call.self ? call.self->object : -1;
        if (texture>=0 && textureSize) textureSize(texture,w,h);
        call.result=vec3(w,h,1);
    };
    m.natives["BlueprintTypeConversions.ConvertFVector3fToFVector3d"]=[](Call& call) { if (!call.args.empty()) call.result=*call.args[0]; };
    m.natives["KismetMathLibrary.ProjectPointOnToPlane"]=[](Call& call) {
        double p[3]{}, base[3]{}, n[3]{};
        double* const to[3]={p,base,n};
        const char* const axis[3]={"X","Y","Z"};
        for (std::size_t a=0;a<3 && a<call.args.size();++a)
            for (int k=0;k<3;++k) if (const Value* v=call.args[a]->field(axis[k])) to[a][k]=number(*v);
        const double d=(p[0]-base[0])*n[0]+(p[1]-base[1])*n[1]+(p[2]-base[2])*n[2];
        call.result=vec3(p[0]-n[0]*d,p[1]-n[1]*d,p[2]-n[2]*d);
    };
    m.natives["BCS_PlayerProgressSubsystem.GetFamTableGameLevel"]=[this](Call& call) { call.result=makeInt(famTableLevel()); };
    m.natives["BCS_PlayerProgressSubsystem.GetGameLevelData"]=[this](Call& call) {
        const std::int64_t level=call.args.empty() ? 0 : integer(*call.args[0]);
        call.result=makeObject(nullptr);
        vm->require("/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule");
        const int rule=vm->objects.find("/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule","DA_MainGameRule");
        const Value* levels=rule>=0 ? vm->objects.property(rule,"GameLevelDatas") : nullptr;
        if (levels && level>=1 && level<=std::int64_t(levels->items.size())) {
            const Value v=levels->items[std::size_t(level-1)];
            if (Instance* data=vm->instance(v)) call.result=makeObject(data);
        }
    };
}

// The books that end call OnFinishedPlaying; the picture is drawn again when a shown frame changed.
bool MainGame::tickFlipbooks() {
    for (std::size_t k=0;k<books.size();) {
        Instance* c=books[k];
        if (!c || c->destroyed || (c->outer && c->outer->destroyed)) { books.erase(books.begin()+std::ptrdiff_t(k)); continue; }
        const Value* l=vm->get(c,"bLooping");
        const bool loop=!l || l->kind==Kind::unknown || truth(*l);
        const double length=bookLength(bookOf(c));
        if (loop || !playing(c)) { books.erase(books.begin()+std::ptrdiff_t(k)); continue; }
        if (vm->now-kept(c,"@playFrom",0)<length) { ++k; continue; }
        books.erase(books.begin()+std::ptrdiff_t(k));
        keep(c,"@playAt",makeFloat(length));
        keep(c,"@playing",makeBool(false));
        if (kept(c,"@hideAtEnd",0)!=0) keep(c,"bVisible",makeBool(false));
        auto it=c->values.find("OnFinishedPlaying");
        if (it==c->values.end()) continue;
        pv::watchdog::Scope scope("mg/bookEnd");
        const Value d=it->second;
        vm->broadcast(d);
    }
    bool changed=picturesLate;
    picturesLate=false;
    for (const ShownBook& s:shownBooks)
        if (!(s.component && s.component->destroyed) && bookFrame(s.book,bookTime(s.component,s.book))!=s.frame) { changed=true; break; }
    return changed;
}
int MainGame::bookFrame(int book,double time) const {
    if (book<0) return -1;
    const Value* frames=vm->objects.property(book,"KeyFrames");
    if (!frames || frames->items.empty()) return -1;
    const Value* rate=vm->objects.property(book,"FramesPerSecond");
    const double fps=rate && rate->kind!=Kind::unknown && number(*rate)>0 ? number(*rate) : 15.0;
    const std::int64_t want=time>0 ? std::int64_t(std::floor(time*fps+1e-6)) : 0;
    std::int64_t at=0;
    int sprite=-1;
    for (const auto& f:frames->items) {
        const Value* run=f.field("FrameRun");
        at+=run && run->kind!=Kind::unknown ? std::max<std::int64_t>(0,integer(*run)) : 1;
        const Value* s=f.field("Sprite");
        sprite=s ? s->object : -1;
        if (want<at) break;
    }
    return sprite;
}

bool MainGame::levelShown(const Instance* a) const {
    if (!a || a->object<0) return false;
    auto it=subLevels.find(vm->objects.all[std::size_t(a->object)].package);
    return it!=subLevels.end() && it->second;
}
// ReceiveTick of the actors that turn to the camera, when the camera has moved.
void MainGame::tickActors(double dt) {
    if (!vm) return;
    Value place;
    {
        auto it=vm->natives.find("GetCameraLocation");
        if (it==vm->natives.end()) return;
        std::vector<Value*> none;
        const std::string name="GetCameraLocation";
        Call c{*vm,nullptr,none,place,name,&name};
        it->second(c);
    }
    double at[3]={0,0,0};
    const char* const axes[3]={"X","Y","Z"};
    for (int k=0;k<3;++k) if (const Value* f=place.field(axes[k])) at[k]=number(*f);
    const bool moved=std::fabs(at[0]-tickCamera[0])+std::fabs(at[1]-tickCamera[1])>0.05;
    // The wall of the first night puts the knight away while its level is there (R087).
    if (passageVersion!=subLevelVersion) {
        passageVersion=subLevelVersion;
        for (std::size_t k=0;k<actors.size();++k) {
            Instance* a=actors[k];
            if (!a || a->destroyed || a->cls!="BP_Event000_PassageBlock_C") continue;
            const bool shown=levelShown(a);
            if (shown==(kept(a,"@shown",0)!=0)) continue;
            keep(a,"@shown",makeFloat(shown ? 1 : 0));
            if (vm->trace) vm->trace(std::string("passage block ")+(shown ? "begins" : "ends"));
            if (shown) vm->event(a,"ReceiveBeginPlay");
            else vm->event(a,"ReceiveEndPlay",{makeInt(0)});
        }
    }
    for (Instance* a:turning) {
        if (!a || a->destroyed) continue;
        if (a->cls=="BP_LookPlayerCamera_C") {
            // Its level is loaded when the search begins after a win: BeginPlay takes the figure of
            // the level of the table (SearchFamTexture), or the one saved in the level.
            const bool shown=levelShown(a);
            if (shown!=(kept(a,"@shown",0)!=0)) {
                keep(a,"@shown",makeFloat(shown ? 1 : 0));
                keep(a,"@ticked",makeFloat(0));
                if (shown) {
                    if (const Value* p=vm->get(a,"Plane")) if (Instance* plane=vm->instance(*p))
                        for (const char* n:{"@material:0","RelativeLocation","RelativeScale3D"}) plane->values.erase(n);
                    vm->event(a,"ReceiveBeginPlay");
                }
            }
            if (!shown) continue;
        }
        auto on=a->values.find("bActorTickEnabled");
        const bool enabled=on==a->values.end() || truth(on->second);
        const bool was=kept(a,"@ticked",0)!=0;
        if (!enabled) { if (was) keep(a,"@ticked",makeFloat(0)); continue; }
        if (!moved && was) continue;
        keep(a,"@ticked",makeFloat(1));
        vm->event(a,"ReceiveTick",{makeFloat(dt)});
    }
    for (int k=0;k<3;++k) tickCamera[k]=at[k];
}
} // namespace pv::game
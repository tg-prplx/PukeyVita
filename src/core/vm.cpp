#include "core/vm.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace pv::vm {
using namespace pv::io;
namespace {
U le(const Byte* p) { return p[0]|(U(p[1])<<8)|(U(p[2])<<16)|(U(p[3])<<24); }
std::uint64_t wide(const Byte* p) { return le(p)|(std::uint64_t(le(p+4))<<32); }
constexpr std::uint64_t parm=0x80, outParm=0x100, returnParm=0x400, constParm=0x2;
std::string leafOf(const std::string& path) {
    const auto k=path.find_last_of("./:");
    return k==std::string::npos ? path : path.substr(k+1);
}
void utf8(std::string& out,U c) {
    if (c<0x80) out+=char(c);
    else if (c<0x800) { out+=char(0xc0|(c>>6)); out+=char(0x80|(c&63)); }
    else if (c<0x10000) { out+=char(0xe0|(c>>12)); out+=char(0x80|((c>>6)&63)); out+=char(0x80|(c&63)); }
    else { out+=char(0xf0|(c>>18)); out+=char(0x80|((c>>12)&63)); out+=char(0x80|((c>>6)&63)); out+=char(0x80|(c&63)); }
}
}
bool truth(const Value& v) {
    switch (v.kind) {
    case Kind::float32: case Kind::float64: return v.f!=0;
    case Kind::object: case Kind::softObject: case Kind::softClass: case Kind::lazy: return v.instance ? !v.instance->destroyed : v.object>=0;
    case Kind::str: case Kind::name: return !v.s.empty();
    default: return v.i!=0 || (v.instance && !v.instance->destroyed) || v.object>=0;
    }
}
double number(const Value& v) { return v.kind==Kind::float32 || v.kind==Kind::float64 ? v.f : double(v.i); }
std::int64_t integer(const Value& v) { return v.kind==Kind::float32 || v.kind==Kind::float64 ? std::int64_t(v.f) : v.i; }
std::string string(const Objects& o,const Value& v) {
    switch (v.kind) {
    case Kind::str: case Kind::name: case Kind::softObject: case Kind::softClass: return v.s;
    case Kind::text: { std::string out; if (o.localize(v,"en",out)) return out; return v.s; }
    case Kind::float32: case Kind::float64: { char b[64]; std::snprintf(b,sizeof(b),"%g",v.f); return b; }
    case Kind::boolean: return v.i ? "true" : "false";
    case Kind::object: return v.object>=0 ? o.all[std::size_t(v.object)].name : v.instance ? v.instance->cls : "None";
    default: return std::to_string(v.i);
    }
}
bool localized(const Objects& o,const Value& v,const std::string& language,std::string& out) {
    if (v.kind!=Kind::text || v.type!="@format" || v.items.size()<2) return o.localize(v,language,out);
    auto part=[&](const Value& p) { std::string s; if (!localized(o,p,language,s)) s=string(o,p); return s; };
    const std::string pattern=part(v.items[0]);
    out.clear();
    for (std::size_t i=0;i<pattern.size();++i) {
        const auto close=pattern[i]=='{' ? pattern.find('}',i) : std::string::npos;
        if (close==std::string::npos) { out+=pattern[i]; continue; }
        const std::string key=pattern.substr(i+1,close-i-1);
        const Value* found=nullptr;
        for (auto& e:v.items[1].items) if (const Value* nm=e.field("ArgumentName")) if (nm->s==key) found=&e;
        if (!found) { out+=pattern.substr(i,close-i+1); i=close; continue; }
        const Value* type=found->field("ArgumentValueType");
        const std::int64_t t=type ? integer(*type) : 4;
        char b[64];
        if (t==0 || t==1) { const Value* n=found->field("ArgumentValueInt"); std::snprintf(b,sizeof(b),"%lld",(long long)(n ? integer(*n) : 0)); out+=b; }
        else if (t==2 || t==3) { const Value* n=found->field(t==2 ? "ArgumentValueFloat" : "ArgumentValueDouble"); std::snprintf(b,sizeof(b),"%g",n ? number(*n) : 0.0); out+=b; }
        else if (const Value* n=found->field("ArgumentValue")) out+=part(*n);
        i=close;
    }
    return true;
}Value makeBool(bool b) { Value v; v.kind=Kind::boolean; v.i=b; return v; }
Value makeInt(std::int64_t i) { Value v; v.kind=Kind::int32; v.i=i; return v; }
Value makeFloat(double f) { Value v; v.kind=Kind::float64; v.f=f; return v; }
Value makeString(const std::string& s) { Value v; v.kind=Kind::str; v.s=s; return v; }
Value makeObject(Instance* i) { Value v; v.kind=Kind::object; v.instance=i; if (i) v.object=-1; return v; }
void assign(Value& dst,const Value& src) {
    if (&dst==&src) return;
    if (src.items.empty()) {
        // Plain values keep the buffers of dst. src may be an element of dst: items go last.
        dst.kind=src.kind;
        dst.type=src.type;
        dst.i=src.i;
        dst.f=src.f;
        dst.s=src.s;
        dst.object=src.object;
        dst.instance=src.instance;
        dst.items.clear();
        return;
    }
    std::string name=std::move(dst.name);
    Value copy=src;
    dst=std::move(copy);
    dst.name=std::move(name);
}
Value* member(Value& v,const char* name) {
    if (v.kind==Kind::unknown) v.kind=Kind::structure;
    const std::string_view wanted(name);
    for (auto& f:v.items) if (f.name==wanted) return &f;
    Value f;
    f.name=name;
    v.items.push_back(f);
    return &v.items.back();
}

struct Machine::Frame {
    const Function& f;
    Instance* self;                            // object of the frame
    ValueMap* locals;
    Instance* ctx=self;                        // object of the current expression (EX_Context)
    Instance* lastVarCtx=nullptr;              // owner of the last instance-variable expression
    Value* lastVarVal=nullptr;
    std::size_t base=0;                        // first temporary of the frame
    Frame(const Function& fn,Instance* s,ValueMap* l,std::size_t b) : f(fn),self(s),locals(l),ctx(s),base(b) {}
    U p=0;
    std::vector<U> flow;
    bool done=false, failed=false;
    U budget=0;                                // pg: step limit is per frame; steps stays the total
};

Machine::Machine(Mount& m) : objects(*m.objects()), mount(m) {
    index();
    const_cast<Objects&>(objects).requireTable=[this](const std::string& name) { require("/Game/Bacchus/Text/"+name); };
    // Timer manager (KismetSystemLibrary K2_* timer functions).
    auto handleOf=[](const Value* v) -> std::int64_t {
        if (!v) return 0;
        if (const Value* h=v->field("Handle")) return h->i;
        return v->i;
    };
    auto makeHandle=[](std::int64_t h) {
        Value v;
        v.kind=Kind::structure;
        v.type="TimerHandle";
        Value f=makeInt(h);
        f.kind=Kind::uint64;
        f.name="Handle";
        v.items.push_back(f);
        return v;
    };
    auto start=[this,makeHandle](Call& c,Instance* target,const std::string& function,double time,bool loop) {
        if (!target || function.empty() || time<=0) { c.result=makeHandle(0); return; }
        Timer t;
        t.handle=nextTimer++;
        t.target=target;
        t.function=function;
        t.rate=time;
        t.at=now+time;
        t.loop=loop;
        timers.push_back(t);
        c.result=makeHandle(t.handle);
    };
    natives["KismetSystemLibrary.K2_SetTimerDelegate"]=[start](Call& c) {
        const Value* d=c.args.size()>0 ? c.args[0] : nullptr;
        start(c,d ? d->instance : nullptr,d ? d->s : std::string(),c.args.size()>1 && c.args[1] ? number(*c.args[1]) : 0,
              c.args.size()>2 && c.args[2] && truth(*c.args[2]));
    };
    natives["KismetSystemLibrary.K2_SetTimer"]=[this,start](Call& c) {
        Instance* target=c.args.size()>0 && c.args[0] ? c.args[0]->instance : nullptr;
        start(c,target,c.args.size()>1 && c.args[1] ? c.args[1]->s : std::string(),c.args.size()>2 && c.args[2] ? number(*c.args[2]) : 0,
              c.args.size()>3 && c.args[3] && truth(*c.args[3]));
    };
    auto handleArg=[](Call& c) -> Value* {
        for (auto* a:c.args) if (a && a->kind==Kind::structure && (a->type=="TimerHandle" || a->field("Handle"))) return a;
        return nullptr;
    };
    auto clear=[this,handleArg,handleOf](Call& c) {
        Value* h=handleArg(c);
        const std::int64_t id=handleOf(h);
        for (std::size_t k=0;k<timers.size();++k) if (timers[k].handle==id && id) { timers.erase(timers.begin()+std::ptrdiff_t(k)); break; }
        if (h) if (Value* f=member(*h,"Handle")) { f->i=0; f->kind=Kind::uint64; }
    };
    natives["KismetSystemLibrary.K2_ClearAndInvalidateTimerHandle"]=clear;
    natives["KismetSystemLibrary.K2_ClearTimerHandle"]=clear;
    natives["KismetSystemLibrary.K2_InvalidateTimerHandle"]=[handleArg](Call& c) {
        if (Value* h=handleArg(c)) if (Value* f=member(*h,"Handle")) f->i=0;
        c.result=Value{};
    };
    natives["KismetSystemLibrary.K2_IsValidTimerHandle"]=[handleArg,handleOf](Call& c) { c.result=makeBool(handleOf(handleArg(c))!=0); };
    natives["KismetSystemLibrary.K2_IsTimerActiveHandle"]=[this,handleArg,handleOf](Call& c) {
        const std::int64_t id=handleOf(handleArg(c));
        bool on=false;
        for (auto& t:timers) on|=t.handle==id && id && !t.paused;
        c.result=makeBool(on);
    };
    natives["KismetSystemLibrary.K2_PauseTimerHandle"]=[this,handleArg,handleOf](Call& c) {
        const std::int64_t id=handleOf(handleArg(c));
        for (auto& t:timers) if (t.handle==id) t.paused=true;
    };
    natives["KismetSystemLibrary.K2_UnPauseTimerHandle"]=[this,handleArg,handleOf](Call& c) {
        const std::int64_t id=handleOf(handleArg(c));
        for (auto& t:timers) if (t.handle==id) t.paused=false;
    };
    natives["KismetSystemLibrary.K2_GetTimerRemainingTimeHandle"]=[this,handleArg,handleOf](Call& c) {
        const std::int64_t id=handleOf(handleArg(c));
        double left=-1;
        for (auto& t:timers) if (t.handle==id) left=t.at-now;
        c.result=makeFloat(left);
    };
}
void Machine::index() {
    if (indexed<objects.all.size()) {
        findCache.clear();
        superCache.clear();
        nativeClasses.clear();
        ++version;
    }
    for (std::size_t k=indexed;k<objects.all.size();++k) {
        const Object& ob=objects.all[k];
        if (ob.cls=="Function" && ob.outer>=0) functionIndex[{ob.outer,ob.name}]=int(k);
        else if (ob.cls.size()>14 && ob.cls.compare(ob.cls.size()-14,14,"GeneratedClass")==0) classIndex[ob.name]=int(k);
    }
    indexed=objects.all.size();
}
bool Machine::require(const std::string& package) {
    pv::watchdog::Scope loadScope("load/package");
    if (mount.loaded(package)) return true;
    U added=0;
    const pv::io::Status s=mount.require(package,&added);
    if (trace) trace("require "+package+" packages "+std::to_string(added)+(s==pv::io::Status::ok ? "" : " failed"));
    index();
    return s==pv::io::Status::ok && mount.loaded(package);
}
int Machine::resolve(const Value& v) {
    if (v.object>=0) return v.object;
    std::string path=v.s;
    if (path.compare(0,6,"/Game/")) return -1;
    const auto dot=path.find('.');
    const std::string package=path.substr(0,dot);
    std::string name=dot==std::string::npos ? package.substr(package.rfind('/')+1) : path.substr(dot+1);
    if (const auto colon=name.find(':'); colon!=std::string::npos) name=name.substr(colon+1);
    if (!require(package)) return -1;
    return objects.find(package,name);
}
int Machine::classOf(const std::string& leaf) const {
    auto it=classIndex.find(leaf);
    return it==classIndex.end() ? -1 : it->second;
}
int Machine::super(int classObject) const {
    if (classObject<0) return -1;
    if (const int* known=superCache.find(std::uint64_t(classObject)+1)) return *known;
    const TypeLayout* l=objects.findClass(objects.all[std::size_t(classObject)].name);
    const int result=l ? classOf(l->super) : -1;
    // Packages may have been registered since the last index(): such an answer is not final.
    if (indexed==objects.all.size()) superCache.put(std::uint64_t(classObject)+1,result);
    return result;
}
std::string Machine::nativeClass(int classObject) const {
    if (indexed!=objects.all.size()) return findNativeClass(classObject);
    auto it=nativeClasses.find(classObject);
    if (it==nativeClasses.end()) it=nativeClasses.emplace(classObject,findNativeClass(classObject)).first;
    return it->second;
}
std::string Machine::findNativeClass(int classObject) const {
    std::string c=classObject>=0 ? objects.all[std::size_t(classObject)].name : std::string();
    for (int k=0;k<32 && !c.empty() && c!="-";++k) {
        if (classOf(c)<0) return c;
        const TypeLayout* l=objects.findClass(c);
        if (!l) return c;
        c=l->super;
    }
    return c;
}
bool Machine::isA(const Instance* i,const std::string& cls) const {
    return i && (i->cls==cls || objects.isA(i->cls,cls.c_str()));
}
Machine::~Machine() { const_cast<Objects&>(objects).requireTable=nullptr; }
void Machine::resetWorld() {
    for (auto& [k,i]:wrapped)
        if (i && objects.all[std::size_t(k)].package.find("/Maps/")!=std::string::npos) {
            i->values.clear();
            i->frame.clear();                       // DoOnce of the last visit: the box at the bar stayed silent (R084)
            i->destroyed=false;
        }
    for (auto& [p,i]:named)
        if (i && (isA(i.get(),"WorldSubsystem") || i->cls=="BCS_MainGameDirector" || i->cls=="BCS_AbilitySystemComponent" ||
                  i->cls=="GameMode" || i->cls=="PlayerCameraManager")) i->values.clear();
}
Instance* Machine::wrap(int object) {
    if (object<0) return nullptr;
    auto& slot=wrapped[object];
    if (!slot) {
        slot=std::make_unique<Instance>();
        slot->object=object;
        const Object& ob=objects.all[std::size_t(object)];
        slot->cls=ob.cls;
        slot->classObject=ob.classObject;
    }
    return slot.get();
}
Instance* Machine::instance(const Value& v) {
    if (v.instance) return v.instance;
    if (v.object>=0) return wrap(v.object);
    if (v.s.empty() || v.s=="None") return nullptr;
    return wrap(resolve(v));
}
std::uint32_t Machine::random() {
    seed^=seed<<13;
    seed^=seed>>7;
    seed^=seed<<17;
    return std::uint32_t(seed>>32);
}
Instance* Machine::wrap(const std::string& path) {
    if (path.empty()) return nullptr;
    auto& slot=named[path];
    if (!slot) {
        slot=std::make_unique<Instance>();
        std::string leaf=leafOf(path);
        if (!leaf.compare(0,9,"Default__")) leaf=leaf.substr(9);
        slot->cls=leaf;
        slot->classObject=classOf(leaf);
    }
    return slot.get();
}
bool Machine::warm(const std::string& package) {
    auto& pkg=packages[package];
    if (pkg) return true;
    pkg=std::make_shared<std::vector<Byte>>();
    if (mount.packageData(package,*pkg)==Status::ok) return true;
    packages.erase(package);
    return false;
}
const Function* Machine::load(int object) {
    if (object<0) return nullptr;
    pv::watchdog::Scope loadScope("vm/load");
    auto it=functions.find(object);
    if (it!=functions.end()) return it->second.get();
    auto& slot=functions[object];
    const Object& ob=objects.all[std::size_t(object)];
    auto& pkg=packages[ob.package];
    if (!pkg) {
        pkg=std::make_shared<std::vector<Byte>>();
        if (mount.packageData(ob.package,*pkg)!=Status::ok) pkg->clear();
        static const bool traced=std::getenv("PV_TEXTRACE")!=nullptr;
        if (traced && trace) trace("code of "+ob.package+" "+std::to_string(pkg->size())+" for "+ob.name);
    }
    auto tables=objects.tables.find(ob.package);
    if (pkg->size()<64 || !ob.size || tables==objects.tables.end()) return nullptr;
    auto f=std::make_unique<Function>();
    f->object=object;
    f->name=ob.name;
    f->owner=ob.outer>=0 ? objects.all[std::size_t(ob.outer)].name : std::string();
    f->tables=&tables->second;
    f->data=pkg;
    Names names{};
    const Byte* d=pkg->data();
    if (!names.open(d+60,le(d+28)-60)) return nullptr;
    if (!function(names,d+ob.body,ob.size,f->script)) { if (trace) trace("bad function "+ob.name); return nullptr; }
    std::vector<FunctionProperty> props;
    functionProperties(names,d+ob.body,ob.size,props);
    for (auto& p:props) {
        std::string n=f->tables->names.size()>(p.name&0x3fffffff) ? f->tables->names[p.name&0x3fffffff] : std::string("?");
        if (p.number) n+="_"+std::to_string(p.number-1);
        f->props.push_back({n,p.flags,pv::nameHash(n)});
    }
    if (!addresses(f->script,f->starts)) { if (trace) trace("bad code "+ob.name); return nullptr; }
    std::sort(f->starts.begin(),f->starts.end());
    f->ubergraph=!ob.name.compare(0,16,"ExecuteUbergraph");
    slot=std::move(f);
    return slot.get();
}
const Function* Machine::find(int classObject,const std::string& name) {
    if (classObject<0) return nullptr;
    const std::uint64_t key=pv::NameHash(name).key(U(classObject)+1);
    if (const Function* const* known=findCache.find(key)) return *known;
    const Function* found=nullptr;
    for (int k=0;classObject>=0 && k<16;++k,classObject=super(classObject)) {
        auto it=functionIndex.find({classObject,name});
        if (it!=functionIndex.end()) { found=load(it->second); break; }
    }
    if (indexed==objects.all.size()) findCache.put(key,found);
    return found;
}
bool Machine::event(Instance* self,const std::string& name,std::vector<Value> args) {
    if (!self) return false;
    const Function* f=find(self->classObject,name);
    if (!f) return false;
    std::vector<Value*> refs;
    for (auto& a:args) refs.push_back(&a);
    Value result;
    return call(self,*f,refs,&result);
}
bool Machine::call(Instance* self,const Function& f,std::vector<Value*>& args,Value* result) {
    if (depth>48) { ++missing["call depth"]; return false; }
    pv::watchdog::setVmCall(f.owner.c_str(),f.name.c_str());
    ++calls;
    const bool persistent=f.ubergraph && self;
    std::unique_ptr<Function::Locals> own;
    if (!persistent) {
        if (!f.spare.empty()) { own=std::move(f.spare.back()); f.spare.pop_back(); }
        else {
            own=std::make_unique<Function::Locals>();
            own->slots.reserve(f.props.size());
            for (auto& p:f.props) own->slots.push_back(&own->values.at(p.name,p.hash));
        }
    }
    ValueMap& locals=persistent ? self->frame : own->values;
    std::size_t a=0;
    std::vector<std::pair<Value*,Value*>> outs;      // argument, parameter
    Value* ret=nullptr;
    for (std::size_t k=0;k<f.props.size();++k) {
        auto& p=f.props[k];
        if (!(p.flags&parm)) { if (!f.ubergraph) own->slots[k]->name=p.name; continue; }
        Value& slot=persistent ? locals.at(p.name,p.hash) : *own->slots[k];
        if (p.flags&returnParm) { ret=&slot; slot.reset(); continue; }
        if (a<args.size() && args[a]) {
            assign(slot,*args[a]);
            if ((p.flags&outParm) && !(p.flags&constParm)) outs.push_back({args[a],&slot});
        }
        slot.name=p.name;
        ++a;
    }
    if (trace && std::getenv("PV_VM_CALLS")) {
        std::string line="call "+f.owner+"."+f.name+" args "+std::to_string(args.size())+":";
        for (auto& p:f.props) { char b[32]; std::snprintf(b,sizeof(b),"%llx",(unsigned long long)p.flags); line+=" "+p.name+"/"+b; }
        line+=" |";
        for (auto* v:args) line+=" "+(v ? v->name+":"+std::to_string(int(v->kind))+(v->instance ? "*" : "") : std::string("null"));
        trace(line);
    }
    Frame fr(f,self,&locals,tempTop);
    ++depth;
    run(fr);
    --depth;
    tempTop=fr.base;
    for (auto& [dst,from]:outs) assign(*dst,*from);
    if (result && ret) assign(*result,*ret);
    if (own) {
        for (auto& local:own->values) local.second.reset();
        f.spare.push_back(std::move(own));
    }
    return !fr.failed;
}
void Machine::broadcast(const Value& multicast,std::vector<Value*> args) {
    const std::vector<Value> bound=multicast.items;
    for (auto& b:bound) if (b.instance && !b.instance->destroyed)
        if (const Function* f=find(b.instance->classObject,b.s)) {
            if (trace) {
                // A handler with more parameters than were sent reads the rest as 0 (R082).
                std::size_t wanted=0;
                for (auto& p:f->props) wanted+=(p.flags&parm) && !(p.flags&returnParm);
                if (args.size()<wanted) trace("delegate "+f->owner+"."+f->name+" got "+std::to_string(args.size())+" of "+std::to_string(wanted)+" values");
            }
            Value r;
            call(b.instance,*f,args,&r);
        }
}
void Machine::tick(double dt) {
    pv::watchdog::Scope tickScope("vm/tick");
    if (!paused) now+=dt;
    for (auto& t:tickers) t(dt);
    if (paused) return;
    // Due timers fire once per tick (looping ones are rescheduled from now).
    // A handler may stop any timer, its own too: they are found by handle again (R087, the timer
    // after one that stopped itself used to lose a frame).
    std::vector<std::int64_t> due;
    for (auto& t:timers) if (!t.paused && t.at<=now) due.push_back(t.handle);
    for (std::int64_t h:due) {
        const auto it=std::find_if(timers.begin(),timers.end(),[h](const Timer& t) { return t.handle==h; });
        if (it==timers.end() || it->paused || it->at>now) continue;
        const Timer t=*it;
        if (t.loop) it->at=now+std::max(t.rate,1e-3);
        else timers.erase(it);
        if (t.target && !t.target->destroyed) if (const Function* f=find(t.target->classObject,t.function)) {
            std::vector<Value*> none;
            Value r;
            call(t.target,*f,none,&r);
        }
    }
    for (std::size_t k=0;k<latent.size();) {
        if (latent[k].at>now) { ++k; continue; }
        Latent l=latent[k];
        latent.erase(latent.begin()+std::ptrdiff_t(k));
        // Linkage INDEX_NONE: the action has no continuation (FLatentResponse).
        if (l.linkage!=-1 && !l.function.empty() && l.function!="None" && !(l.target && l.target->destroyed))
        if (const Function* f=find(l.target ? l.target->classObject : -1,l.function)) {
            Value link=makeInt(l.linkage);
            std::vector<Value*> args{&link};
            Value r;
            call(l.target,*f,args,&r);
        }
        k=0;
    }
}
bool Machine::jump(Frame& fr,U address) {
    auto& s=fr.f.starts;
    auto it=std::lower_bound(s.begin(),s.end(),std::make_pair(address,U(0)));
    if (it==s.end() || it->first!=address) {
        fr.failed=fr.done=true;
        ++missing["jump target"];
        if (trace) trace("jump target "+std::to_string(address)+" in "+fr.f.owner+"."+fr.f.name);
        return false;
    }
    fr.p=it->second;
    return true;
}
Value* Machine::temp(Frame&) {
    if (tempTop==temps.size()) temps.push_back(std::make_unique<Value>());
    Value* v=temps[tempTop++].get();
    v->reset();
    return v;
}
std::string Machine::fname(Frame& fr) {
    const Byte* c=fr.f.script.code+fr.p;
    fr.p+=8;
    const U i=le(c)&0x3fffffff, n=le(c+4);
    std::string s=i<fr.f.tables->names.size() ? fr.f.tables->names[i] : std::string("?");
    if (n) s+="_"+std::to_string(n-1);
    return s;
}
const Function::Path& Machine::nameAt(Frame& fr) {
    const Function& f=fr.f;
    if (f.decoded.empty()) f.decoded.assign(std::size_t(f.script.bytes)+1,0);
    int& at=f.decoded[fr.p];
    if (!at) {
        Function::Path n;
        n.name=fname(fr);
        n.hash=pv::nameHash(n.name);
        n.end=fr.p;
        f.paths.push_back(std::move(n));
        at=int(f.paths.size());
    }
    const Function::Path& n=f.paths[std::size_t(at)-1];
    fr.p=n.end;
    return n;
}
int Machine::objectRef(Frame& fr,const std::string** path) {
    const std::int32_t index=std::int32_t(le(fr.f.script.code+fr.p));
    fr.p+=4;
    const auto& t=*fr.f.tables;
    if (index>0) return U(index)<=t.exports ? t.base+index-1 : -1;
    if (index<0) {
        const U slot=U(-std::int64_t(index))-1;
        if (slot<t.imports.size()) {
            if (path) *path=&t.imports[slot].path;
            return t.imports[slot].object;
        }
    }
    return -1;
}
const Function::Path& Machine::propertyPath(Frame& fr) {
    const Function& f=fr.f;
    if (f.decoded.empty()) f.decoded.assign(std::size_t(f.script.bytes)+1,0);
    int& at=f.decoded[fr.p];
    if (!at) {
        const U count=le(f.script.code+fr.p);
        fr.p+=4;
        Function::Path last;
        for (U k=0;k<count;++k) last.name=fname(fr);
        fr.p+=4;                               // owner
        last.hash=pv::nameHash(last.name);
        last.end=fr.p;
        f.paths.push_back(std::move(last));
        at=int(f.paths.size());
    }
    const Function::Path& path=f.paths[std::size_t(at)-1];
    fr.p=path.end;
    return path;
}
// The callee of a call instruction: its operand is decoded at the first execution.
Function::Site& Machine::site(Frame& fr,Byte op) {
    const Function& f=fr.f;
    if (f.decoded.empty()) f.decoded.assign(std::size_t(f.script.bytes)+1,0);
    int& at=f.decoded[fr.p];
    if (!at) {
        Function::Site s;
        if (op==0x1b || op==0x45) s.name=fname(fr);
        else {
            const std::string* path=nullptr;
            s.fn=objectRef(fr,&path);
            if (s.fn>=0) s.name=objects.all[std::size_t(s.fn)].name;
            else if (path && !path->empty()) {
                s.name=leafOf(*path);
                const auto dot=path->find('.');
                s.key=dot==std::string::npos ? *path : path->substr(dot+1);
            }
        }
        s.end=fr.p;
        f.sites.push_back(std::move(s));
        at=int(f.sites.size());
    }
    Function::Site& s=f.sites[std::size_t(at)-1];
    fr.p=s.end;
    return s;
}
Value* Machine::variable(Instance* self,const std::string& name,std::uint32_t hash) {
    if (!self) return nullptr;
    auto it=self->values.find(name,hash);
    if (it!=self->values.end()) return &it->second;
    Value v;
    if (!(bind && bind(self,name,v)))
    {
        const Value* d=objects.property(self->object,name.c_str());
        if (!d && self->object<0) d=objects.nativeDefault(self->cls,name);
        if (d) {
            v=*d;
            if (v.kind==Kind::structure)
                if (const Value* n=objects.nativeDefault(self->cls,name); n && n!=d) objects.complete(v,*n);
        }
    }
    v.name=name;
    return &(self->values.at(name,hash)=std::move(v));
}
const Native* Machine::findNative(const Instance* self,const std::string& key,const std::string& name) {
    auto it=natives.find(key);
    if (it==natives.end() && self) {
        std::string c=self->classObject>=0 ? nativeClass(self->classObject) : self->cls;
        for (int k=0;k<32 && !c.empty() && c!="-" && it==natives.end();++k) {
            it=natives.find(c+"."+name);
            const TypeLayout* l=objects.findClass(c);
            if (!l) break;
            c=l->super;
        }
    }
    if (it==natives.end()) it=natives.find(name);
    return it==natives.end() ? nullptr : &it->second;
}
bool Machine::native(Instance* self,Function::Site& site,std::vector<Value*>& args,Value& result) {
    const std::string& key=site.key;
    const std::string& name=site.name;
    // The callback found for this class of self; natives are only added, never removed.
    const int cls=self ? self->classObject : -2;
    const U state=version+U(natives.size())*4096u;
    if (!site.resolved || site.version!=state || site.cls!=cls || (cls==-1 && site.nativeCls!=self->cls)) {
        site.native=findNative(self,key,name);
        site.version=state;
        site.cls=cls;
        site.nativeCls=cls==-1 ? self->cls : std::string();
        site.resolved=true;
    }
    const Native* found=site.native;
    if (trace && std::getenv("PV_VM_CALLS")) {
        std::string line="native "+(key.empty() ? name : key)+" |";
        for (auto* v:args) line+=" "+(v ? v->name+":"+std::to_string(int(v->kind))+(v->instance ? "*" : "") : std::string("null"));
        trace(line);
    }
    Call c{*this,self,args,result,name,&key};
    if (!found && fallback && fallback(c)) return true;
    if (!found) {
        ++missing[key.empty() ? name : key];
        if (trace) {
            std::string line="missing "+(key.empty() ? name : key)+" |";
            for (auto* v:args) if (v) line+=" "+objects.format(*v,1).substr(0,120)+(v->instance ? "("+v->instance->cls+")" : "");
            trace(line);
        }
        return false;
    }
    (*found)(c);
    return true;
}
void Machine::run(Frame& fr) {
    const Script& s=fr.f.script;
    while (!fr.done && fr.p<s.bytes) {
        ++steps;                                // pg: total instructions for diagnostics
        if (++fr.budget>4000000) { ++missing["step limit"]; fr.failed=true; return; } // pg: per-frame guard (was cumulative steps: froze the VM after 4M instructions)
        const Byte op=s.code[fr.p];
        tempTop=fr.base;
        switch (op) {
        case 0x04: ++fr.p; expr(fr); fr.done=true; return;                   // EX_Return
        case 0x53: fr.done=true; return;                                       // EX_EndOfScript
        case 0x06: ++fr.p; jump(fr,le(s.code+fr.p)); break;                   // EX_Jump
        case 0x07: {                                                           // EX_JumpIfNot
            ++fr.p;
            const U target=le(s.code+fr.p);
            fr.p+=4;
            Value* c=expr(fr);
            if (!c || !truth(*c)) jump(fr,target);
            break;
        }
        case 0x4c: ++fr.p; fr.flow.push_back(le(s.code+fr.p)); fr.p+=4; break;
        case 0x4d:                                                             // EX_PopExecutionFlow
            if (fr.flow.empty()) { fr.done=true; return; }
            { const U t=fr.flow.back(); fr.flow.pop_back(); jump(fr,t); }
            break;
        case 0x4f: {                                                           // EX_PopExecutionFlowIfNot
            ++fr.p;
            Value* c=expr(fr);
            if (!c || !truth(*c)) {
                if (fr.flow.empty()) { fr.done=true; return; }
                const U t=fr.flow.back(); fr.flow.pop_back(); jump(fr,t);
            }
            break;
        }
        case 0x4e: { ++fr.p; Value* t=expr(fr); jump(fr,t ? U(integer(*t)) : 0); break; }
        default:
            if (!expr(fr)) { fr.failed=fr.done=true; return; }
        }
    }
}
Value* Machine::callBy(Frame& fr,Byte op) {
    const Script& s=fr.f.script;
    Function::Site& callee=site(fr,op);
    Instance* self=fr.ctx;
    fr.ctx=fr.self;
    std::vector<Value*> args;
    if (s.code[fr.p]!=0x16) args.reserve(6);
    while (fr.p<s.bytes && s.code[fr.p]!=0x16) {
        Value* a=expr(fr);
        if (!a) { fr.ctx=self; return nullptr; }
        args.push_back(a);
    }
    fr.ctx=self;
    ++fr.p;
    Value* result=temp(fr);
    if (callee.fn>=0) {
        // Final call of a Blueprint function: that function, unless the object's class overrides it.
        const int cls=op!=0x68 && op!=0x46 && self ? self->classObject : -1;
        if (!callee.resolved || callee.version!=version || callee.cls!=cls) {
            const Function* f=cls>=0 ? find(cls,callee.name) : nullptr;
            callee.target=f ? f : load(callee.fn);
            callee.version=version;
            callee.cls=cls;
            callee.resolved=true;
        }
        if (callee.target) { call(self,*callee.target,args,result); return result; }
        if (trace) trace("unloadable "+callee.name);
        return result;
    }
    if (callee.key.empty() && self && self->classObject>=0)
        if (const Function* f=find(self->classObject,callee.name)) { call(self,*f,args,result); return result; }
    native(self,callee,args,*result);
    return result;
}
Value* Machine::expr(Frame& fr) {
    const Script& s=fr.f.script;
    if (fr.p>=s.bytes) return nullptr;
    const Byte* c=s.code;
    const Byte op=c[fr.p++];
    switch (op) {
    case 0x00: case 0x48: {                                                    // local, local out
        const Function::Path& n=propertyPath(fr);
        Value& v=fr.locals->at(n.name,n.hash);
        if (v.name.empty()) v.name=n.name;
        return &v;
    }
    case 0x01: {                                                               // instance variable
        const Function::Path& n=propertyPath(fr);
        Value* v=variable(fr.ctx,n.name,n.hash);
        fr.lastVarCtx=fr.ctx;
        fr.lastVarVal=v;
        return v ? v : temp(fr);
    }
    case 0x02: {                                                               // default variable
        const std::string& n=propertyPath(fr).name;
        Value* t=temp(fr);
        if (fr.ctx) if (const Value* d=objects.property(fr.ctx->object,n.c_str())) *t=*d;
        return t;
    }
    case 0x6c: propertyPath(fr); return temp(fr);
    case 0x0f: {                                                               // EX_Let
        propertyPath(fr);
        Value* d=expr(fr);
        Instance* owner=fr.lastVarVal==d ? fr.lastVarCtx : nullptr;
        Value* v=expr(fr);
        if (!d || !v) return nullptr;
        assign(*d,*v);
        if (owner) owner->touch();
        return d;
    }
    case 0x14: case 0x5f: case 0x60: case 0x44: case 0x43: {                  // typed lets
        Value* d=expr(fr);
        Instance* owner=fr.lastVarVal==d ? fr.lastVarCtx : nullptr;
        Value* v=expr(fr);
        if (!d || !v) return nullptr;
        assign(*d,*v);
        if (op==0x14) { d->kind=Kind::boolean; d->i=truth(*v); }
        if (owner) owner->touch();
        return d;
    }
    case 0x64: {                                                               // persistent frame
        const Function::Path& n=propertyPath(fr);
        Value* v=expr(fr);
        if (!v) return nullptr;
        if (fr.self) { Value& d=fr.self->frame.at(n.name,n.hash); assign(d,*v); d.name=n.name; }
        return v;
    }
    // Constants: temp() returns a default value, only the fields of the kind are set.
    case 0x1d: { Value* t=temp(fr); t->kind=Kind::int32; t->i=std::int32_t(le(c+fr.p)); fr.p+=4; return t; }
    case 0x1e: { float f; std::memcpy(&f,c+fr.p,4); fr.p+=4; Value* t=temp(fr); t->kind=Kind::float64; t->f=f; return t; }
    case 0x37: { double f; std::memcpy(&f,c+fr.p,8); fr.p+=8; Value* t=temp(fr); t->kind=Kind::float64; t->f=f; return t; }
    case 0x35: case 0x36: { Value* t=temp(fr); t->kind=Kind::int64; t->i=std::int64_t(wide(c+fr.p)); fr.p+=8; return t; }
    case 0x24: case 0x2c: { Value* t=temp(fr); t->i=c[fr.p++]; t->kind=op==0x24 ? Kind::byte : Kind::int32; return t; }
    case 0x25: case 0x26: { Value* t=temp(fr); t->kind=Kind::int32; t->i=op==0x26; return t; }
    case 0x27: case 0x28: { Value* t=temp(fr); t->kind=Kind::boolean; t->i=op==0x27; return t; }
    case 0x2a: case 0x2d: { Value* t=temp(fr); t->kind=Kind::object; return t; }
    case 0x17: { Value* t=temp(fr); t->kind=Kind::object; t->instance=fr.ctx; return t; }
    case 0x0b: case 0x15: return temp(fr);
    case 0x0c: fr.p+=4; return temp(fr);
    case 0x5b: { Value* t=temp(fr); *t=makeInt(le(c+fr.p)); fr.p+=4; return t; }
    case 0x1f: {
        Value* t=temp(fr);
        t->kind=Kind::str;
        while (fr.p<s.bytes && c[fr.p]) t->s+=char(c[fr.p++]);
        ++fr.p;
        return t;
    }
    case 0x34: {
        Value* t=temp(fr);
        t->kind=Kind::str;
        for (;fr.p+1<s.bytes;fr.p+=2) {
            U u=c[fr.p]|(U(c[fr.p+1])<<8);
            if (!u) { fr.p+=2; break; }
            if (u>=0xd800 && u<0xdc00 && fr.p+3<s.bytes) {
                const U lo=c[fr.p+2]|(U(c[fr.p+3])<<8);
                u=0x10000+((u-0xd800)<<10)+(lo-0xdc00);
                fr.p+=2;
            }
            utf8(t->s,u);
        }
        return t;
    }
    case 0x21: { Value* t=temp(fr); t->kind=Kind::name; t->s=nameAt(fr).name; return t; }
    case 0x20: {
        Value* t=temp(fr);
        t->kind=Kind::object;
        const std::string* path=nullptr;
        t->object=objectRef(fr,&path);
        if (t->object<0 && path) t->s=*path;
        return t;
    }
    case 0x67: { Value* v=expr(fr); Value* t=temp(fr); if (v) *t=*v; t->kind=Kind::softObject; return t; }
    case 0x33: case 0x6d: { Value* t=temp(fr); t->kind=Kind::fieldPath; t->s=propertyPath(fr).name; return t; }
    case 0x11: { propertyPath(fr); Value* t=temp(fr); *t=makeBool(c[fr.p++]!=0); return t; }
    case 0x22: case 0x23: {
        Value* t=temp(fr);
        t->kind=Kind::structure;
        t->type=op==0x22 ? "Rotator" : "Vector";
        const char* const rn[3]={"Pitch","Yaw","Roll"};
        const char* const vn[3]={"X","Y","Z"};
        for (int k=0;k<3;++k) { double d; std::memcpy(&d,c+fr.p+8*k,8); *member(*t,op==0x22 ? rn[k] : vn[k])=makeFloat(d); }
        for (int k=0;k<3;++k) t->items[std::size_t(k)].name=op==0x22 ? rn[k] : vn[k];
        fr.p+=24;
        return t;
    }
    case 0x41: {
        Value* t=temp(fr);
        t->type="Vector3f";
        const char* const vn[3]={"X","Y","Z"};
        for (int k=0;k<3;++k) { float d; std::memcpy(&d,c+fr.p+4*k,4); Value v=makeFloat(d); v.name=vn[k]; *member(*t,vn[k])=v; }
        fr.p+=12;
        return t;
    }
    case 0x2b: { fr.p+=80; Value* t=temp(fr); t->kind=Kind::structure; t->type="Transform"; return t; }
    case 0x29: {                                                               // EX_TextConst
        Value* t=temp(fr);
        t->kind=Kind::text;
        const Byte kind=c[fr.p++];
        switch (kind) {
        case 0x00: case 0xff: break;
        case 0x01: { Value* src=expr(fr); expr(fr); expr(fr); if (src) t->s=src->s; break; }
        case 0x02: case 0x03: { Value* src=expr(fr); if (src) t->s=src->s; break; }
        case 0x04: case 0x05: {
            objectRef(fr);
            Value* table=expr(fr);
            Value* key=expr(fr);
            if (table) t->type=table->s;
            if (key) t->s=key->s;
            break;
        }
        default: return nullptr;
        }
        return t;
    }
    case 0x2f: {                                                               // EX_StructConst
        const std::string* path=nullptr;
        const int so=objectRef(fr,&path);
        fr.p+=4;
        Value* t=temp(fr);
        t->kind=Kind::structure;
        t->type=so>=0 ? objects.all[std::size_t(so)].name : leafOf(path ? *path : std::string());
        auto& fields=const_cast<Objects&>(objects).flat(false,t->type);
        std::size_t k=0;
        std::vector<Value> items;
        while (fr.p<s.bytes && c[fr.p]!=0x30) {
            Value* v=expr(fr);
            if (!v) return nullptr;
            Value copy=*v;
            copy.name=k<fields.size() ? fields[k]->name : std::to_string(k);
            items.push_back(std::move(copy));
            ++k;
        }
        ++fr.p;
        t->items=std::move(items);
        return t;
    }
    case 0x31: {                                                               // EX_SetArray
        Value* d=expr(fr);
        std::vector<Value> items;
        while (fr.p<s.bytes && c[fr.p]!=0x32) { Value* v=expr(fr); if (!v) return nullptr; items.push_back(*v); items.back().name.clear(); }
        ++fr.p;
        if (d) { d->kind=Kind::array; d->items=std::move(items); }
        return d;
    }
    case 0x39: case 0x3b: {                                                    // EX_SetSet, EX_SetMap
        Value* d=expr(fr);
        fr.p+=4;
        const Byte end=op==0x39 ? 0x3a : 0x3c;
        std::vector<Value> items;
        while (fr.p<s.bytes && c[fr.p]!=end) {
            Value* v=expr(fr);
            if (!v) return nullptr;
            if (op==0x3b) {
                Value pair;
                pair.items.push_back(*v);
                Value* w=expr(fr);
                if (!w) return nullptr;
                pair.items.push_back(*w);
                items.push_back(std::move(pair));
            } else items.push_back(*v);
        }
        ++fr.p;
        if (d) { d->kind=op==0x39 ? Kind::set : Kind::map; d->items=std::move(items); }
        return d;
    }
    case 0x65: case 0x3d: case 0x3f: {                                         // array, set, map consts
        propertyPath(fr);
        if (op==0x3f) propertyPath(fr);
        fr.p+=4;
        const Byte end=op==0x65 ? 0x66 : op==0x3d ? 0x3e : 0x40;
        Value* t=temp(fr);
        t->kind=op==0x65 ? Kind::array : op==0x3d ? Kind::set : Kind::map;
        std::vector<Value> items;
        while (fr.p<s.bytes && c[fr.p]!=end) {
            Value* v=expr(fr);
            if (!v) return nullptr;
            if (op==0x3f) {
                Value pair;
                pair.items.push_back(*v);
                Value* w=expr(fr);
                if (!w) return nullptr;
                pair.items.push_back(*w);
                items.push_back(std::move(pair));
            } else items.push_back(*v);
        }
        ++fr.p;
        t->items=std::move(items);
        return t;
    }
    case 0x42: {                                                               // struct member
        const std::string& n=propertyPath(fr).name;
        Value* st=expr(fr);
        if (!st) return nullptr;
        return member(*st,n.c_str());
    }
    case 0x6b: {                                                               // array element by ref
        Value* arr=expr(fr);
        Value* idx=expr(fr);
        if (!arr || !idx) return nullptr;
        const std::int64_t i=integer(*idx);
        if (i>=0 && std::size_t(i)<arr->items.size()) return &arr->items[std::size_t(i)];
        ++missing["array index"];
        return temp(fr);
    }
    case 0x38: {                                                               // EX_Cast
        const Byte kind=c[fr.p++];
        Value* v=expr(fr);
        if (!v) return nullptr;
        if (kind==0x47 || kind==0x49) { Value* t=temp(fr); *t=makeBool(truth(*v)); return t; }
        return v;
    }
    case 0x2e: case 0x13: case 0x52: case 0x54: case 0x55: {                  // casts with a class
        const std::string* path=nullptr;
        const int cls=objectRef(fr,&path);
        Value* v=expr(fr);
        if (!v) return nullptr;
        if (op!=0x2e) return v;
        const std::string leaf=cls>=0 || !path ? std::string() : leafOf(*path);
        const std::string& name=cls>=0 ? objects.all[std::size_t(cls)].name : leaf;
        Value* t=temp(fr);
        t->kind=Kind::object;
        Instance* i=v->instance ? v->instance : v->object>=0 ? wrap(v->object) : nullptr;
        if (i && (isA(i,name) || [&]{ for (int k=i->classObject,d=0;k>=0 && d<16;k=super(k),++d) if (objects.all[std::size_t(k)].name==name) return true; return false; }())) {
            *t=*v;
            t->name.clear();
        }
        return t;
    }
    case 0x19: case 0x1a: case 0x12: {                                         // EX_Context
        Value* ctx=expr(fr);
        if (!ctx) return nullptr;
        fr.p+=4;
        propertyPath(fr);
        Instance* target=ctx->instance ? ctx->instance : ctx->object>=0 ? wrap(ctx->object) :
                         ctx->kind==Kind::object && !ctx->s.empty() ? wrap(ctx->s) : nullptr;
        if (!target) {
            if (op==0x19) ++missing["accessed none"];
            if (trace) trace("accessed none in "+fr.f.owner+"."+fr.f.name+" ctx "+ctx->name+" "+ctx->s);
            U p=fr.p;
            if (!skipExpression(s,p)) return nullptr;
            fr.p=p;
            return temp(fr);
        }
        Instance* saved=fr.ctx;
        fr.ctx=target;
        Value* r=expr(fr);
        fr.ctx=saved;
        return r;
    }
    case 0x51: return expr(fr);                                                // EX_InterfaceContext
    case 0x1b: case 0x45: case 0x1c: case 0x46: case 0x68: return callBy(fr,op);
    case 0x4b: {                                                               // EX_InstanceDelegate
        Value* t=temp(fr);
        t->kind=Kind::delegate;
        t->s=nameAt(fr).name;
        t->instance=fr.ctx;
        return t;
    }
    case 0x61: {                                                               // EX_BindDelegate
        const std::string fn=fname(fr);
        Value* d=expr(fr);
        Value* ob=expr(fr);
        if (!d || !ob) return nullptr;
        d->kind=Kind::delegate;
        d->s=fn;
        d->instance=ob->instance ? ob->instance : ob->object>=0 ? wrap(ob->object) : nullptr;
        return d;
    }
    case 0x5c: case 0x62: {                                                    // add, remove multicast
        Value* d=expr(fr);
        Value* v=expr(fr);
        if (!d || !v) return nullptr;
        d->kind=Kind::inlineMulticast;
        auto same=[&](const Value& e){ return e.instance==v->instance && e.s==v->s; };
        d->items.erase(std::remove_if(d->items.begin(),d->items.end(),same),d->items.end());
        if (op==0x5c) { Value e=*v; e.name.clear(); d->items.push_back(e); }
        return d;
    }
    case 0x5d: { Value* d=expr(fr); if (d) d->items.clear(); return d; }
    case 0x63: {                                                               // EX_CallMulticastDelegate
        objectRef(fr);
        Value* d=expr(fr);
        std::vector<Value*> args;
        while (fr.p<s.bytes && c[fr.p]!=0x16) { Value* a=expr(fr); if (!a) return nullptr; args.push_back(a); }
        ++fr.p;
        if (d) {
            const std::vector<Value> bound=d->items;
            for (auto& b:bound) if (b.instance)
                if (const Function* f=find(b.instance->classObject,b.s)) { Value r; call(b.instance,*f,args,&r); }
        }
        return temp(fr);
    }
    case 0x69: {                                                               // EX_SwitchValue
        const U count=c[fr.p]|(U(c[fr.p+1])<<8);
        fr.p+=6;
        Value* index=expr(fr);
        if (!index) return nullptr;
        const Value key=*index;
        Value* chosen=nullptr;
        for (U k=0;k<count;++k) {
            Value* cv=expr(fr);
            if (!cv) return nullptr;
            fr.p+=4;
            const bool match=!chosen && ((cv->kind==Kind::name || cv->kind==Kind::str) ? cv->s==key.s : integer(*cv)==integer(key));
            if (match) chosen=expr(fr);
            else { U p=fr.p; if (!skipExpression(s,p)) return nullptr; fr.p=p; }
        }
        if (!chosen) return expr(fr);
        U p=fr.p;
        if (!skipExpression(s,p)) return nullptr;
        fr.p=p;
        return chosen;
    }
    case 0x09: fr.p+=3; return expr(fr);                                       // EX_Assert
    case 0x18: fr.p+=4; return expr(fr);                                       // EX_Skip
    case 0x5a: case 0x5e: case 0x50: return temp(fr);
    case 0x6a: { const Byte k=c[fr.p++]; if (k==4) fname(fr); return temp(fr); }
    default: {
        char b[32];
        std::snprintf(b,sizeof(b),"opcode 0x%02x",op);
        ++missing[b];
        return nullptr;
    }
    }
}
}

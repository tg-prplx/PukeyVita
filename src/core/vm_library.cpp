// Natives of the engine's Blueprint function libraries used by the game's scripts (R022):
// KismetMathLibrary, KismetStringLibrary, KismetTextLibrary, KismetArrayLibrary and
// KismetSystemLibrary, matched by function name pattern. Semantics follow the UE functions.
#include "core/vm.hpp"
#include "core/audio.hpp"
#include <regex>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

namespace pv::vm {
namespace {
bool starts(const std::string& s,const char* p) { return !s.compare(0,std::strlen(p),p); }
bool has(const std::string& s,const char* p) { return s.find(p)!=std::string::npos; }
bool isFloat(const Value& v) { return v.kind==Kind::float32 || v.kind==Kind::float64; }
bool floaty(const std::string& n) {
    return has(n,"Double") || has(n,"Float") || has(n,"Vector") || has(n,"Real") || has(n,"Lerp") || has(n,"Range");
}
Value numeric(double d,bool f) { return f ? makeFloat(d) : makeInt(std::int64_t(d)); }
bool sameObject(const Value& a,const Value& b) {
    // A runtime object and a reference to its loaded object (level actors, assets) are the same.
    if (a.instance && !b.instance && b.object>=0) return a.instance->object==b.object;
    if (b.instance && !a.instance && a.object>=0) return b.instance->object==a.object;
    if (a.instance || b.instance) return a.instance==b.instance;
    return a.object==b.object && a.s==b.s;
}
// Componentwise binary operation for structs (vectors, colors) and numbers.
Value binary(const Value& a,const Value& b,bool f,double (*op)(double,double)) {
    if (a.kind==Kind::structure || b.kind==Kind::structure) {
        const Value& s=a.kind==Kind::structure ? a : b;
        Value out=s;
        out.name.clear();
        for (auto& it:out.items) {
            const Value* x=a.kind==Kind::structure ? a.field(it.name.c_str()) : &a;
            const Value* y=b.kind==Kind::structure ? b.field(it.name.c_str()) : &b;
            it=numeric(op(x ? number(*x) : 0,y ? number(*y) : 0),true);
            it.name=s.items[std::size_t(&it-&out.items[0])].name;
        }
        return out;
    }
    return numeric(op(number(a),number(b)),f || isFloat(a) || isFloat(b));
}
int compare(const Value& a,const Value& b) {
    if (a.kind==Kind::str || a.kind==Kind::name || a.kind==Kind::text) return a.s.compare(b.s);
    const double x=number(a), y=number(b);
    return x<y ? -1 : x>y ? 1 : 0;
}
bool equal(const Value& a,const Value& b) {
    if (a.kind==Kind::object || b.kind==Kind::object || a.instance || b.instance) return sameObject(a,b);
    if (a.kind==Kind::str || a.kind==Kind::name || a.kind==Kind::text) return a.s==b.s;
    if (a.kind==Kind::structure) {
        for (auto& f:a.items) { const Value* g=b.field(f.name.c_str()); if (!g || !equal(f,*g)) return false; }
        return true;
    }
    return std::fabs(number(a)-number(b))<1e-9;
}
double vadd(double a,double b) { return a+b; }
double vsub(double a,double b) { return a-b; }
double vmul(double a,double b) { return a*b; }
double vdiv(double a,double b) { return b!=0 ? a/b : 0; }
Value structure(const char* type,std::initializer_list<std::pair<const char*,double>> fields) {
    Value v;
    v.kind=Kind::structure;
    v.type=type;
    for (auto& [n,d]:fields) { Value f=makeFloat(d); f.name=n; v.items.push_back(f); }
    return v;
}
}
// Returns true when the name is a library function handled here.
bool library(Call& c) {
    const std::string& n=c.name;
    auto& a=c.args;
    auto arg=[&](std::size_t i)->Value& { static Value none; none=Value{}; return i<a.size() && a[i] ? *a[i] : none; };
    Value& r=c.result;
    const Objects& o=c.vm.objects;
    // Comparison and logic.
    if (starts(n,"Not_PreBool")) { r=makeBool(!truth(arg(0))); return true; }
    if (starts(n,"BooleanAND")) { r=makeBool(truth(arg(0)) && truth(arg(1))); return true; }
    if (starts(n,"BooleanOR")) { r=makeBool(truth(arg(0)) || truth(arg(1))); return true; }
    if (starts(n,"BooleanXOR")) { r=makeBool(truth(arg(0))!=truth(arg(1))); return true; }
    if (starts(n,"BooleanNAND")) { r=makeBool(!(truth(arg(0)) && truth(arg(1)))); return true; }
    if (starts(n,"EqualEqual_") || starts(n,"NotEqual_")) {
        bool e=equal(arg(0),arg(1));
        if (has(n,"Stri")) { std::string x=arg(0).s,y=arg(1).s; for (auto& ch:x) ch=char(std::tolower(ch)); for (auto& ch:y) ch=char(std::tolower(ch)); e=x==y; }
        r=makeBool(starts(n,"EqualEqual_") ? e : !e);
        return true;
    }
    if (starts(n,"LessEqual_")) { r=makeBool(compare(arg(0),arg(1))<=0); return true; }
    if (starts(n,"GreaterEqual_")) { r=makeBool(compare(arg(0),arg(1))>=0); return true; }
    if (starts(n,"Less_")) { r=makeBool(compare(arg(0),arg(1))<0); return true; }
    if (starts(n,"Greater_")) { r=makeBool(compare(arg(0),arg(1))>0); return true; }
    if (n=="IsValid" || n=="IsValidClass" || n=="IsValidSoftObjectReference") { r=makeBool(truth(arg(0))); return true; }
    // KismetSystemLibrary.Set<Type>PropertyByName(Object, PropertyName, Value): a variable of a
    // runtime object (exposed-on-spawn widget variables are set this way before construction).
    if (starts(n,"Set") && has(n,"PropertyByName") && c.args.size()>=3) {
        if (Instance* t=arg(0).instance) {
            const std::string name=string(o,arg(1));
            Value v=arg(2);
            v.name=name;
            t->values[name]=v;
        }
        return true;
    }
    // Arithmetic.
    const bool f=floaty(n);
    if (starts(n,"Add_")) { r=binary(arg(0),arg(1),f,vadd); return true; }
    if (starts(n,"Subtract_")) { r=binary(arg(0),arg(1),f,vsub); return true; }
    if (starts(n,"Multiply_")) { r=binary(arg(0),arg(1),f,vmul); return true; }
    if (starts(n,"Divide_")) {
        if (!f && !isFloat(arg(0))) { const auto d=integer(arg(1)); r=makeInt(d ? integer(arg(0))/d : 0); }
        else r=binary(arg(0),arg(1),f,vdiv);
        return true;
    }
    if (starts(n,"Percent_")) {
        if (f) r=makeFloat(number(arg(1)) ? std::fmod(number(arg(0)),number(arg(1))) : 0);
        else { const auto d=integer(arg(1)); r=makeInt(d ? integer(arg(0))%d : 0); }
        return true;
    }
    if (n=="Negate_Double" || n=="Negate_Int") { r=numeric(-number(arg(0)),f); return true; }
    if (n=="FMin" || n=="Min") { r=numeric(std::min(number(arg(0)),number(arg(1))),n=="FMin"); return true; }
    if (n=="FMax" || n=="Max") { r=numeric(std::max(number(arg(0)),number(arg(1))),n=="FMax"); return true; }
    // InRange_IntInt / InRange_FloatFloat(Value, Min, Max, InclusiveMin, InclusiveMax).
    if (n=="InRange_IntInt" || n=="InRange_FloatFloat" || n=="InRange_Int64Int64") {
        const double v=number(arg(0)), lo=number(arg(1)), hi=number(arg(2));
        r=makeBool((truth(arg(3)) ? v>=lo : v>lo) && (truth(arg(4)) ? v<=hi : v<hi));
        return true;
    }
    if (n=="Square") { const double v=number(arg(0)); r=numeric(v*v,isFloat(arg(0))); return true; }
    if (n=="FClamp" || n=="Clamp") { r=numeric(std::max(number(arg(1)),std::min(number(arg(2)),number(arg(0)))),n=="FClamp"); return true; }
    if (n=="Abs" || n=="Abs_Int") { r=numeric(std::fabs(number(arg(0))),n=="Abs"); return true; }
    if (n=="FTrunc" || n=="FTrunc64") { r=makeInt(std::int64_t(std::trunc(number(arg(0))))); return true; }
    // Timespans are kept as seconds (MediaPlayer.GetDuration): GetSeconds is the seconds part
    // (0..59), GetTotalSeconds the whole span.
    if (n=="GetSeconds") { r=makeInt(std::int64_t(std::floor(number(arg(0))))%60); return true; }
    if (n=="GetTotalSeconds") { r=makeFloat(number(arg(0))); return true; }
    if (n=="Round" || n=="Round64") { r=makeInt(std::int64_t(std::lround(number(arg(0))))); return true; }
    if (n=="FFloor" || n=="FFloor64") { r=makeInt(std::int64_t(std::floor(number(arg(0))))); return true; }
    if (n=="FCeil" || n=="FCeil64") { r=makeInt(std::int64_t(std::ceil(number(arg(0))))); return true; }
    if (n=="Sin") { r=makeFloat(std::sin(number(arg(0)))); return true; }
    if (n=="Cos") { r=makeFloat(std::cos(number(arg(0)))); return true; }
    if (n=="Lerp") { const double x=number(arg(0)),y=number(arg(1)),t=number(arg(2)); r=makeFloat(x+(y-x)*t); return true; }
    if (n=="And_IntInt") { r=makeInt(integer(arg(0))&integer(arg(1))); return true; }
    if (n=="Or_IntInt") { r=makeInt(integer(arg(0))|integer(arg(1))); return true; }
    if (n=="NearlyEqual_FloatFloat") { r=makeBool(std::fabs(number(arg(0))-number(arg(1)))<=number(arg(2))); return true; }
    if (n=="VLerp" || n=="NegateVector" || n=="Vector_ComponentMax" || n=="Vector_ComponentMin" || n=="Normal" || n=="ClampAxes2D") {
        const char* const axes[]={"X","Y","Z"};
        const std::size_t count=n=="ClampAxes2D" ? 2 : 3;
        double x[3]{}, y[3]{};
        for (std::size_t i=0;i<count;++i) {
            if (const Value* v=arg(0).field(axes[i])) x[i]=number(*v);
            if (a.size()>1) if (const Value* v=arg(1).field(axes[i])) y[i]=number(*v);
        }
        const double t=n=="VLerp" ? number(arg(2)) : 0, size=std::sqrt(x[0]*x[0]+x[1]*x[1]+x[2]*x[2]);
        const double least=n=="Normal" && a.size()>1 ? number(arg(1)) : 0;
        for (std::size_t i=0;i<count;++i) {
            if (n=="VLerp") x[i]+=(y[i]-x[i])*t;
            else if (n=="NegateVector") x[i]=-x[i];
            else if (n=="Vector_ComponentMax") x[i]=std::max(x[i],y[i]);
            else if (n=="Vector_ComponentMin") x[i]=std::min(x[i],y[i]);
            else if (n=="Normal") x[i]=size>least && size>0 ? x[i]/size : 0;
            else x[i]=std::max(number(arg(1)),std::min(number(arg(2)),x[i]));
        }
        if (count==2) r=structure("Vector2D",{{"X",x[0]},{"Y",x[1]}});
        else r=structure("Vector",{{"X",x[0]},{"Y",x[1]},{"Z",x[2]}});
        return true;
    }
    if (n=="BreakRotator") {                          // (Rotation, out Roll, out Pitch, out Yaw)
        const char* const order[]={"Roll","Pitch","Yaw"};
        for (std::size_t k=1;k<a.size() && k<4;++k) { const Value* v=arg(0).field(order[k-1]); assign(*a[k],makeFloat(v ? number(*v) : 0)); }
        return true;
    }
    if (n=="MapRangeClamped" || n=="MapRangeUnclamped") {
        const double v=number(arg(0)),a0=number(arg(1)),a1=number(arg(2)),b0=number(arg(3)),b1=number(arg(4));
        double t=a1!=a0 ? (v-a0)/(a1-a0) : 0;
        if (n=="MapRangeClamped") t=std::max(0.0,std::min(1.0,t));
        r=makeFloat(b0+(b1-b0)*t);
        return true;
    }
    if (starts(n,"Select")) {                         // SelectFloat(A,B,bPickA) and friends
        r=truth(arg(2)) ? arg(0) : arg(1);
        r.name.clear();
        return true;
    }
    if (n=="MakeVector2D") { r=structure("Vector2D",{{"X",number(arg(0))},{"Y",number(arg(1))}}); return true; }
    if (n=="MakeVector") { r=structure("Vector",{{"X",number(arg(0))},{"Y",number(arg(1))},{"Z",number(arg(2))}}); return true; }
    if (n=="MakeColor") { r=structure("LinearColor",{{"R",number(arg(0))},{"G",number(arg(1))},{"B",number(arg(2))},{"A",number(arg(3))}}); return true; }
    const char* const rgba[]={"R","G","B","A"};
    if (n=="LinearColorLerp") {
        const Value first=arg(0), second=arg(1);
        const double t=number(arg(2));
        double mix[4];
        for (int k=0;k<4;++k) {
            const Value* x=first.field(rgba[k]);
            const Value* y=second.field(rgba[k]);
            const double from=x ? number(*x) : 0, to=y ? number(*y) : 0;
            mix[k]=from+(to-from)*t;
        }
        r=structure("LinearColor",{{"R",mix[0]},{"G",mix[1]},{"B",mix[2]},{"A",mix[3]}});
        return true;
    }
    if (n=="BreakVector2D" || n=="BreakVector" || n=="BreakColor") {
        const char* const xyz[]={"X","Y","Z"};
        for (std::size_t k=1;k<a.size();++k) {
            const char* fld=n=="BreakColor" ? rgba[std::min<std::size_t>(k-1,3)] : xyz[std::min<std::size_t>(k-1,2)];
            if (const Value* v=arg(0).field(fld)) { assign(*a[k],*v); }
        }
        return true;
    }
    if (starts(n,"MakeLiteral")) { r=arg(0); r.name.clear(); return true; }
    // Random numbers (R023): the game's generator (Machine::random, seeded).
    if (n=="RandomInteger" || n=="RandomInteger64") {
        const std::int64_t end=integer(arg(0));
        r=makeInt(end>0 ? std::int64_t(c.vm.random()%std::uint64_t(end)) : 0);
        return true;
    }
    if (n=="RandomFloat") { r=makeFloat(c.vm.random()/4294967296.0); return true; }
    if (n=="RandomIntegerInRange" || n=="RandomInteger64InRange") {
        const std::int64_t lo=integer(arg(0)), hi=integer(arg(1));
        r=makeInt(hi>lo ? lo+std::int64_t(c.vm.random()%std::uint64_t(hi-lo+1)) : lo);
        return true;
    }
    if (n=="RandomFloatInRange") {
        const double lo=number(arg(0)), hi=number(arg(1));
        r=makeFloat(lo+(hi-lo)*(c.vm.random()/4294967296.0));
        return true;
    }
    if (n=="RandomBool") { r=makeBool(c.vm.random()&1); return true; }
    if (n=="MakeRotator") { r=structure("Rotator",{{"Pitch",number(arg(1))},{"Yaw",number(arg(2))},{"Roll",number(arg(0))}}); return true; }
    // MakeTransform(Location, Rotation, Scale): Transform{Translation, Rotation (quaternion
    // stand-in: the rotator), Scale3D}.
    if (n=="MakeTransform") {
        r=Value{};
        r.kind=Kind::structure;
        r.type="Transform";
        for (auto [name,k]:{std::pair<const char*,std::size_t>{"Translation",0},{"Rotation",1},{"Scale3D",2}}) {
            Value part=arg(k);
            part.name=name;
            r.items.push_back(part);
        }
        return true;
    }
    // MakeTransformFromAxes(Origin, XAxis, YAxis, ZAxis) (GeometryScript): Translation = Origin,
    // Scale3D = the axis lengths, Rotation (rotator stand-in) as FMatrix::Rotator: pitch and yaw from
    // X, roll from Y and Z against the unrolled Y axis.
    if (n=="MakeTransformFromAxes") {
        auto vec=[&](std::size_t k,double out[3]) {
            const char* const xyz[]={"X","Y","Z"};
            for (int i=0;i<3;++i) { const Value* f=arg(k).field(xyz[i]); out[i]=f ? number(*f) : 0; }
        };
        double o3[3], x[3], y[3], z[3];
        vec(0,o3); vec(1,x); vec(2,y); vec(3,z);
        auto len=[](const double* v) { return std::sqrt(v[0]*v[0]+v[1]*v[1]+v[2]*v[2]); };
        const double sx=len(x), sy=len(y), sz=len(z);
        for (int i=0;i<3;++i) { if (sx>0) x[i]/=sx; if (sy>0) y[i]/=sy; if (sz>0) z[i]/=sz; }
        const double deg=180.0/3.14159265358979323846;
        const double pitch=std::atan2(x[2],std::sqrt(x[0]*x[0]+x[1]*x[1])), yaw=std::atan2(x[1],x[0]);
        const double sy0[3]={-std::sin(yaw),std::cos(yaw),0};          // Y axis of (pitch, yaw, 0)
        const double roll=std::atan2(z[0]*sy0[0]+z[1]*sy0[1]+z[2]*sy0[2],y[0]*sy0[0]+y[1]*sy0[1]+y[2]*sy0[2]);
        r=Value{};
        r.kind=Kind::structure;
        r.type="Transform";
        Value t=structure("Vector",{{"X",o3[0]},{"Y",o3[1]},{"Z",o3[2]}}); t.name="Translation"; r.items.push_back(t);
        Value rot=structure("Rotator",{{"Pitch",pitch*deg},{"Yaw",yaw*deg},{"Roll",roll*deg}}); rot.name="Rotation"; r.items.push_back(rot);
        Value s=structure("Vector",{{"X",sx},{"Y",sy},{"Z",sz}}); s.name="Scale3D"; r.items.push_back(s);
        return true;
    }
    // Ease/VEase(A, B, Alpha, EEasingFunc, BlendExp, Steps): UKismetMathLibrary::Ease by FMath::Interp*.
    if (n=="Ease" || n=="VEase" || n=="REase") {
        const bool turn=n=="REase";                   // (A, B, Alpha, bShortestPath, EEasingFunc, BlendExp, Steps)
        const std::size_t func=turn ? 4 : 3;
        static const char* const names[]={"Linear","Step","SinusoidalIn","SinusoidalOut","SinusoidalInOut",
            "EaseIn","EaseOut","EaseInOut","ExpoIn","ExpoOut","ExpoInOut","CircularIn","CircularOut","CircularInOut"};
        int fn=0;
        if (arg(func).kind==Kind::str || arg(func).kind==Kind::name || !arg(func).s.empty()) {
            const std::string& s=arg(func).s;
            const std::string tail=s.substr(s.rfind(':')==std::string::npos ? 0 : s.rfind(':')+1);
            for (int i=0;i<14;++i) if (tail==names[i]) fn=i;
        } else fn=int(number(arg(func)));
        const double t=std::max(0.0,std::min(1.0,number(arg(2)))), e=a.size()>func+1 ? number(arg(func+1)) : 2.0;
        const std::int64_t steps=a.size()>func+2 ? std::int64_t(number(arg(func+2))) : 2;
        const double pi2=1.57079632679489661923;
        auto in=[&](int f,double x) {
            switch (f) {
            case 2: return 1-std::cos(x*pi2);
            case 5: return std::pow(x,e);
            case 8: return x<=0 ? 0.0 : std::pow(2.0,10*(x-1));
            case 11: return 1-std::sqrt(std::max(0.0,1-x*x));
            } return x;
        };
        auto out=[&](int f,double x) {
            switch (f) {
            case 3: return std::sin(x*pi2);
            case 6: return 1-std::pow(1-x,e);
            case 9: return x>=1 ? 1.0 : 1-std::pow(2.0,-10*x);
            case 12: { const double y=x-1; return std::sqrt(std::max(0.0,1-y*y)); }
            } return x;
        };
        double k=t;
        if (fn==1) k=steps<=1 || t<=0 ? 0 : t>=1 ? 1 : std::floor(t*double(steps))/double(steps-1);
        else if (fn==2 || fn==5 || fn==8 || fn==11) k=in(fn,t);
        else if (fn==3 || fn==6 || fn==9 || fn==12) k=out(fn,t);
        else if (fn==4 || fn==7 || fn==10 || fn==13) k=t<0.5 ? in(fn-2,t*2)*0.5 : out(fn-1,t*2-1)*0.5+0.5;
        k=std::min(1.0,k);
        if (n=="Ease") { const double x=number(arg(0)),y=number(arg(1)); r=makeFloat(x+(y-x)*k); return true; }
        if (turn) {
            // The shortest path of each axis: the same as the slerp of the original for one axis.
            const char* const parts[]={"Pitch","Yaw","Roll"};
            double to[3];
            for (int i=0;i<3;++i) {
                const Value *fa=arg(0).field(parts[i]), *fb=arg(1).field(parts[i]);
                const double from=fa ? number(*fa) : 0;
                double way=(fb ? number(*fb) : 0)-from;
                if (truth(arg(3))) way=std::remainder(way,360.0);
                to[i]=from+way*k;
            }
            r=structure("Rotator",{{"Pitch",to[0]},{"Yaw",to[1]},{"Roll",to[2]}});
            return true;
        }
        double va[3], vb[3];
        const char* const xyz[]={"X","Y","Z"};
        for (int i=0;i<3;++i) { const Value* fa=arg(0).field(xyz[i]); va[i]=fa ? number(*fa) : 0; const Value* fb=arg(1).field(xyz[i]); vb[i]=fb ? number(*fb) : 0; }
        r=structure("Vector",{{"X",va[0]+(vb[0]-va[0])*k},{"Y",va[1]+(vb[1]-va[1])*k},{"Z",va[2]+(vb[2]-va[2])*k}});
        return true;
    }
    if (n=="ConvertFVector2dToFVector2f") { r=arg(0); r.name.clear(); return true; }
    // Base implementations reached when a Blueprint has no override: nothing to do.
    if (n=="K2_ActivateAbility" || n=="ReceiveActorBeginCursorOver" || n=="ReceiveActorEndCursorOver") return true;
    if (n=="Vector_IsNearlyZero" || n=="Vector_IsZero") {
        const double tol=n=="Vector_IsZero" ? 0 : number(arg(1));
        bool zero=true;
        for (auto& it:arg(0).items) zero&=std::fabs(number(it))<=tol;
        r=makeBool(zero);
        return true;
    }
    // KismetTextLibrary.Format(InPattern, InArgs): {Name} replaced by the argument of that name
    // (FormatArgumentData: ArgumentName, ArgumentValueType 0 Int, 1 UInt, 2 Float, 3 Double,
    // 4 Text, 5 Gender; ArgumentValue, ArgumentValueInt, ArgumentValueFloat, ArgumentValueDouble).
    if (n=="Format" && a.size()>=2) {
        // Like the history of an FText: the parts stay with the text, so that a new language reaches it.
        Value parts;
        parts.kind=Kind::text;
        parts.type="@format";
        parts.items={arg(0),arg(1)};
        localized(o,parts,c.vm.language,parts.s);
        r=std::move(parts);
        return true;
    }
    // Conversions.
    if (starts(n,"Conv_")) {
        const auto to=n.find("To");
        const std::string target=to==std::string::npos ? std::string() : n.substr(to+2);
        const Value& v=arg(0);
        if (target=="String") r=makeString(string(o,v));
        else if (target=="Text") { r=makeString(string(o,v)); r.kind=v.kind==Kind::text ? Kind::text : Kind::text; if (v.kind==Kind::text) r=v; r.name.clear(); }
        else if (target=="Name") { r=makeString(string(o,v)); r.kind=Kind::name; }
        else if (target=="Bool") r=makeBool(truth(v));
        else if (target=="Double" || target=="Float") r=makeFloat(number(v));
        else if (starts(target,"Int") || target=="Byte") r=makeInt(integer(v));
        // One number fills every axis; a colour of a number is opaque, a vector becomes R, G, B (R083).
        else if (target=="Vector" && v.kind!=Kind::structure) {
            const double x=number(v);
            r=structure("Vector",{{"X",x},{"Y",x},{"Z",x}});
        }
        else if (target=="LinearColor" && v.kind!=Kind::structure) {
            const double x=number(v);
            r=structure("LinearColor",{{"R",x},{"G",x},{"B",x},{"A",1}});
        }
        else if (target=="LinearColor" && v.field("X")) {
            const Value *x=v.field("X"), *y=v.field("Y"), *z=v.field("Z");
            r=structure("LinearColor",{{"R",number(*x)},{"G",y ? number(*y) : 0},{"B",z ? number(*z) : 0},{"A",1}});
        }
        else { r=v; r.name.clear(); }
        return true;
    }
    if (n=="Concat_StrStr") { r=makeString(string(o,arg(0))+string(o,arg(1))); return true; }
    if (n=="Len") { r=makeInt(std::int64_t(arg(0).s.size())); return true; }
    if (n=="IsEmpty" || n=="TextIsEmpty") { r=makeBool(string(o,arg(0)).empty()); return true; }
    if (n=="TextIsTransient" || n=="TextIsCultureInvariant") { r=makeBool(false); return true; }
    // Arrays (KismetArrayLibrary): argument 0 is the array by reference.
    if (starts(n,"Array_")) {
        Value& arr=arg(0);
        auto& items=arr.items;
        if (arr.kind==Kind::unknown) arr.kind=Kind::array;
        const std::int64_t count=std::int64_t(items.size());
        if (n=="Array_Length") r=makeInt(count);
        else if (n=="Array_LastIndex") r=makeInt(count-1);
        else if (n=="Array_IsValidIndex") r=makeBool(integer(arg(1))>=0 && integer(arg(1))<count);
        else if (n=="Array_Get") { const auto i=integer(arg(1)); if (i>=0 && i<count && a.size()>2) assign(*a[2],items[std::size_t(i)]); }
        else if (n=="Array_Set") { const auto i=integer(arg(1)); if (i>=0 && i<count) { assign(items[std::size_t(i)],arg(2)); items[std::size_t(i)].name.clear(); } }
        else if (n=="Array_Add" || n=="Array_AddUnique") {
            bool found=false;
            if (n=="Array_AddUnique") for (auto& e:items) found|=equal(e,arg(1));
            if (!found) { Value e=arg(1); e.name.clear(); items.push_back(e); r=makeInt(count); } else r=makeInt(-1);
        }
        else if (n=="Array_Clear") items.clear();
        else if (n=="Array_Contains") { bool found=false; for (auto& e:items) found|=equal(e,arg(1)); r=makeBool(found); }
        else if (n=="Array_Find") { std::int64_t at=-1; for (std::int64_t k=0;k<count && at<0;++k) if (equal(items[std::size_t(k)],arg(1))) at=k; r=makeInt(at); }
        else if (n=="Array_Remove") { const auto i=integer(arg(1)); if (i>=0 && i<count) items.erase(items.begin()+i); }
        else if (n=="Array_RemoveItem") { const auto before=items.size(); items.erase(std::remove_if(items.begin(),items.end(),[&](const Value& e){ return equal(e,arg(1)); }),items.end()); r=makeBool(before!=items.size()); }
        else if (n=="Array_Resize") { const auto s=integer(arg(1)); if (s>=0) items.resize(std::size_t(s)); }
        else if (n=="Array_IsNotEmpty") r=makeBool(count>0);
        else if (n=="Array_IsEmpty") r=makeBool(count==0);
        // Array_Random(Array, out Item, out Index); Array_Shuffle(Array): the game's generator.
        else if (n=="Array_Random") {
            const std::int64_t i=count ? std::int64_t(c.vm.random()%std::uint64_t(count)) : -1;
            if (a.size()>1 && a[1]) { if (i>=0) assign(*a[1],items[std::size_t(i)]); else assign(*a[1],Value{}); }
            if (a.size()>2 && a[2]) assign(*a[2],makeInt(i));
        }
        else if (n=="Array_Shuffle") {
            for (std::size_t k=items.size();k>1;--k) std::swap(items[k-1],items[c.vm.random()%k]);
        }
        else return false;
        return true;
    }
    // Maps (BlueprintMapLibrary): argument 0 is the map by reference, entries are (key, value).
    if (starts(n,"Map_")) {
        Value& map=arg(0);
        if (map.kind==Kind::unknown) map.kind=Kind::map;
        auto& items=map.items;
        auto at=[&](const Value& key)->Value* {
            for (auto& e:items) if (e.items.size()==2 && equal(e.items[0],key)) return &e.items[1];
            return nullptr;
        };
        if (n=="Map_Find") {
            Value* v=at(arg(1));
            r=makeBool(v!=nullptr);
            if (a.size()>2 && a[2]) assign(*a[2],v ? *v : Value{});
        }
        else if (n=="Map_Contains") r=makeBool(at(arg(1))!=nullptr);
        else if (n=="Map_Length") r=makeInt(std::int64_t(items.size()));
        else if (n=="Map_Add") {
            Value k=arg(1), v=arg(2);
            k.name.clear(); v.name.clear();
            if (Value* old=at(k)) *old=v;
            else { Value e; e.items={k,v}; items.push_back(e); }
        }
        else if (n=="Map_Remove") {
            const auto before=items.size();
            items.erase(std::remove_if(items.begin(),items.end(),[&](const Value& e){ return e.items.size()==2 && equal(e.items[0],arg(1)); }),items.end());
            r=makeBool(before!=items.size());
        }
        else if (n=="Map_Clear") items.clear();
        else if (n=="Map_Keys" || n=="Map_Values") {
            Value out;
            out.kind=Kind::array;
            for (auto& e:items) if (e.items.size()==2) { Value x=e.items[n=="Map_Keys" ? 0 : 1]; x.name.clear(); out.items.push_back(x); }
            if (a.size()>1 && a[1]) assign(*a[1],out);
        }
        else return false;
        return true;
    }
    // Subsystems are persistent objects of their class; their natives are registered by name.
    if (n=="GetGameInstanceSubsystem" || n=="GetWorldSubsystem" || n=="GetLocalPlayerSubsystem" || n=="GetEngineSubsystem" ||
        n=="GetLocalPlayerSubSystemFromPlayerController" || n=="GetLocalPlayerSubSystemFromLocalPlayer") {
        const Value& cls=arg(a.size()>1 ? 1 : 0);        // (WorldContextObject, Class)
        std::string name=cls.object>=0 ? o.all[std::size_t(cls.object)].name : cls.s;
        if (const auto dot=name.find_last_of('.'); dot!=std::string::npos) name=name.substr(dot+1);
        r=makeObject(c.vm.wrap(name.empty() ? std::string("Subsystem") : name));
        return true;
    }
    if (n=="GetCurrentCulture" || n=="GetCurrentLanguage") { r=makeString(c.vm.language); return true; }
    if (n=="IsDemoBuild") { r=makeBool(false); return true; }
    // LowEntry: DevelopmentBuild is false in the shipped game; RegexCount(String, Pattern) counts
    // the matches (ICU in UE, std::regex ECMAScript here; a bad pattern counts 0).
    if (n=="DevelopmentBuild") { r=makeBool(false); return true; }
    // Enhanced Input mapping contexts (IMC_MainGame, IMC_Search): the engine maps its own keys,
    // the contexts change nothing here.
    if (n=="AddMappingContext" || n=="RemoveMappingContext" || n=="ClearAllMappings") return true;
    if (n=="RegexCount") {
        std::int64_t count=0;
        try {
            const std::regex re(arg(1).s);
            const std::string& s=arg(0).s;
            count=std::int64_t(std::distance(std::sregex_iterator(s.begin(),s.end(),re),std::sregex_iterator()));
        } catch (const std::regex_error&) { count=0; }
        r=makeInt(count);
        return true;
    }
    // Latent actions: (WorldContext, Duration, LatentInfo{Linkage, UUID, ExecutionFunction,
    // CallbackTarget}). The callback runs ExecutionFunction(Linkage) when the time has come;
    // a Delay with a pending UUID is ignored, a RetriggerableDelay restarts.
    // LowEntry DelayFrames(WorldContext, Frames, LatentInfo): frames at 60 per second (assumed;
    // it only has to run on a later tick).
    if (n=="Delay" || n=="RetriggerableDelay" || n=="DelayUntilNextTick" || n=="DelayFrames") {
        const Value& info=n=="DelayUntilNextTick" ? arg(1) : arg(2);
        const double duration=n=="DelayUntilNextTick" ? 0.0 : n=="DelayFrames" ? number(arg(1))/60.0 : number(arg(1));
        Machine::Latent l;
        l.at=c.vm.now+duration;
        const Value* link=info.field("Linkage");
        const Value* uuid=info.field("UUID");
        const Value* fn=info.field("ExecutionFunction");
        const Value* target=info.field("CallbackTarget");
        l.linkage=link ? integer(*link) : 0;
        l.uuid=uuid ? integer(*uuid) : 0;
        l.function=fn ? fn->s : std::string();
        l.target=target && target->instance ? target->instance : target && target->object>=0 ? c.vm.wrap(target->object) : c.self;
        for (auto& p:c.vm.latent) if (p.uuid==l.uuid && p.target==l.target) {
            if (n=="RetriggerableDelay") p.at=l.at;
            return true;
        }
        c.vm.latent.push_back(l);
        return true;
    }
    if (n=="ShouldPlayBootFlow") { r=makeBool(true); return true; }
    // BCS_PlayerProgressSubsystem without a save file (saves are not written yet): no data,
    // the challenge mode is locked. Assumed from the names; see DECISIONS 37.
    if (n=="DoesSaveDataExist" || n=="IsChallengeUnlocked" || n=="IsChallengeNew") { r=makeBool(false); return true; }
    // Progress of a new game, kept on the subsystem object (no save file yet).
    if (n=="StartNewGameWithDifficulty" && c.self) {
        Value& d=c.self->values["@Difficulty"];
        d=makeInt(a.empty() || !a[0] ? 0 : integer(*a[0]));
        d.name="@Difficulty";
        return true;
    }
    if (n=="GetDifficulty") {
        auto it=c.self ? c.self->values.find("@Difficulty") : decltype(c.self->values.end()){};
        r=makeInt(c.self && it!=c.self->values.end() ? it->second.i : 0);
        r.kind=Kind::byte;
        return true;
    }
    if (n=="GetCoin") { r=makeInt(0); return true; }
    if (n=="GetCumulativeXPTable") { r=Value{}; r.kind=Kind::array; return true; }
    if (n=="AsyncSaveData" || n=="SetMenuInputLocked") { if (c.vm.trace) c.vm.trace("ignored "+n); return true; }
    if (n=="GetTextRevealIntervalSeconds") { r=makeFloat(0.04); return true; }   // assumed default
    // Text reveal of the dialogue widgets: one more character per interval (assumed setting).
    if (n=="AdvanceTextReveal") {
        const std::int64_t at=a.size()>0 && a[0] ? integer(*a[0]) : 0, total=a.size()>1 && a[1] ? integer(*a[1]) : 0;
        // The count is a reference parameter (the Blueprint passes its variable, no result).
        if (a[0]) assign(*a[0],makeInt(std::min(at+1,total)));
        r=makeInt(std::min(at+1,total));
        return true;
    }
    // Strings count UTF-8 code points, as FString counts characters (no surrogates here).
    if (n=="Left" || n=="Right" || n=="Mid" || n=="LeftChop" || n=="RightChop") {
        const std::string src=string(o,arg(0));
        std::vector<std::size_t> at;                   // byte offset of each code point
        for (std::size_t i=0;i<src.size();++i) if ((static_cast<unsigned char>(src[i])&0xc0)!=0x80) at.push_back(i);
        const std::int64_t len=std::int64_t(at.size());
        auto cut=[&](std::int64_t from,std::int64_t count) {
            from=std::max<std::int64_t>(0,std::min(from,len));
            count=std::max<std::int64_t>(0,std::min(count,len-from));
            const std::size_t b=from<len ? at[std::size_t(from)] : src.size();
            const std::size_t e=from+count<len ? at[std::size_t(from+count)] : src.size();
            return src.substr(b,e-b);
        };
        const std::int64_t k=a.size()>1 && a[1] ? integer(*a[1]) : 0;
        if (n=="Left") r=makeString(cut(0,k));
        else if (n=="Right") r=makeString(cut(len-k,k));
        else if (n=="LeftChop") r=makeString(cut(0,len-k));
        else if (n=="RightChop") r=makeString(cut(k,len-k));
        else r=makeString(cut(k,a.size()>2 && a[2] ? integer(*a[2]) : len));
        return true;
    }
    // KismetStringLibrary.Split(Source, Delimiter, out Left, out Right, SearchCase, SearchDir).
    if (n=="Split" && a.size()>=4) {
        const std::string src=string(o,arg(0)), delim=string(o,arg(1));
        const bool fromEnd=a.size()>5 && a[5] && integer(*a[5])==1;
        const auto at=delim.empty() ? std::string::npos : fromEnd ? src.rfind(delim) : src.find(delim);
        if (a[2]) assign(*a[2],makeString(at==std::string::npos ? std::string() : src.substr(0,at)));
        if (a[3]) assign(*a[3],makeString(at==std::string::npos ? std::string() : src.substr(at+delim.size())));
        r=makeBool(at!=std::string::npos);
        return true;
    }
    // KismetStringLibrary.Contains(SearchIn, Substring, bUseCase, bSearchFromEnd), Replace(Source, From, To, SearchCase).
    if (n=="Contains" && a.size()>=2 && arg(0).kind==Kind::str) {
        std::string src=string(o,arg(0)), part=string(o,arg(1));
        if (a.size()<3 || !truth(arg(2))) for (std::string* s:{&src,&part}) for (char& ch:*s) if (ch>='A' && ch<='Z') ch=char(ch+32);
        r=makeBool(src.find(part)!=std::string::npos);
        return true;
    }
    if (n=="Replace" && a.size()>=3 && arg(0).kind==Kind::str) {
        std::string src=string(o,arg(0));
        const std::string from=string(o,arg(1)), to=string(o,arg(2));
        for (std::size_t at=0;!from.empty() && (at=src.find(from,at))!=std::string::npos;at+=to.size()) src.replace(at,from.size(),to);
        r=makeString(src);
        return true;
    }
    // Trim / TrimTrailing (whitespace) and ParseIntoArray(Source, Delimiter, CullEmpty) -> array.
    if (n=="Trim" || n=="TrimTrailing") {
        std::string s=string(o,arg(0));
        auto space=[](char ch) { return ch==' ' || ch=='\t' || ch=='\r' || ch=='\n'; };
        while (!s.empty() && space(s.back())) s.pop_back();
        if (n=="Trim") { std::size_t k=0; while (k<s.size() && space(s[k])) ++k; s.erase(0,k); }
        r=makeString(s);
        return true;
    }
    if (n=="ParseIntoArray") {
        const std::string src=string(o,arg(0)), delim=string(o,arg(1));
        const bool cull=truth(arg(2));
        r=Value{};
        r.kind=Kind::array;
        std::size_t from=0;
        while (true) {
            const auto at=delim.empty() ? std::string::npos : src.find(delim,from);
            const std::string part=src.substr(from,at==std::string::npos ? std::string::npos : at-from);
            if (!cull || !part.empty()) r.items.push_back(makeString(part));
            if (at==std::string::npos) break;
            from=at+delim.size();
        }
        return true;
    }
    // ---- Audio (R038/R039): exact sound natives from x64 1.0.1.3088 ----
    // BCS_AudioLibrary.PlaySE(WorldContext, Sound, Volume) -> PlayManagedSE(Sound,
    //   Sound->FName, WorldContext, Volume, FadeIn=0, bPersist=false), x64 0x144D4C880/0x144D4EBB0.
    // BCS_AudioSubsystem.SetBGM(Layer, Sound, Params, Requester) 0x144D4FA90;
    // ClearBGM(Layer, FadeOutTime, Requester) 0x144D4D400; GetLayerBGM/GetCurrentBGM/
    // IsBGMPlaying; StopAllBGM(FadeOutTime); SetBGMPaused(bPaused).
    // AudioComponent.SetIntParameter/GetIntParameter/SetFloatParameter/FadeOut/Stop replay the
    // SoundCue selection with the component's parameters (BP_Player_Search, x64 0x144D698B0).
    auto audioTrace=[&](const std::string& s) { if (c.vm.trace) c.vm.trace(s); };
    auto audioFloats=[&]() {
        std::vector<double> out;
        for (std::size_t i=0;i<a.size();++i) if (a[i] && isFloat(*a[i])) out.push_back(number(*a[i]));
        return out;
    };
    auto audioText=[&](const Value& v) -> std::string {
        if (v.kind==Kind::name || v.kind==Kind::str || v.kind==Kind::text)
            return v.s=="None" ? std::string() : v.s;
        return {};
    };
    auto audioParam=[&](const Value& v, const char* field, double other) {
        if (v.kind==Kind::structure) if (const Value* f=v.field(field)) return number(*f);
        return other;
    };
    auto audioParamBool=[&](const Value& v, const char* field, bool other) {
        if (v.kind==Kind::structure) if (const Value* f=v.field(field)) return truth(*f);
        return other;
    };
    auto audioSoundValue=[&](const std::string& key) {
        Value v;
        if (key.empty()) return v;
        const auto slash=key.rfind('/');
        const std::string leaf=slash==std::string::npos ? key : key.substr(slash+1);
        v.kind=Kind::softObject;
        v.s="/Game/"+key+"."+leaf;
        return v;
    };
    auto audioComponentParams=[&](Instance* comp) {
        pv::audio::CueParams params;
        if (!comp) return params;
        for (const auto& [k,v]:comp->values) {
            if (k.rfind("@i:",0)==0) params.ints[k.substr(3)]=int(integer(v));
            else if (k.rfind("@f:",0)==0) params.floats[k.substr(3)]=float(number(v));
            else if (k.rfind("@b:",0)==0) params.bools[k.substr(3)]=truth(v);
        }
        return params;
    };
    auto audioStopManaged=[&](const std::string& name, const std::string& owner, double fade) {
        pv::audio::mixer().stopManaged(name,owner,fade);
    };
    auto audioPlayComponent=[&](Instance* comp) -> bool {
        if (!comp) return false;
        auto soundIt=comp->values.find("@sound");
        if (soundIt==comp->values.end()) return false;
        const pv::audio::CueParams params=audioComponentParams(comp);
        std::string path, why;
        float cueVol=1.0f; bool cueLoop=false;
        if (!pv::audio::soundResolve(c.vm,soundIt->second,path,why,&params,&cueVol,&cueLoop)) {
            if (pv::audio::mixer().available() && why!="none")
                audioTrace("audio missing "+(why.empty() ? std::string("cue") : why));
            return false;
        }
        if (!pv::audio::mixer().entry(path)) {
            if (pv::audio::mixer().available()) audioTrace("audio missing "+path);
            return false;
        }
        const double baseVol=comp->values.count("@volume") ? number(comp->values["@volume"]) : 1.0;
        const bool baseLoop=comp->values.count("@loop") && truth(comp->values["@loop"]);
        const double fade=comp->values.count("@fade") ? number(comp->values["@fade"]) : 0.0;
        const std::string name=comp->values.count("@name") ? comp->values["@name"].s : std::string();
        const std::string owner=comp->values.count("@owner") ? comp->values["@owner"].s : std::string();
        comp->values["@path"]=makeString(path);
        audioTrace("audio play "+path);
        pv::audio::mixer().playAsset(path,pv::audio::categoryOfKey(path),float(baseVol*cueVol),
                                     baseLoop||cueLoop,fade,name,owner);
        return true;
    };
    static std::atomic<unsigned long long> audioComponentSerial{0};
    auto audioMakeComponent=[&](const Value& sound, double volume, bool loop, double fadeIn,
                                const std::string& name, const std::string& owner,
                                bool persist) -> Instance* {
        const std::string key="AudioComponent#"+std::to_string(++audioComponentSerial);
        Instance* comp=c.vm.wrap(key);
        if (!comp) return nullptr;
        comp->cls="AudioComponent";
        comp->classObject=-1;
        comp->values["@sound"]=sound;
        comp->values["@volume"]=makeFloat(volume);
        comp->values["@loop"]=makeBool(loop);
        comp->values["@fade"]=makeFloat(fadeIn);
        comp->values["@name"]=makeString(name);
        comp->values["@owner"]=makeString(owner);
        comp->values["@persist"]=makeBool(persist);
        return comp;
    };
    auto audioStartManaged=[&](const Value& sound, const Value& nameValue, const Value& ownerValue,
                               double volume, double fadeIn, bool persist) -> Instance* {
        std::string name=audioText(nameValue);
        std::string owner=ownerValue.object>=0 || ownerValue.instance || !ownerValue.s.empty()
            ? pv::audio::valueOwnerKey(ownerValue) : std::string();
        if (ownerValue.kind==Kind::object && ownerValue.object<0 && ownerValue.s.empty()) owner.clear();
        Instance* comp=audioMakeComponent(sound,volume,false,fadeIn,name,owner,persist);
        if (!comp) return nullptr;
        if (!audioPlayComponent(comp)) return nullptr;
        return comp;
    };
    if (n=="PlaySE") {
        // BCS_AudioLibrary.PlaySE(WorldContextObject, Sound, Volume)
        const Value& world=arg(0);
        const Value& sound=arg(1);
        const double vol=a.size()>2 ? number(arg(2)) : 1.0;
        const std::string owner=world.object>=0 || world.instance || !world.s.empty()
            ? pv::audio::valueOwnerKey(world) : std::string();
        std::string name;
        if (sound.object>=0 && std::size_t(sound.object)<o.all.size()) name=o.all[std::size_t(sound.object)].name;
        else if (!sound.s.empty()) {
            const auto dot=sound.s.find_last_of("./.");
            name=sound.s.substr(dot==std::string::npos ? 0 : dot+1);
        }
        Instance* comp=audioMakeComponent(sound,vol,false,0.0,name,owner,false);
        if (comp && audioPlayComponent(comp)) r=makeObject(comp);
        else r=Value{};
        return true;
    }
    if (n=="PlayManagedSE") {
        // BCS_AudioSubsystem.PlayManagedSE(Sound, Name, Owner, Volume, FadeInTime,
        // bPersistAcrossLevels) -> AudioComponent (0x144D4EBB0). The last flag is NOT loop.
        const Value& sound=arg(0);
        const Value& nameV=arg(1);
        const Value& ownerV=arg(2);
        const double vol=a.size()>3 ? number(arg(3)) : 1.0;
        const double fadeIn=a.size()>4 ? number(arg(4)) : 0.0;
        const bool persist=a.size()>5 && truth(arg(5));
        Instance* comp=audioStartManaged(sound,nameV,ownerV,vol,fadeIn,persist);
        r=comp ? makeObject(comp) : Value{};
        return true;
    }
    if (n=="StopManagedSEOfOwner") {
        // StopManagedSEOfOwner(Owner, FadeOutTime) 0x144D504A0.
        const Value& own=arg(0);
        const double fade=a.size()>1 ? number(arg(1)) : 0.0;
        const std::string owner=own.object>=0 || own.instance || !own.s.empty()
            ? pv::audio::valueOwnerKey(own) : std::string();
        if (!owner.empty()) {
            pv::audio::mixer().stopOwner(owner,fade);
            audioTrace("audio stop owner");
        }
        return true;
    }
    if (n=="SetBGM") {
        // BCS_AudioSubsystem.SetBGM(Layer: Byte, Sound: Object, Params: BCS_BGMPlayParams,
        // Requester: Object) 0x144D4FA90. Params: FadeInTime, FadeOutTime, bKeepPlaybackPosition,
        // VolumeMultiplier.
        int layer=a.size()>0 ? int(integer(arg(0))) : 0;
        if (layer<0 || layer>1) layer=0;
        const Value& sound=arg(1);
        const Value& params=a.size()>2 ? arg(2) : Value{};
        const Value& requesterV=a.size()>3 ? arg(3) : Value{};
        std::string requester=requesterV.object>=0 || requesterV.instance || !requesterV.s.empty()
            ? pv::audio::valueOwnerKey(requesterV) : std::string();
        const double fadeIn=audioParam(params,"FadeInTime",0.0);
        const double fadeOut=audioParam(params,"FadeOutTime",0.0);
        const bool keep=audioParamBool(params,"bKeepPlaybackPosition",false);
        const double vol=audioParam(params,"VolumeMultiplier",1.0);
        std::string path, why;
        float cueVol=1.0f; bool cueLoop=false;
        if (!pv::audio::soundResolve(c.vm,sound,path,why,nullptr,&cueVol,&cueLoop)) {
            if (why=="none") {
                pv::audio::mixer().clearBgm(layer,params.kind==Kind::structure ? fadeOut : -1.0,requester);
                audioTrace("audio bgm layer "+std::to_string(layer)+" clear");
                audioTrace("audio stop BGM");
            } else if (pv::audio::mixer().available()) {
                audioTrace("audio missing "+(why.empty() ? std::string("cue") : why));
            }
            return true;
        }
        if (!pv::audio::mixer().entry(path)) {
            if (pv::audio::mixer().available()) audioTrace("audio missing "+path);
            return true;
        }
        audioTrace("audio play "+path);
        pv::audio::mixer().setBgm(layer,path,float(fadeIn),float(fadeOut),keep,float(vol*cueVol),requester);
        audioTrace("audio bgm layer "+std::to_string(layer)+" set "+path);
        return true;
    }
    if (n=="ClearBGM") {
        // ClearBGM(Layer, FadeOutTime, Requester) 0x144D4D400.
        const int layer=a.size()>0 ? int(integer(arg(0))) : 0;
        const double fade=a.size()>1 ? number(arg(1)) : -1.0;
        const Value& req=a.size()>2 ? arg(2) : Value{};
        const std::string requester=req.object>=0 || req.instance || !req.s.empty()
            ? pv::audio::valueOwnerKey(req) : std::string();
        pv::audio::mixer().clearBgm(layer,fade,requester);
        audioTrace("audio bgm layer "+std::to_string(layer)+" clear");
        audioTrace("audio stop BGM");
        return true;
    }
    if (n=="GetLayerBGM") {
        const int layer=a.size()>0 ? int(integer(arg(0))) : 0;
        r=audioSoundValue(pv::audio::mixer().layerBgm(layer));
        return true;
    }
    if (n=="GetCurrentBGM") { r=audioSoundValue(pv::audio::mixer().currentBgm()); return true; }
    if (n=="IsBGMPlaying") { r=makeBool(pv::audio::mixer().isBgmPlaying()); return true; }
    if (n=="StopAllBGM") {
        const double fade=a.size()>0 ? number(arg(0)) : 0.0;
        pv::audio::mixer().stopAllBgm(fade);
        audioTrace("audio bgm layer 0 clear");
        audioTrace("audio bgm layer 1 clear");
        audioTrace("audio stop BGM");
        return true;
    }
    if (n=="SetBGMPaused") {
        pv::audio::mixer().setBgmPaused(truth(arg(0)));
        return true;
    }
    if (n=="SetBGMVolume") {
        const double vol=a.size()>0 ? number(arg(0)) : 1.0;
        const double dur=a.size()>1 ? number(arg(1)) : 0.0;
        pv::audio::mixer().setBgmVolume(float(vol),dur);
        return true;
    }
    if (n=="RefreshBGM" || n=="HandleGameLevelChanged") {
        // BCS_AudioDirector_MainGame.RefreshBGM 0x144D4C420 / HandleGameLevelChanged 0x144D4C330.
        const Value* params=nullptr;
        if (c.self) {
            const Value* p=c.vm.get(c.self,"BattleBGMParams");
            if (p && p->kind==Kind::structure) params=p;
        }
        r=makeBool(pv::audio::refreshBattleBgm(c.vm,params));
        return true;
    }
    if (n=="GetChallengeBGMGameLevel") {
        r=makeInt(pv::audio::challengeBgmLevel(c.vm));
        return true;
    }
    if (n=="SetChallengeBGMGameLevel") {
        const int level=a.size()>0 ? int(integer(arg(0))) : 0;
        r=makeBool(pv::audio::setChallengeBgmLevel(c.vm,level));
        return true;
    }
    auto audioGus=[&]() -> Instance* {
        Instance* gus=c.vm.wrap(std::string("BCS_GameUserSettings"));
        if (gus && !gus->values.count("@soundVolInit")) {
            gus->values["@soundVolInit"]=makeBool(true);
            gus->values["SoundVolumeMaster"]=makeInt(100);
            gus->values["SoundVolumeBGM"]=makeInt(100);
            gus->values["SoundVolumeSE"]=makeInt(100);
            gus->values["SoundVolumeVoice"]=makeInt(100);
        }
        return gus;
    };
    auto audioGusVol=[&](const char* field) -> int {
        Instance* gus=audioGus();
        if (!gus) return 100;
        auto it=gus->values.find(field);
        return it!=gus->values.end() && it->second.kind!=Kind::unknown ? int(integer(it->second)) : 100;
    };
    auto audioApplyVolumes=[&](int m, int b, int se, int vo) {
        pv::audio::mixer().setUserVolumes(m,b,se,vo);
        if (Instance* sub=c.vm.wrap(std::string("BCS_UserSettingsSubsystem"))) {
            sub->values["@volMaster"]=makeInt(m); sub->values["@volBGM"]=makeInt(b);
            sub->values["@volSE"]=makeInt(se); sub->values["@volVoice"]=makeInt(vo);
        }
        audioTrace("audio volumes master "+std::to_string(m)+" bgm "+std::to_string(b)+
                   " se "+std::to_string(se)+" voice "+std::to_string(vo));
    };
    auto audioApplySavedVolumes=[&]() {
        audioApplyVolumes(audioGusVol("SoundVolumeMaster"),audioGusVol("SoundVolumeBGM"),
                          audioGusVol("SoundVolumeSE"),audioGusVol("SoundVolumeVoice"));
    };
    if (n=="GetBacchusUserSettings" || n=="GetGameUserSettings") {
        r=makeObject(audioGus());
        return true;
    }
    if (n=="GetSavedSoundVolumes") {
        // BCS_UserSettingsSubsystem.GetSavedSoundVolumes -> BCS_SoundVolumes 0x144DBF2E0.
        Value v;
        v.kind=Kind::structure;
        v.type="BCS_SoundVolumes";
        auto add=[&](const char* name, int val) { Value f=makeInt(val); f.name=name; v.items.push_back(f); };
        add("Master",audioGusVol("SoundVolumeMaster"));
        add("BGM",audioGusVol("SoundVolumeBGM"));
        add("SE",audioGusVol("SoundVolumeSE"));
        add("Voice",audioGusVol("SoundVolumeVoice"));
        r=v;
        return true;
    }
    if (n=="ApplySavedSoundVolumes") {
        // ApplySavedSoundVolumes 0x144DBD5B0: GameUserSettings fields -> ApplySoundVolumes.
        audioApplySavedVolumes();
        return true;
    }
    if (n=="ApplySoundVolumes") {
        // BCS_UserSettingsSubsystem.ApplySoundVolumes(Volumes: BCS_SoundVolumes) 0x144DBD610.
        const Value& v=arg(0);
        auto volOf=[&](const char* field) -> int {
            if (const Value* f=v.field(field)) return int(number(*f));
            return 100;
        };
        if (v.kind==Kind::structure)
            audioApplyVolumes(volOf("Master"),volOf("BGM"),volOf("SE"),volOf("Voice"));
        else
            audioApplyVolumes(100,100,100,100);
        return true;
    }
    if (n=="ApplySettings" && (!c.self || c.self->cls.find("GameUserSettings")!=std::string::npos)) {
        // UGameUserSettings::ApplySettings(bool): apply saved sound volumes (SMix_UserSettings).
        audioApplySavedVolumes();
        return true;
    }
    if (n=="SaveSettings" && (!c.self || c.self->cls.find("GameUserSettings")!=std::string::npos)) return true;
    if (n=="SetIntParameter" && c.self && c.self->cls=="AudioComponent") {
        // AudioComponent.SetIntParameter(InName: Name, InInt: Int): update the cue parameter and
        // restart the managed voice with the new SoundNodeSwitch branch.
        const std::string name=audioText(arg(0));
        const int value=int(integer(arg(1)));
        c.self->values["@i:"+name]=makeInt(value);
        if (!name.empty() && c.self->values.count("@path")) {
            const std::string nm=c.self->values.count("@name") ? c.self->values["@name"].s : std::string();
            const std::string ow=c.self->values.count("@owner") ? c.self->values["@owner"].s : std::string();
            audioStopManaged(nm,ow,0.0);
            audioPlayComponent(c.self);
        }
        return true;
    }
    if (n=="GetIntParameter" && c.self && c.self->cls=="AudioComponent") {
        const std::string name=audioText(arg(0));
        auto it=c.self->values.find("@i:"+name);
        r=makeInt(it!=c.self->values.end() ? integer(it->second) : 0);
        return true;
    }
    if (n=="SetFloatParameter" && c.self && c.self->cls=="AudioComponent") {
        const std::string name=audioText(arg(0));
        const double value=a.size()>1 ? number(arg(1)) : 0.0;
        c.self->values["@f:"+name]=makeFloat(value);
        return true;
    }
    if (n=="GetFloatParameter" && c.self && c.self->cls=="AudioComponent") {
        const std::string name=audioText(arg(0));
        auto it=c.self->values.find("@f:"+name);
        r=makeFloat(it!=c.self->values.end() ? number(it->second) : 0.0);
        return true;
    }
    if (n=="SetBoolParameter" && c.self && c.self->cls=="AudioComponent") {
        const std::string name=audioText(arg(0));
        c.self->values["@b:"+name]=makeBool(a.size()>1 && truth(arg(1)));
        return true;
    }
    if (n=="FadeOut" && c.self && c.self->cls=="AudioComponent") {
        const double fade=a.size()>0 ? number(arg(0)) : 0.0;
        const std::string nm=c.self->values.count("@name") ? c.self->values["@name"].s : std::string();
        const std::string ow=c.self->values.count("@owner") ? c.self->values["@owner"].s : std::string();
        audioStopManaged(nm,ow,fade);
        return true;
    }
    if (n=="Stop" && c.self && c.self->cls=="AudioComponent") {
        const std::string nm=c.self->values.count("@name") ? c.self->values["@name"].s : std::string();
        const std::string ow=c.self->values.count("@owner") ? c.self->values["@owner"].s : std::string();
        audioStopManaged(nm,ow,0.0);
        r=makeBool(true);
        return true;
    }
    if (n=="SetVolumeMultiplier" && c.self && c.self->cls=="AudioComponent") {
        const double vol=a.size()>0 ? number(arg(0)) : 1.0;
        c.self->values["@volume"]=makeFloat(vol);
        return true;
    }
    // Legacy aliases of BCS_ChobiCommand_* not present in the data: keep working.
    if (n=="PlayBGM" || n=="StopBGM") {
        if (n=="StopBGM") {
            const auto fl=audioFloats();
            pv::audio::mixer().clearBgm(1,fl.empty() ? 0.2 : fl[0],{});
            audioTrace("audio bgm layer 1 clear");
            audioTrace("audio stop BGM");
            return true;
        }
        const auto fl=audioFloats();
        std::string path, why;
        for (std::size_t i=0;i<a.size();++i) {
            if (!a[i]) continue;
            std::string p,w;
            if (pv::audio::soundPath(c.vm,*a[i],p,w)) { path=p; break; }
            if (why.empty() && !w.empty()) why=w;
        }
        if (path.empty()) {
            if (pv::audio::mixer().available())
                audioTrace("audio missing "+(why.empty() ? std::string("none") : why));
            return true;
        }
        if (!pv::audio::mixer().entry(path)) {
            if (pv::audio::mixer().available()) audioTrace("audio missing "+path);
            return true;
        }
        audioTrace("audio play "+path);
        pv::audio::mixer().setBgm(1,path,float(fl.empty()?0.0:fl[0]),float(fl.size()>=2?fl[1]:0.2),false,1.0f,{});
        audioTrace("audio bgm layer 1 set "+path);
        return true;
    }
    // Possession: Controller.Possess(Pawn) links both ways; Pawn.GetController, Controller.GetPawn and
    // GetPlayerPawn follow the link (the player controller's pawn once possessed).
    if (n=="Possess") {
        if (c.self) if (Instance* pawn=c.vm.instance(arg(0))) {
            Value p=makeObject(pawn); p.name="Pawn"; c.self->values["Pawn"]=p;
            Value k=makeObject(c.self); k.name="Controller"; pawn->values["Controller"]=k;
        }
        return true;
    }
    if (n=="GetController" || n=="K2_GetPawn" || n=="GetPawn") {
        const char* key=n=="GetController" ? "Controller" : "Pawn";
        auto it=c.self ? c.self->values.find(key) : decltype(c.self->values.end()){};
        if (c.self && it!=c.self->values.end()) { r=it->second; r.name.clear(); }
        else r=Value{};
        return true;
    }
    if (n=="GetPlayerPawn" || n=="GetPlayerCharacter") {
        Instance* pc=c.vm.wrap(std::string("PlayerController"));
        auto it=pc->values.find("Pawn");
        if (it!=pc->values.end() && c.vm.instance(it->second)) { r=it->second; r.name.clear(); return true; }
    }
    if (n=="GetPlayerController" || n=="GetPlayerPawn" || n=="GetPlayerCharacter" || n=="GetGameInstance" || n=="GetGameMode") {
        r=makeObject(c.vm.wrap(std::string(n.substr(3))));
        return true;
    }
    if (n=="SetActorTickEnabled") { if (c.self) c.self->values["bActorTickEnabled"]=makeBool(truth(arg(0))); return true; }
    if (n=="IsActorTickEnabled") { r=makeBool(!c.self || !c.self->values.count("bActorTickEnabled") || truth(c.self->values["bActorTickEnabled"])); return true; }
    // Async actions of the game: the action object is returned, Activate completes it at once
    // by calling every delegate bound on it (language selection: the language is set already).
    if (n=="ShowFirstLanguageSelectIfNeeded") { r=makeObject(c.vm.wrap(std::string("BCS_AsyncAction_FirstLanguageSelect#")+std::to_string(c.vm.calls))); return true; }
    if (n=="Activate" && c.self) {
        std::vector<Value> delegates;
        for (auto& [k,v]:c.self->values) if (v.kind==Kind::inlineMulticast) delegates.push_back(v);
        for (auto& d:delegates) c.vm.broadcast(d);
        return true;
    }
    // Out parameter Edition (byte enum of the Bacchus module, values unknown): 0 is kept.
    if (n=="BranchByGameEdition") { if (!a.empty() && a[0]) { a[0]->kind=Kind::byte; a[0]->i=0; } return true; }
    if (n=="PrintString" || n=="PrintText") { if (c.vm.trace) c.vm.trace("print "+string(o,arg(1))); return true; }
    if (n=="GetDisplayName" || n=="GetObjectName") { r=makeString(string(o,arg(0))); return true; }
    return false;
}
}

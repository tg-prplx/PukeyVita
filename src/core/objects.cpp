#include "core/objects.hpp"
#include <algorithm>
#include <climits>
#include <cstring>

namespace pv::io {
namespace {
U le(const Byte* p) { return p[0]|(U(p[1])<<8)|(U(p[2])<<16)|(U(p[3])<<24); }
std::uint64_t wide(const Byte* p) { return le(p)|(std::uint64_t(le(p+4))<<32); }
// No static objects with constructors: the ARM test calls the loader without C++ start-up.
constexpr const char* none="-";
U number(const std::string& s) {
    U v=0;
    for (char c:s) if (c>='0' && c<='9' && v<100000000) v=v*10+U(c-'0');
    return v;
}

bool endsWith(const std::string& s,const char* tail) {
    const std::size_t n=std::strlen(tail);
    return s.size()>=n && !s.compare(s.size()-n,n,tail);
}
std::string leafOf(const std::string& s) {
    if (s.empty()) return none;
    std::string r=s.substr(s.rfind('.')==std::string::npos ? 0 : s.rfind('.')+1);
    return r.substr(r.rfind('/')==std::string::npos ? 0 : r.rfind('/')+1);
}
void utf8(std::string& out,U c);
// Decimal text of a float with up to 6 fractional digits. No printf: the float formatting
// of newlib made vita-elf-create (VitaSDK) crash on the probe ELF in R020.
std::string decimal(double v) {
    if (v!=v) return "nan";
    std::string out;
    if (v<0) { out+='-'; v=-v; }
    if (v>=1e15) return out+std::to_string(static_cast<long long>(v));
    long long whole=static_cast<long long>(v);
    long long frac=static_cast<long long>((v-double(whole))*1e6+0.5);
    if (frac>=1000000) { ++whole; frac-=1000000; }
    out+=std::to_string(whole);
    if (frac) {
        std::string digits=std::to_string(frac);
        digits.insert(0,6-digits.size(),'0');
        while (digits.back()=='0') digits.pop_back();
        out+="."+digits;
    }
    return out=="-0" ? "0" : out;
}
// Name batch: u32 count, u32 text bytes, u64 hashes, big-endian u16 headers, text.
// With numbers, a u32 follows for each name: the number at its end plus one, 0 for none (the
// list of imported packages has them, "bgm150_2" is kept there as "bgm150" and 3).
bool batch(const Byte* b,U n,U pos,std::vector<std::string>& out,bool numbers=false) {
    out.clear();
    if (pos>n || n-pos<16) return false;
    const U count=le(b+pos),size=le(b+pos+4);
    if (count>(n-pos-16)/10) return false;
    const U heads=pos+16+8*count;
    U text=heads+2*count;
    if (size>n-text) return false;
    const U end=text+size;
    out.reserve(count);
    for (U i=0;i<count;++i) {
        const U code=(U(b[heads+2*i])<<8)|b[heads+2*i+1];
        const U chars=code&0x7fff, bytes=code&0x8000 ? 2*chars : chars;
        if (bytes>end-text) return false;
        std::string s;
        if (code&0x8000) for (U j=0;j<chars;++j) {
            utf8(s,b[text+2*j]|(U(b[text+2*j+1])<<8));
        } else s.assign(reinterpret_cast<const char*>(b+text),chars);
        out.push_back(std::move(s));
        text+=bytes;
    }
    if (numbers && (n-end)/4>=count)
        for (U i=0;i<count;++i) if (const U number=le(b+end+4*i)) out[i]+="_"+std::to_string(number-1);
    return true;
}
struct Export { std::uint64_t offset,size,cls,hash,outer,tmpl; U name,flags,number=0; };
// Zen package: summary, name map, imported public export hashes, import map, export map.
struct Package {
    const Byte* d=nullptr;
    U n=0,header=0;
    std::string self;
    std::vector<std::string> names,imported;
    std::vector<std::uint64_t> imports,hashes;
    std::vector<Export> exports;
    bool open(const Byte* data,U size) {
        d=data; n=size;
        if (!d || n<64) return false;
        header=le(d+4);
        const U hashAt=le(d+24),importAt=le(d+28),exportAt=le(d+32),bundles=le(d+36),listed=le(d+48);
        if (header>n || importAt<60 || importAt>exportAt || exportAt>bundles || bundles>header ||
            (exportAt-importAt)%8 || (bundles-exportAt)%72 || hashAt>importAt || (importAt-hashAt)%8 ||
            !batch(d,importAt,60,names)) return false;
        self=name(le(d+8));
        if (const U number=le(d+12)) self+="_"+std::to_string(number-1);
        for (U p=hashAt;p<importAt;p+=8) hashes.push_back(wide(d+p));
        for (U p=importAt;p<exportAt;p+=8) imports.push_back(wide(d+p));
        for (U p=exportAt;p<bundles;p+=72)
            exports.push_back({wide(d+p),wide(d+p+8),wide(d+p+32),wide(d+p+56),wide(d+p+24),wide(d+p+48),
                               le(d+p+16),le(d+p+64),le(d+p+20)});
        if (!(bundles<=listed && listed<header) || !batch(d,header,listed,imported,true)) imported.clear();
        return true;
    }
    std::string name(U i) const {
        i&=0x3fffffff;
        return i<names.size() ? names[i] : std::string(none);
    }
    // Export object name with its FName number (SizeBox_0 is SizeBox, number 1).
    std::string name(const Export& e) const {
        std::string out=name(e.name);
        if (e.number) out+="_"+std::to_string(e.number-1);
        return out;
    }
    bool body(const Export& e,const Byte*& p,U& size) const {
        if (e.offset>n-header || e.size>n-header-e.offset) return false;
        p=d+header+U(e.offset);
        size=U(e.size);
        return true;
    }
};
// Structs with a native binary serializer in cooked data: bytes (-1: special case below),
// field names and element type (d double, f float, i int32, b byte, q int64, h raw hex).
struct BinaryStruct { const char* name; int size; const char* fields; char elem; };
constexpr BinaryStruct binary[]={
    {"Vector",24,"X Y Z",'d'},{"Vector2D",16,"X Y",'d'},{"Vector4",32,"X Y Z W",'d'},
    {"Rotator",24,"Pitch Yaw Roll",'d'},{"Quat",32,"X Y Z W",'d'},{"Color",4,"B G R A",'b'},
    {"LinearColor",16,"R G B A",'f'},{"Guid",16,"",'h'},{"IntPoint",8,"X Y",'i'},
    {"IntVector",12,"X Y Z",'i'},{"Plane",32,"X Y Z W",'d'},{"Matrix",128,"",'h'},
    {"DateTime",8,"",'q'},{"Timespan",8,"",'q'},{"FrameNumber",4,"",'i'},
    {"Vector3f",12,"X Y Z",'f'},{"Vector2f",8,"X Y",'f'},{"Vector4f",16,"X Y Z W",'f'},
    {"Box",49,"",'h'},{"Box2D",33,"",'h'},{"IntVector2",8,"X Y",'i'},
    {"RichCurveKey",27,"",0},
    {"SoftObjectPath",-1,"",0},{"SoftClassPath",-1,"",0},{"GameplayTagContainer",-1,"",0},
    {"PerPlatformFloat",-1,"",0},{"PerPlatformInt",-1,"",0},{"PerPlatformBool",-1,"",0}};
const BinaryStruct* binaryOf(const std::string& s) {
    for (auto& b:binary) if (s==b.name) return &b;
    return nullptr;
}
std::string hex(const Byte* p,U n) {
    static constexpr char digits[]="0123456789abcdef";
    std::string out;
    for (U i=0;i<n;++i) { out+=digits[p[i]>>4]; out+=digits[p[i]&15]; }
    return out;
}
double real(const Byte* p,bool isDouble) {
    if (isDouble) { double d; std::memcpy(&d,p,8); return d; }
    float f; std::memcpy(&f,p,4); return f;
}
void utf8(std::string& out,U c) {
    if (c<0x80) out+=char(c);
    else if (c<0x800) { out+=char(0xc0|c>>6); out+=char(0x80|(c&63)); }
    else if (c<0x10000) { out+=char(0xe0|c>>12); out+=char(0x80|(c>>6&63)); out+=char(0x80|(c&63)); }
    else { out+=char(0xf0|c>>18); out+=char(0x80|(c>>12&63)); out+=char(0x80|(c>>6&63)); out+=char(0x80|(c&63)); }
}
struct Head { const char* name; Kind kind; };
constexpr Head heads[]={
    {"Int8",Kind::int8},{"Byte",Kind::byte},{"Bool",Kind::boolean},{"Int16",Kind::int16},
    {"UInt16",Kind::uint16},{"Int",Kind::int32},{"UInt32",Kind::uint32},{"Float",Kind::float32},
    {"Int64",Kind::int64},{"UInt64",Kind::uint64},{"Double",Kind::float64},
    {"LargeWorldCoordinatesReal",Kind::float64},{"Object",Kind::object},{"Class",Kind::object},
    {"WeakObject",Kind::object},{"Interface",Kind::object},{"Name",Kind::name},
    {"LazyObject",Kind::lazy},{"Str",Kind::str},{"Text",Kind::text},{"SoftObject",Kind::softObject},
    {"SoftClass",Kind::softClass},{"Array",Kind::array},{"Set",Kind::set},{"Map",Kind::map},
    {"Optional",Kind::optional},{"Struct",Kind::structure},{"Enum",Kind::enumeration},
    {"Delegate",Kind::delegate},{"InlineMulticastDelegate",Kind::inlineMulticast},
    {"SparseMulticastDelegate",Kind::sparseMulticast},{"FieldPath",Kind::fieldPath},
    {"UnsizedInt",Kind::unknown},{"UnsizedUInt",Kind::unknown}};
bool known(const std::string& s,Kind& k) {
    for (auto& h:heads) if (s==h.name) { k=h.kind; return true; }
    return false;
}
U fixedSize(Kind k) {
    switch (k) {
    case Kind::int8: case Kind::byte: case Kind::boolean: return 1;
    case Kind::int16: case Kind::uint16: return 2;
    case Kind::int32: case Kind::uint32: case Kind::float32: case Kind::object: return 4;
    case Kind::int64: case Kind::uint64: case Kind::float64: case Kind::name: return 8;
    case Kind::lazy: return 16;
    default: return 0;
    }
}
const Byte zeros[16]{};

struct Reader {
    Objects& o;
    const Package& pkg;
    const Symbols& symbols;
    const Byte* b;
    U n,p=0,depth=0;
    bool ok=true;
    std::string why;
    const NeedBytes* need=nullptr;      // set: bytes of b are decoded on demand
    U origin=0,safe=~0u;                // offset of b in the package; bytes of b known to be there
    Reader(Objects& objects,const Package& package,const Symbols& table,const Byte* data,U size)
        : o(objects),pkg(package),symbols(table),b(data),n(size) {}

    void fail(const std::string& reason) {
        if (ok) why=reason+" at "+std::to_string(p)+"/"+std::to_string(n);
        ok=false;
    }
    bool more(U end) {                  // makes b[0,end) readable
        const U ready=(*need)(origin,origin+end);
        if (ready<origin+end) { fail("package page"); return false; }
        safe=ready-origin;
        return true;
    }
    const Byte* take(U k) {
        if (!ok) return zeros;
        if (k>n-p) { fail("read past end +"+std::to_string(k)); return zeros; }
        if (p+k>safe && !more(p+k)) return zeros;
        const Byte* r=b+p;
        p+=k;
        return r;
    }
    std::int32_t i32() { return std::int32_t(le(take(4))); }
    U count() {
        const std::int32_t c=i32();
        if (c<0 || U(c)>n-p) { fail("count "+std::to_string(c)); return 0; }
        return U(c);
    }
    // FString: positive length = Latin-1 with terminator, negative = UTF-16 with terminator.
    std::string fstring() {
        const std::int32_t c=i32();
        if (c==INT_MIN || (c<0 && U(-c)>(n-p)/2)) { fail("string"); return {}; }
        const U chars=c<0 ? U(-c) : U(c);
        const Byte* t=take(c<0 ? chars*2 : chars);
        std::string out;
        if (!ok || !chars) return out;
        for (U k=0;k+1<chars;++k) utf8(out,c<0 ? t[2*k]|(U(t[2*k+1])<<8) : t[k]);
        return out;
    }
    // FName: index into the package name map, number (0: none, n: suffix _n-1).
    std::string name() {
        const Byte* t=take(8);
        if (!ok) return {};
        std::string out=pkg.name(le(t));
        if (const U number=le(t+4)) out+="_"+std::to_string(number-1);
        return out;
    }
    // FText: flags, history kind; -1 culture-invariant string, 0 base (namespace, key,
    // source string), 11 string table entry (table id into *table, key returned).
    std::string text(std::string* table) {
        i32();                                      // flags
        const auto kind=std::int8_t(*take(1));
        if (kind==-1) return i32() ? fstring() : std::string();
        if (kind==0) { fstring(); fstring(); return fstring(); }
        if (kind==11) { *table=name(); return fstring(); }
        fail("text history "+std::to_string(kind));
        return {};
    }
    std::string softPath() {                        // package, asset, sub-object path
        std::string out=name();
        const std::string asset=name(), sub=fstring();
        if (!asset.empty() && asset!="None") out+="."+asset;
        if (!sub.empty()) out+=":"+sub;
        return out=="None" ? std::string() : out;
    }

    void structValue(const std::string& requested,Value& v) {
        std::string s=requested;
        const TypeLayout* layout=o.findStruct(s);
        while (layout && layout->props.empty() && o.findStruct(layout->super) && !binaryOf(s)) {
            s=layout->super;
            layout=o.findStruct(s);
        }
        v.type=s;
        // FInstancedStruct (StructUtils): FPackageIndex of the script struct, i32 size, then the
        // struct in the unversioned format (measured on ChobiScript commands: CBS_AssetSource_Asset
        // {Path}). The value keeps the inner struct's fields; type is the inner struct.
        if (s=="InstancedStruct") {
            const std::string inner=ref();
            const std::int32_t size=i32();
            if (!ok) return;
            if (size<0 || U(size)>n-p) { fail("instanced struct size"); return; }
            const U end=p+U(size);
            if (size>0 && inner!=none && o.findStruct(inner)) {
                Value item;
                structValue(inner,item);
                v.items=std::move(item.items);
                v.s=item.s;
                v.i=item.i;
            }
            v.type=inner;
            if (ok) p=end;
            return;
        }
        if (auto* bin=binaryOf(s)) {
            if (bin->size>0) {
                const Byte* t=take(U(bin->size));
                if (!ok) return;
                if (bin->elem=='h') { v.s=hex(t,U(bin->size)); return; }
                if (s=="RichCurveKey") {            // three mode bytes, then six floats (R087)
                    static const char* const names[9]={"InterpMode","TangentMode","TangentWeightMode","Time","Value",
                        "ArriveTangent","ArriveTangentWeight","LeaveTangent","LeaveTangentWeight"};
                    for (int k=0;k<9;++k) {
                        Value field;
                        field.name=names[k];
                        if (k<3) { field.kind=Kind::byte; field.i=t[k]; }
                        else { field.kind=Kind::float64; field.f=real(t+3+4*(k-3),false); }
                        v.items.push_back(std::move(field));
                    }
                    return;
                }
                if (!*bin->fields) { v.i=bin->elem=='q' ? std::int64_t(wide(t)) : std::int32_t(le(t)); return; }
                const U step=bin->elem=='d' ? 8 : bin->elem=='b' ? 1 : 4;
                const char* f=bin->fields;
                for (U k=0;*f;++k) {
                    const char* e=f;
                    while (*e && *e!=' ') ++e;
                    Value field;
                    field.name.assign(f,e);
                    const Byte* at=t+k*step;
                    if (bin->elem=='d' || bin->elem=='f') { field.kind=Kind::float64; field.f=real(at,bin->elem=='d'); }
                    else { field.kind=Kind::int32; field.i=bin->elem=='b' ? *at : std::int32_t(le(at)); }
                    v.items.push_back(std::move(field));
                    f=*e ? e+1 : e;
                }
                return;
            }
            if (s=="SoftObjectPath" || s=="SoftClassPath") v.s=softPath();
            else if (s=="GameplayTagContainer") {
                for (U c=count();c-- && ok;) { Value tag; tag.kind=Kind::name; tag.s=name(); v.items.push_back(tag); }
            } else {                                // PerPlatformFloat/Int/Bool: cooked flag, value
                i32();
                const Byte* t=take(4);
                if (s=="PerPlatformFloat") v.f=real(t,false);
                else v.i=std::int32_t(le(t));
            }
            return;
        }
        if (s=="MovieSceneFloatChannel" || s=="MovieSceneDoubleChannel") {
            // Extrapolation bytes, key times and values as bulk arrays (element size, count,
            // raw elements), default value, has-default flag, tick resolution, u32.
            // Keys are kept as items {Time, Value, Interp, Arrive, Leave} (R022, animations).
            const bool dbl=s!="MovieSceneFloatChannel";
            const Byte* extrap=take(2);
            const Byte* times=nullptr;
            std::int32_t timeSize=0,count=0;
            for (int k=0;k<2;++k) {
                const std::int32_t size=i32(),items=i32();
                if (size<0 || items<0 || std::uint64_t(size)*U(items)>n-p) { fail("channel keys"); return; }
                const Byte* raw=take(U(size)*U(items));
                if (!ok) return;
                v.i=items;                          // number of keys
                if (!k) { times=raw; timeSize=size; count=items; continue; }
                // FMovieSceneFloatValue / FMovieSceneDoubleValue: value, tangent (arrive, leave,
                // two weights, weight mode), interp mode, tangent mode.
                if (items!=count || timeSize!=4 || size<(dbl ? 30 : 26)) { fail("channel value layout"); return; }
                for (std::int32_t j=0;j<items;++j) {
                    const Byte* e=raw+std::size_t(j)*U(size);
                    const U vs=dbl ? 8 : 4;
                    Value key;
                    key.kind=Kind::structure;
                    Value t; t.name="Time"; t.kind=Kind::int32; t.i=std::int32_t(le(times+4*j));
                    Value x; x.name="Value"; x.kind=Kind::float64; x.f=real(e,dbl);
                    Value in; in.name="Interp"; in.kind=Kind::byte; in.i=e[vs+20];
                    Value ar; ar.name="Arrive"; ar.kind=Kind::float64; ar.f=real(e+vs,false);
                    Value lv; lv.name="Leave"; lv.kind=Kind::float64; lv.f=real(e+vs+4,false);
                    key.items={t,x,in,ar,lv};
                    v.items.push_back(std::move(key));
                }
            }
            v.f=real(take(dbl ? 8 : 4),dbl);
            const Byte* tail=take(16);
            if (!ok) return;
            Value pre; pre.name="PreExtrap"; pre.kind=Kind::byte; pre.i=extrap[0];
            Value post; post.name="PostExtrap"; post.kind=Kind::byte; post.i=extrap[1];
            Value hasDefault; hasDefault.name="HasDefault"; hasDefault.kind=Kind::boolean; hasDefault.i=le(tail)!=0;
            Value tick; tick.name="TickResolution"; tick.kind=Kind::int32; tick.i=std::int32_t(le(tail+4));
            Value den; den.name="TickDenominator"; den.kind=Kind::int32; den.i=std::int32_t(le(tail+8));
            v.items.push_back(pre); v.items.push_back(post); v.items.push_back(hasDefault);
            v.items.push_back(tick); v.items.push_back(den);
            return;
        }
        if (s=="MovieSceneFrameRange") { v.s=hex(take(10),10); return; }   // (u8 kind, i32) twice
        if (s=="FontData") {
            // Native FFontData::Serialize, cooked: u32 flag, font face object; without a face
            // the file name, hinting and loading policy; then the sub-face index (R022).
            Value face;
            face.name="FontFaceAsset"; face.kind=Kind::object;
            if (i32()) reference(face);
            if (face.object<0 && face.s.empty()) {
                Value file; file.name="FontFilename"; file.kind=Kind::str; file.s=fstring();
                v.items.push_back(std::move(file));
                take(2);
            }
            v.items.push_back(std::move(face));
            Value sub; sub.name="SubFaceIndex"; sub.kind=Kind::int32; sub.i=i32();
            v.items.push_back(std::move(sub));
            return;
        }
        if (s.compare(0,11,"PerPlatform")==0) { fail("no layout for "+s); return; }
        if (!layout) { fail("no schema for struct "+s); return; }
        properties(o.flat(false,s),s,&v.items);
    }
    // Enum elements of containers are FNames in this build, unlike enum properties of structs
    // and objects (one byte): measured on map keys/values of DA_SkillItemV2_0001.SkillDataMap
    // (R029) and on the Help array of BCS_ChobiCommand_WaitChoiceWithHelp (R033). The value
    // comes from the enumerators of the schema (-1 when unknown).
    void element(int index,Value& e) {
        if (index<0 || o.type(index).kind!=Kind::enumeration) {
            value(index,e);
            // An element starts as its struct constructor leaves it (R083); a struct property
            // starts from the default of its owner instead.
            if (ok && e.kind==Kind::structure && index>=0) o.completeStruct(o.type(index).ref,e.items);
            return;
        }
        e.kind=Kind::enumeration;
        e.type=o.type(index).ref;
        e.s=name();
        if (!o.enumValue(e.type,e.s,e.i)) e.i=-1;
    }
    void value(int index,Value& v) {
        if (!ok) return;
        if (++depth>32) { fail("nesting"); return; }
        if (index<0) { fail("no type"); return; }
        const Type& t=o.type(index);
        v.kind=t.kind;
        if (t.kind==Kind::byte || t.kind==Kind::enumeration) v.type=t.ref;
        switch (t.kind) {
        case Kind::structure: structValue(t.ref,v); break;
        case Kind::enumeration: {
            Value inner;
            value(t.a,inner);
            v.i=inner.i;
            break;
        }
        case Kind::str: v.s=fstring(); break;
        case Kind::name: v.s=name(); break;
        case Kind::text: v.s=text(&v.type); break;
        case Kind::softObject: case Kind::softClass: v.s=softPath(); break;
        case Kind::object: reference(v); break;
        case Kind::lazy: v.s=hex(take(16),16); break;
        case Kind::array: case Kind::set: {
            if (t.kind==Kind::set && i32()) { fail("set removals"); break; }
            for (U c=count();c-- && ok;) { v.items.emplace_back(); element(t.a,v.items.back()); }
            break;
        }
        case Kind::map: {
            if (i32()) { fail("map removals"); break; }
            for (U c=count();c-- && ok;) {
                Value pair;
                pair.items.resize(2);
                element(t.a,pair.items[0]);
                element(t.b,pair.items[1]);
                v.items.push_back(std::move(pair));
            }
            break;
        }
        case Kind::optional: {
            // Cooked FOptionalProperty (UE 5.8 unversioned): 4-byte bool presence, then the
            // inner property value only when set. Measured on 1.0.2 FontFace overrides:
            // 01 00 00 00, then the struct header 00 07 and three enum bytes.
            v.i=i32()!=0;
            if (v.i) { v.items.emplace_back(); value(t.a,v.items.back()); }
            break;
        }
        case Kind::delegate: reference(v); v.s=name(); break;
        case Kind::inlineMulticast: case Kind::sparseMulticast:
            for (U c=count();c-- && ok;) {
                Value bound;
                bound.kind=Kind::delegate;
                reference(bound);
                bound.s=name();
                v.items.push_back(std::move(bound));
            }
            break;
        case Kind::fieldPath:
            for (U c=count();c-- && ok;) v.s+=(v.s.empty() ? "" : ".")+name();
            take(4);
            break;
        default: {
            const U size=fixedSize(t.kind);
            if (!size) { fail("type "+std::to_string(int(t.kind))); break; }
            const Byte* d=take(size);
            switch (t.kind) {
            case Kind::int8: v.i=std::int8_t(d[0]); break;
            case Kind::byte: case Kind::boolean: v.i=d[0]; break;
            case Kind::int16: v.i=std::int16_t(d[0]|(d[1]<<8)); break;
            case Kind::uint16: v.i=d[0]|(d[1]<<8); break;
            case Kind::int32: v.i=std::int32_t(le(d)); break;
            case Kind::uint32: v.i=le(d); break;
            case Kind::int64: case Kind::uint64: v.i=std::int64_t(wide(d)); break;
            case Kind::float32: v.f=real(d,false); break;
            case Kind::float64: v.f=real(d,true); break;
            default: break;
            }
        }
        }
        --depth;
    }
    // Unversioned header: u16 fragments (skip 0-6, has-zero 7, last 8, count 9-15), then a
    // zero mask over the properties of the has-zero fragments. Schema order: own first.
    // Zero-masked properties are kept with their zero value.
    void properties(const std::vector<const Property*>& schema,const std::string& owner,
                    std::vector<Value>* out) {
        struct Frag { U skip; bool zero; U count; };
        std::vector<Frag> frags;
        U zeroBits=0;
        for (;;) {
            const U v=le(take(2))&0xffff;
            if (!ok) return;
            frags.push_back({v&0x7f,(v&0x80)!=0,v>>9});
            if (v&0x80) zeroBits+=v>>9;
            if (v&0x100) break;
            if (frags.size()>4096) { fail("header"); return; }
        }
        std::vector<Byte> mask;
        if (zeroBits) {
            const U width=zeroBits<=8 ? 1 : zeroBits<=16 ? 2 : 4*((zeroBits+31)/32);
            if (width<=n-p && p+width>safe) more(p+width);
        const Byte* m=width<=n-p ? b+p : nullptr;
            take(width);
            if (!ok || !m) return;
            mask.assign(m,m+width);
        }
        U index=0,bit=0;
        for (auto& f:frags) {
            index+=f.skip;
            for (U k=0;k<f.count && ok;++k) {
                if (index>=schema.size()) {
                    fail(owner+": schema index "+std::to_string(index)+" beyond "+std::to_string(schema.size()));
                    return;
                }
                const bool isZero=f.zero && (mask[bit/8]>>(bit%8)&1);
                Value v;
                v.name=schema[index]->name;
                if (schema[index]->dim>1) {               // static array element: Name[k]
                    U first=index;
                    while (first && schema[first-1]==schema[index]) --first;
                    v.name+="["+std::to_string(index-first)+"]";
                }
                if (isZero) {
                    v.kind=o.type(schema[index]->type).kind;
                    v.type=o.type(schema[index]->type).ref;
                } else value(schema[index]->type,v);
                if (out) out->push_back(std::move(v));
                bit+=f.zero;
                ++index;
            }
        }
    }
    // FPackageIndex -> object of this package, object of another registered package, or
    // the path of a /Script object or of an unregistered package.
    int base=-1;
    void reference(Value& v) {
        const std::int32_t index=i32();
        if (!ok || !index) return;
        if (index>0) {
            if (U(index)>pkg.exports.size()) { fail("export index"); return; }
            v.object=base+index-1;
            return;
        }
        const U slot=U(-std::int64_t(index))-1;
        if (slot>=pkg.imports.size()) { fail("import index"); return; }
        locate(pkg.imports[slot],v.object,v.s);
    }
    void locate(std::uint64_t key,int& object,std::string& where) {
        if (key>>62==1) { where=o.path(symbols,key); return; }
        if (key>>62!=2) return;
        const U which=U(key>>32)&0x3fffffff, hash=U(key);
        if (which>=pkg.imported.size() || hash>=pkg.hashes.size()) return;
        auto found=o.publicExports.find(pkg.imported[which]);
        if (found!=o.publicExports.end()) {
            auto e=found->second.find(pkg.hashes[hash]);
            if (e!=found->second.end()) { object=e->second; return; }
        }
        where=pkg.imported[which];
    }
    // FPackageIndex inside export data -> leaf name of the referenced object or package.
    std::string ref() {
        const std::int32_t index=i32();
        if (!ok || !index) return none;
        if (index>0) {
            if (U(index)>pkg.exports.size()) { fail("export index"); return none; }
            return pkg.name(pkg.exports[U(index)-1]);
        }
        const U slot=U(-std::int64_t(index))-1;
        if (slot>=pkg.imports.size()) { fail("import index"); return none; }
        return resolve(pkg.imports[slot]);
    }
    // Script import -> leaf of its path. Package import -> name of the public export with
    // that hash, if its package is registered; otherwise the package leaf, and the package
    // name and hash are returned for a later link.
    std::string resolve(std::uint64_t key,std::string* package=nullptr,std::uint64_t* hashOut=nullptr) {
        if (key>>62==1) return leafOf(o.path(symbols,key));
        if (key>>62==2) {
            const U which=U(key>>32)&0x3fffffff, hash=U(key);
            if (which>=pkg.imported.size() || hash>=pkg.hashes.size()) return "?";
            auto found=o.publicExports.find(pkg.imported[which]);
            if (found!=o.publicExports.end()) {
                auto e=found->second.find(pkg.hashes[hash]);
                if (e!=found->second.end()) return o.all[std::size_t(e->second)].name;
            }
            if (package) *package=pkg.imported[which];
            if (hashOut) *hashOut=pkg.hashes[hash];
            return leafOf(pkg.imported[which]);
        }
        return none;
    }
    // FProperty record of a cooked UStruct: type FName, name FName, u32 (1 everywhere),
    // u32 ElementSize, u64 PropertyFlags, u16 RepIndex, FName RepNotify, u8 condition (43
    // bytes), then the type's own references.
    int field(std::string* nameOut,U* dimOut) {
        if (++depth>16) { fail("nested property"); return -1; }
        const U kindName=le(take(8));
        const U propName=le(take(8));
        const U dim=le(take(4));
        take(4+8+2);
        name();
        take(1);
        if (!ok) return -1;
        std::string head=pkg.name(kindName);
        if (endsWith(head,"Property")) head.resize(head.size()-8);
        if (head=="MulticastInlineDelegate") head="InlineMulticastDelegate";
        if (head=="MulticastSparseDelegate") head="SparseMulticastDelegate";
        if (nameOut) *nameOut=pkg.name(propName);
        if (dimOut) *dimOut=dim;
        Type t;
        if (!known(head,t.kind) || t.kind==Kind::unknown) { fail("property kind "+head); return -1; }
        switch (t.kind) {
        case Kind::boolean: take(6); break;
        case Kind::array: case Kind::set: case Kind::optional: t.a=field(nullptr,nullptr); break;
        case Kind::map: t.a=field(nullptr,nullptr); t.b=field(nullptr,nullptr); break;
        case Kind::enumeration: t.ref=ref(); t.a=field(nullptr,nullptr); break;
        case Kind::byte: t.ref=ref(); break;
        case Kind::softClass: ref(); t.ref=ref(); break;
        case Kind::object:
            if (head=="Class") ref();
            t.ref=ref();
            break;
        case Kind::lazy: case Kind::softObject: case Kind::structure: case Kind::delegate:
        case Kind::inlineMulticast: case Kind::sparseMulticast:
            t.ref=ref();
            break;
        case Kind::fieldPath: name(); break;
        default: break;
        }
        --depth;
        return ok ? o.addType(t) : -1;
    }
    // UStruct and UClass parts of a *GeneratedClass export after its properties.
    bool uclass(TypeLayout& out) {
        const std::int32_t super=i32();
        if (super<0 && U(-std::int64_t(super))-1<pkg.imports.size())
            out.super=resolve(pkg.imports[U(-std::int64_t(super))-1],&out.superPackage,&out.superHash);
        else if (super>0 && U(super)<=pkg.exports.size()) out.super=pkg.name(pkg.exports[U(super)-1]);
        else if (super) fail("super index");
        else out.super=none;
        for (U c=count();c-- && ok;) i32();
        for (U c=count();c-- && ok;) {
            Property prop;
            prop.type=field(&prop.name,&prop.dim);
            out.props.push_back(prop);
        }
        take(4);
        take(le(take(4)));                          // logical size, stored size, bytecode
        for (U c=count();c-- && ok;) { name(); i32(); }       // FuncMap
        i32(); i32(); name();                       // ClassFlags, ClassWithin, ClassConfigName
        for (U c=count();c-- && ok;) take(12);      // Interfaces
        return ok;                                  // the rest (54-59 bytes) is kept as is
    }
    bool zeroGuid() {
        if (le(take(4))) fail("GUID flag");
        return ok;
    }
    // Native serialization after the properties, measured in R018.
    Value& add(std::vector<Value>& out,const char* name,Kind kind) {
        out.emplace_back();
        out.back().name=name;
        out.back().kind=kind;
        return out.back();
    }
    bool tail(const std::string& cls,bool cdo,std::vector<Value>& out) {
        if (!zeroGuid()) return false;
        if (cdo) {
        } else if (cls=="World") {
            reference(add(out,"@PersistentLevel",Kind::object));
            if (i32() || i32()) fail("world lists");
        } else if (cls=="Level") {
            Value& actors=add(out,"@Actors",Kind::array);
            for (U c=count();c-- && ok;) { actors.items.emplace_back(); actors.items.back().kind=Kind::object; reference(actors.items.back()); }
            fstring(); fstring();                   // FURL protocol, host
            add(out,"@Map",Kind::str).s=fstring();
            fstring();                              // portal
            for (U c=count();c-- && ok;) fstring(); // options
            i32(); i32();                           // port, valid
            reference(add(out,"@Model",Kind::object));
            for (U c=count();c-- && ok;) i32();     // model components
            reference(add(out,"@LevelScriptActor",Kind::object));
            if (n>safe) more(n);
            for (U k=p;k<n && ok;++k) if (b[k]) fail("level data");
            p=n;
        } else if (o.isA(cls,"ActorComponent")) {
            for (U c=count();c-- && ok;) take(28);
            if (o.isA(cls,"StaticMeshComponent")) {
                if (i32()) fail("LOD data");
                take(8);
            }
        } else if (o.isA(cls,"DataTable")) {
            // UDataTable::SerializeTable (R025): i32 row count, then per row its FName and the
            // RowStruct in the unversioned format. Rows are kept as @Rows, item name = row name.
            std::string row;
            for (auto& v:out) if (v.name=="RowStruct") row=v.s;
            const std::size_t cut=row.find_last_of("./");
            if (cut!=std::string::npos) row=row.substr(cut+1);
            if (row.empty() || !o.findStruct(row)) { fail("data table row struct "+row); return ok; }
            Value& rows=add(out,"@Rows",Kind::array);
            for (U c=count();c-- && ok;) {
                Value item;
                item.kind=Kind::structure;
                item.name=name();
                structValue(row,item);
                rows.items.push_back(std::move(item));
            }
        } else if (cls=="Font") {
            for (U c=count();c-- && ok;) take(4);   // CharRemap: u16 pairs
        } else if (cls=="FontFace") {
            // Cooked flag, then inline font data flag: the faces of this game are loaded from
            // .ufont files in the PAK (Content/<package path>.ufont).
            add(out,"@Cooked",Kind::int32).i=i32();
            if (i32()) fail("inline font data");
        } else if (o.isA(cls,"Actor")) {
            if (i32()!=1) fail("actor tail");
            add(out,"@ActorLabel",Kind::str).s=fstring();
            take(32);
        }
        if (ok && p!=n) fail("tail "+std::to_string(n-p)+" bytes");
        return ok;
    }
};
}

bool Objects::loadSchema(const char* text,std::size_t n) {
    classes.clear(); structs.clear(); types.clear(); flatClasses.clear(); flatStructs.clear(); enums.clear();
    TypeLayout dummy;
    TypeLayout* cur=nullptr;
    std::map<std::string,std::int64_t>* curEnum=nullptr;
    std::vector<std::string> tok;
    std::size_t pos=0;
    while (pos<n) {
        std::size_t end=pos;
        while (end<n && text[end]!='\n') ++end;
        std::size_t stop=end;
        if (stop>pos && text[stop-1]=='\r') --stop;
        tok.clear();
        for (std::size_t i=pos;i<stop;) {
            std::size_t j=i;
            while (j<stop && text[j]!=' ') ++j;
            tok.emplace_back(text+i,j-i);
            i=j+1;
        }
        pos=end+1;
        if (tok.empty()) continue;
        if (tok[0]=="C" && tok.size()>=4) {
            auto it=classes.find(tok[2]);
            if (it!=classes.end() && !it->second.props.empty()) cur=&(dummy=TypeLayout{});
            else {
                cur=&classes[tok[2]];
                if (it==classes.end()) cur->super=tok[3];
            }
        } else if (tok[0]=="S" && tok.size()>=5) {
            auto it=structs.find(tok[1]);
            if (it!=structs.end() && !it->second.props.empty()) cur=&(dummy=TypeLayout{});
            else {
                cur=&structs[tok[1]];
                if (it==structs.end()) { cur->super=tok[2]; cur->size=number(tok[4]); }
            }
        } else if (tok[0]=="P" && tok.size()>=4 && cur) {
            std::size_t i=3;
            Property prop{tok[1],number(tok[2]),-1};
            prop.type=parseType(tok,i);
            cur->props.push_back(prop);
        } else if (tok[0]=="E" && tok.size()>=3) {
            // Enumerators of a native enum (R029, tools/reflect.py): E <enum> <count>, V <name> <value>.
            cur=nullptr;
            curEnum=&enums[tok[1]];
        } else if (tok[0]=="V" && tok.size()>=3 && curEnum) {
            // Parsed by hand: with std::strtoll the ARM integration test fetched from an unmapped
            // address (R029; the libc state it needs is presumably not set up there).
            std::int64_t v=0;
            const bool negative=!tok[2].empty() && tok[2][0]=='-';
            for (std::size_t k=negative ? 1 : 0;k<tok[2].size();++k)
                if (tok[2][k]>='0' && tok[2][k]<='9') v=v*10+(tok[2][k]-'0');
            (*curEnum)[tok[1]]=negative ? -v : v;
        } else return false;
    }
    loadDefaults();
    return !classes.empty() && !structs.empty();
}
// Prefix notation of schema.txt. "Byte <enum>" carries an enum name that is not a type head.
int Objects::parseType(const std::vector<std::string>& tok,std::size_t& i) {
    Type t;
    if (i>=tok.size()) return addType(t);
    const std::string& head=tok[i++];
    if (!known(head,t.kind)) return addType(t);
    switch (t.kind) {
    case Kind::array: case Kind::set: case Kind::optional: t.a=parseType(tok,i); break;
    case Kind::map: t.a=parseType(tok,i); t.b=parseType(tok,i); break;
    case Kind::enumeration:
        if (i<tok.size()) t.ref=tok[i++];
        t.a=parseType(tok,i);
        break;
    case Kind::structure: case Kind::object: case Kind::lazy: case Kind::softObject:
    case Kind::softClass:
        if (i<tok.size()) t.ref=tok[i++];
        break;
    case Kind::byte: {
        Kind k;
        if (i<tok.size() && !known(tok[i],k)) t.ref=tok[i++];
        break;
    }
    default: break;
    }
    return addType(t);
}
const TypeLayout* Objects::findClass(const std::string& n) const {
    auto it=classes.find(n);
    return it==classes.end() ? nullptr : &it->second;
}
const TypeLayout* Objects::findStruct(const std::string& n) const {
    auto it=structs.find(n);
    return it==structs.end() ? nullptr : &it->second;
}
bool Objects::isA(const std::string& cls,const char* ancestor) const {
    const std::string_view wanted(ancestor);
    if (cls==wanted) return cls!="-";
    const NameHash c(cls), w(wanted);
    const std::uint64_t key=c.key(w.a^(w.b<<7));
    if (const char* known=classCache.find(key)) return *known!=0;
    bool found=false;
    const std::string* cur=&cls;
    for (int k=0;k<64 && *cur!="-";++k) {
        if (*cur==wanted) { found=true; break; }
        const TypeLayout* l=findClass(*cur);
        if (!l) break;
        cur=&l->super;
    }
    classCache.put(key,char(found));
    return found;
}
// Schema indices follow TFieldIterator: own properties, then each super, ArrayDim expanded.
const std::vector<const Property*>& Objects::flat(bool isClass,const std::string& name) {
    auto& cache=isClass ? flatClasses : flatStructs;
    auto it=cache.find(name);
    if (it!=cache.end()) return it->second;
    std::vector<const Property*> out;
    std::string c=name;
    for (int k=0;k<64 && c!="-";++k) {
        auto* l=isClass ? findClass(c) : findStruct(c);
        if (!l) break;
        for (auto& prop:l->props) for (U d=0;d<prop.dim;++d) out.push_back(&prop);
        c=l->super;
    }
    return cache[name]=std::move(out);
}
const std::string& Objects::path(const Symbols& symbols,std::uint64_t key) {
    auto it=paths.find(key);
    if (it!=paths.end()) return it->second;
    char buf[512]={};
    if (!symbols.describe(key,buf,sizeof(buf))) buf[0]=0;
    return paths[key]=buf;
}

bool Objects::addClasses(const char* leaf,const Byte* data,U n,const Symbols& symbols) {
    forget();
    Package pkg;
    if (!pkg.open(data,n) || packageBase.count(pkg.self)) return false;
    const int base=int(all.size());
    packageBase[pkg.self]=base;
    auto& index=publicExports[pkg.self];
    for (std::size_t k=0;k<pkg.exports.size();++k) {
        const Export& e=pkg.exports[k];
        Object object;
        object.package=pkg.self;
        object.name=pkg.name(e);
        object.flags=e.flags;
        if (e.outer>>62==0 && e.outer<pkg.exports.size()) object.outer=base+int(e.outer);
        all.push_back(std::move(object));
        if (e.hash) index[e.hash]=base+int(k);
    }
    ++counts.packages;
    for (std::size_t k=0;k<pkg.exports.size();++k) {
        const Export& e=pkg.exports[k];
        if (e.cls>>62!=1) continue;
        const std::string& cpath=path(symbols,e.cls);
        if (!endsWith(cpath,"GeneratedClass")) continue;
        const Byte* body=nullptr;
        U size=0;
        Reader r{*this,pkg,symbols,nullptr,0};
        r.base=base;
        const std::string cname=leafOf(cpath), object=pkg.name(e);
        TypeLayout layout;
        if (!pkg.body(e,body,size)) r.fail("bounds");
        else {
            r.b=body; r.n=size;
            r.properties(flat(true,cname),cname,&all[std::size_t(base)+k].props);
            if (r.ok && r.zeroGuid()) r.uclass(layout);
        }
        if (r.ok) {
            ++counts.classes;
            if (layout.superHash) pending.push_back(object);
            classes[object]=std::move(layout);
            flatClasses.clear();
            classCache.clear();
        } else ++counts.classErrors;
        if (sink) sink(context,leaf,object.c_str(),"",r.ok,r.why.c_str());
    }
    return true;
}
// Blueprint supers in packages registered after their subclass.
void Objects::link() {
    for (auto& name:pending) {
        auto c=classes.find(name);
        if (c==classes.end() || !c->second.superHash) continue;
        auto p=publicExports.find(c->second.superPackage);
        if (p==publicExports.end()) continue;
        auto e=p->second.find(c->second.superHash);
        if (e==p->second.end()) continue;
        c->second.super=all[std::size_t(e->second)].name;
        c->second.superHash=0;
        flatClasses.clear();
        classCache.clear();
    }
    pending.clear();
}
// Pass 2: class, archetype and properties of every export of a registered package.
bool Objects::readObjects(const char* leaf,const Byte* data,U n,const Symbols& symbols,const NeedBytes* need) {
    Package pkg;
    if (!pkg.open(data,n)) return false;
    auto found=packageBase.find(pkg.self);
    if (found==packageBase.end()) return false;
    const int base=found->second;
    forget();
    link();
    {
        // Name map and resolved imports, for the bytecode of this package (R022).
        PackageTables& t=tables[pkg.self];
        t.names=pkg.names;
        t.base=base;
        t.exports=U(pkg.exports.size());
        Reader r{*this,pkg,symbols,nullptr,0};
        r.base=base;
        for (std::uint64_t key:pkg.imports) {
            ImportRef ref;
            r.locate(key,ref.object,ref.path);
            t.imports.push_back(std::move(ref));
        }
    }
    for (std::size_t k=0;k<pkg.exports.size();++k) {
        const Export& e=pkg.exports[k];
        Object& ob=all[std::size_t(base)+k];
        Reader r{*this,pkg,symbols,nullptr,0};
        r.base=base;
        bool skip=false;
        const U kind=U(e.cls>>62);
        if (kind==1) {
            const std::string& cpath=path(symbols,e.cls);
            ob.cls=leafOf(cpath);
            skip=endsWith(cpath,"GeneratedClass") || ob.cls=="Function";
        } else if (kind==0 && e.cls<pkg.exports.size()) {
            ob.classObject=base+int(e.cls);
            ob.cls=all[std::size_t(ob.classObject)].name;
        } else if (kind==2) {
            std::string where;
            r.locate(e.cls,ob.classObject,where);
            ob.cls=ob.classObject>=0 ? all[std::size_t(ob.classObject)].name : leafOf(where);
        } else skip=true;
        if (e.tmpl>>62==0 && e.tmpl<pkg.exports.size()) ob.archetype=base+int(e.tmpl);
        else r.locate(e.tmpl,ob.archetype,ob.archetypePath);
        {
            const Byte* body=nullptr;
            U size=0;
            if (pkg.body(e,body,size)) { ob.body=U(body-data); ob.size=size; }
        }
        if (skip) continue;
        if (!findClass(ob.cls)) {
            ++counts.unknown;
            if (sink) sink(context,leaf,ob.name.c_str(),ob.cls.c_str(),false,"no schema");
            continue;
        }
        ++counts.objects;
        const Byte* body=nullptr;
        U size=0;
        ob.props.clear();
        if (!pkg.body(e,body,size)) r.fail("bounds");
        else {
            r.b=body; r.n=size;
            if (need) { r.need=need; r.origin=U(body-data); r.safe=0; }
            r.properties(flat(true,ob.cls),ob.cls,&ob.props);
            if (ob.archetype<0) for (Value& v:ob.props) if (v.kind==Kind::structure && !v.items.empty())
                if (const Value* d=nativeDefault(ob.cls,v.name)) complete(v,*d);
            ob.body=U(body-data); ob.size=size; ob.tail=r.p;
            r.tail(ob.cls,(e.flags&0x10)!=0,ob.props);
        }
        ob.read=true;
        ob.exact=r.ok;
        counts.exact+=r.ok;
        if (sink) sink(context,leaf,ob.name.c_str(),ob.cls.c_str(),r.ok,r.why.c_str());
    }
    propertyCache.clear();
    pathCache.clear();
    return true;
}
bool Objects::enumValue(const std::string& e,const std::string& name,std::int64_t& out) const {
    auto it=enums.find(e);
    if (it==enums.end()) return false;
    const std::size_t at=name.rfind("::");
    auto v=it->second.find(at==std::string::npos ? name : name.substr(at+2));
    if (v==it->second.end()) return false;
    out=v->second;
    return true;
}
const Value* Value::field(const char* n) const {
    if (items.empty()) return nullptr;
    const std::string_view wanted(n);
    for (auto& v:items) if (v.name==wanted) return &v;
    return nullptr;
}
void Value::reset() {
    name.clear();
    kind=Kind::unknown;
    type.clear();
    i=0;
    f=0;
    if (s.capacity()>256) s=std::string(); else s.clear();
    object=-1;
    instance=nullptr;
    if (items.capacity()>16) std::vector<Value>().swap(items); else items.clear();
}
void ValueMap::place(iterator it,std::uint32_t hash) {
    hash=valid(hash);
    const std::size_t mask=index.size()-1;
    std::size_t i=home(hash)&mask;
    while (index[i].hash) i=(i+1)&mask;
    index[i]={hash,it};
}
void ValueMap::rebuild() {
    std::size_t n=16;
    while (n<map.size()*2+2) n*=2;
    index.assign(n,Slot{});
    for (auto it=map.begin();it!=map.end();++it) place(it,nameHash(it->first));
}
ValueMap::iterator ValueMap::added(iterator it,std::uint32_t hash) {
    ++inserts;
    if (index.empty()) { if (map.size()>kLinear) rebuild(); }
    else if (map.size()*2>index.size()) rebuild();
    else place(it,hash);
    return it;
}
ValueMap::iterator ValueMap::erase(iterator it) {
    if (!index.empty()) {
        const std::size_t mask=index.size()-1;
        std::size_t hole=home(valid(nameHash(it->first)))&mask;
        while (index[hole].hash && index[hole].it!=it) hole=(hole+1)&mask;
        // The entries behind it move up, so that lookups still stop at the first empty slot.
        for (std::size_t i=(hole+1)&mask;index[i].hash;i=(i+1)&mask) {
            if (((i-home(index[i].hash))&mask)<((i-hole)&mask)) continue;
            index[hole]=index[i];
            hole=i;
        }
        index[hole]=Slot{};
    }
    return map.erase(it);
}
int Objects::find(const std::string& package,const std::string& name,int outer) const {
    auto b=packageBase.find(package);
    if (b==packageBase.end()) return -1;
    for (std::size_t k=std::size_t(b->second);k<all.size() && all[k].package==package;++k)
        if (all[k].name==name && (outer==-2 || all[k].outer==outer)) return int(k);
    return -1;
}
const Value* Objects::zeroField(const Value& v) {
    static const Value zero=[] { Value z; z.kind=Kind::float64; return z; }();
    return v.kind==Kind::structure && v.items.empty() ? &zero : nullptr;
}
const Value* Objects::property(int object,const char* name,const NameHash& hash) const {
    if (object<0) return nullptr;
    const std::string_view wanted(name);
    const std::uint64_t h=hash.key(U(object)+1);
    if (const Value* const* cached=propertyCache.find(h)) return *cached;
    const Value* result=nullptr;
    const std::size_t self=std::size_t(object);
    for (int depth=0;object>=0 && std::size_t(object)<all.size() && depth<16;++depth) {
        const Object& ob=all[std::size_t(object)];
        for (auto& v:ob.props) if (v.name==wanted) { result=&v; break; }
        if (result) break;
        object=ob.archetype;
    }
    if (!result && self<all.size()) result=nativeDefault(all[self].cls,wanted);
    propertyCache.put(h,result);
    return result;
}
const Value* Objects::propertyPath(int object,const char* path,const NameHash& hash) const {
    if (object<0) return nullptr;
    const std::uint64_t h=hash.key(U(object)+1);
    if (const Value* const* cached=pathCache.find(h)) return *cached;
    const std::string_view full(path);
    const std::size_t dot=full.find('.');
    const std::string_view head=full.substr(0,dot);
    const Value* result=nullptr;
    const std::size_t self=std::size_t(object);
    for (int depth=0;object>=0 && depth<16 && !result;++depth) {
        const Object& ob=all[std::size_t(object)];
        for (auto& v:ob.props) {
            if (v.name!=head) continue;
            result=&v;
            for (std::size_t at=dot;result && at!=std::string_view::npos;) {
                if (const Value* zero=zeroField(*result)) { result=zero; break; }
                const std::size_t next=full.find('.',at+1);
                const std::string_view part=full.substr(at+1,next==std::string_view::npos ? next : next-at-1);
                const Value* inner=nullptr;
                for (auto& f:result->items) if (f.name==part) { inner=&f; break; }
                result=inner;
                at=next;
            }
            if (result) break;
        }
        object=ob.archetype;
    }
    if (!result && self<all.size()) result=nativeDefault(all[self].cls,full);
    pathCache.put(h,result);
    return result;
}
std::string Objects::fullName(int object) const {
    std::string out;
    for (int depth=0;object>=0 && std::size_t(object)<all.size() && depth<32;++depth) {
        const Object& ob=all[std::size_t(object)];
        out=out.empty() ? ob.name : ob.name+"."+out;
        if (ob.outer<0) return ob.package+"."+out;
        object=ob.outer;
    }
    return out;
}
std::string Objects::format(const Value& v,U depth) const {
    auto list=[&](const char* open,const char* close,bool named) {
        if (!depth) return std::string(open)+"..."+close;
        std::string out=open;
        U shown=0;
        for (auto& item:v.items) {
            if (shown) out+=", ";
            if (++shown>8) { out+="+"+std::to_string(v.items.size()-8); break; }
            if (named && !item.name.empty()) out+=item.name+"=";
            if (v.kind==Kind::map && item.items.size()==2)
                out+=format(item.items[0],depth-1)+": "+format(item.items[1],depth-1);
            else out+=format(item,depth-1);
        }
        return out+close;
    };
    switch (v.kind) {
    case Kind::boolean: return v.i ? "true" : "false";
    case Kind::float32: case Kind::float64: return decimal(v.f);
    case Kind::str: return "\""+v.s+"\"";
    case Kind::text: return "\""+(v.type.empty() ? v.s : v.type+":"+v.s)+"\"";
    case Kind::name: case Kind::softObject: case Kind::softClass: case Kind::fieldPath:
        return v.s.empty() ? "None" : v.s;
    case Kind::object: case Kind::delegate: {
        std::string out=v.object>=0 ? all[std::size_t(v.object)].name : v.s.empty() ? "null" : v.s;
        return v.kind==Kind::delegate ? out+"::"+v.s : out;
    }
    case Kind::array: case Kind::set: case Kind::inlineMulticast: case Kind::sparseMulticast:
        return list("[","]",false);
    case Kind::map: return list("{","}",false);
    case Kind::optional:
        return v.i && !v.items.empty() ? format(v.items[0],depth) : "unset";
    case Kind::structure:
        if (!v.items.empty()) return list("{","}",true);
        if (!v.s.empty()) return v.s;
        return v.type.compare(0,10,"MovieScene")==0 ? v.type : std::to_string(v.i);
    case Kind::byte: case Kind::enumeration:
        return v.type.empty() || v.type=="-" ? std::to_string(v.i) : v.type+"("+std::to_string(v.i)+")";
    default: return std::to_string(v.i);
    }
}
// Strings of LocalizeTextData assets (/Script/LocalizeSystem): Languages[] and
// LocalizeTexts[] {Key, Texts[] in the order of Languages}. Text values with history 11 name
// such an asset as their table (R021).
const Objects::TextTable* Objects::table(const std::string& name) const {
    auto it=textTables.find(name);
    if (it!=textTables.end()) return &it->second;
    bool loaded=false;
    for (std::size_t k=0;k<all.size() && !loaded;++k) loaded=all[k].cls=="LocalizeTextData" && all[k].name==name && all[k].read;
    if (!loaded && requireTable && std::find(triedTables.begin(),triedTables.end(),name)==triedTables.end()) {
        triedTables.push_back(name);
        requireTable(name);
    }
    for (std::size_t k=0;k<all.size();++k) {
        if (all[k].cls!="LocalizeTextData" || all[k].name!=name || !all[k].read) continue;
        TextTable t;
        if (const Value* langs=property(int(k),"Languages"))
            for (auto& l:langs->items) t.languages.push_back(l.s);
        if (const Value* texts=property(int(k),"LocalizeTexts"))
            for (auto& entry:texts->items) {
                const Value* key=entry.field("Key");
                const Value* list=entry.field("Texts");
                if (key && list) t.keys[key->s]=list;
            }
        return &(textTables[name]=std::move(t));
    }
    return nullptr;
}
bool Objects::localize(const Value& text,const std::string& language,std::string& out) const {
    if (text.kind!=Kind::text) return false;
    if (text.type.empty() || text.type[0]=='@') { out=text.s; return true; }     // plain, or put together by the VM
    const TextTable* t=table(text.type);
    if (!t) return false;
    auto key=t->keys.find(text.s);
    if (key==t->keys.end()) return false;
    std::size_t index=0;
    while (index<t->languages.size() && t->languages[index]!=language) ++index;
    if (index>=key->second->items.size()) return false;
    out=key->second->items[index].s;
    return true;
}
// Package path and imported package paths from a zen package header (R021 closure).
bool packageSummary(const Byte* data,U n,std::string& self,std::vector<std::string>& imports) {
    Package pkg;
    if (!pkg.open(data,n)) return false;
    self=pkg.self;
    imports=pkg.imported;
    return true;
}
int packageClassState(const Byte* data,U n,const Symbols& symbols) {
    Package pkg;
    if (!pkg.open(data,n)) return -1;
    for (auto& e:pkg.exports) {
        if (e.cls>>62!=1) continue;
        char buf[256]={};
        if (symbols.describe(e.cls,buf,sizeof(buf)) && endsWith(buf,"GeneratedClass")) return 1;
    }
    return 0;
}
}
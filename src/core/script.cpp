#include "core/script.hpp"
#include <cstring>

namespace pv::io {
namespace {
U le(const Byte* p) { return p[0]|(U(p[1])<<8)|(U(p[2])<<16)|(U(p[3])<<24); }

U fieldSize(const Byte* p) {
    U code=U(p[0])*256+p[1];
    return (code&32767u)*(1+(code>>15));
}
bool any(const Names& names,U name,const char* const* list) {
    for (;*list;++list) if (names.match(name,*list)) return true;
    return false;
}
// Property records of cooked UFunction parameters and locals: 43 common bytes,
// then the type's own references. Unknown property types are rejected.
bool property(const Names& names,const Byte* data,U n,U& pos,U depth) {
    if (depth>8 || pos>n || n-pos<43) return false;
    U name=le(data+pos);
    pos+=43;
    static const char* const plain[]={"IntProperty","FloatProperty","DoubleProperty","NameProperty",
        "TextProperty","StrProperty","Int8Property","Int16Property","Int64Property","UInt16Property",
        "UInt32Property","UInt64Property",nullptr};
    static const char* const single[]={"ObjectProperty","StructProperty","DelegateProperty",
        "ByteProperty","SoftObjectProperty","WeakObjectProperty","LazyObjectProperty",
        "InterfaceProperty","MulticastInlineDelegateProperty","MulticastSparseDelegateProperty",nullptr};
    static const char* const pair[]={"ClassProperty","SoftClassProperty",nullptr};
    static const char* const nested[]={"ArrayProperty","SetProperty","OptionalProperty",nullptr};
    if (names.match(name,"EnumProperty")) {
        pos+=4;
        return property(names,data,n,pos,depth+1);
    }
    if (any(names,name,nested)) return property(names,data,n,pos,depth+1);
    if (names.match(name,"MapProperty"))
        return property(names,data,n,pos,depth+1) && property(names,data,n,pos,depth+1);
    if (names.match(name,"BoolProperty")) pos+=6;
    else if (any(names,name,single)) pos+=4;
    else if (any(names,name,pair) || names.match(name,"FieldPathProperty")) pos+=8;
    else if (!any(names,name,plain)) return false;
    return pos<=n;
}
}
bool Names::open(const Byte* b,U n) {
    *this={};
    if (!b || n<16) return false;
    const U c=le(b),size=le(b+4);
    if (!c || c>(n-16)/10 || size>n-16-c*10) return false;
    fields=b+16+c*8;
    text=fields+c*2;
    count=c;
    length=size;
    U left=size;
    for (U i=0;i<c;++i) {
        const U bytes=fieldSize(fields+i*2);
        if (bytes>left) { *this={}; return false; }
        left-=bytes;
    }
    return !left;
}
void Names::mark(std::vector<U>& marks) const {
    marks.clear();
    marks.reserve(count/markStep+1);
    U at=0;
    for (U j=0;j<count;++j) {
        if (j%markStep==0) marks.push_back(at);
        at+=fieldSize(fields+j*2);
    }
}
bool Names::copy(U name,char* out,U capacity,const std::vector<U>* marks) const {
    name&=0x3fffffff;
    if (!out || name>=count || fields[name*2]&128) return false;
    U n=fieldSize(fields+name*2);
    if (!n || n>=capacity) return false;
    const Byte* src=text;
    U first=0;
    if (marks && name/markStep<marks->size()) { first=name/markStep*markStep; src+=(*marks)[name/markStep]; }
    for (U j=first;j<name;++j) src+=fieldSize(fields+j*2);
    std::memcpy(out,src,n);
    out[n]=0;
    return true;
}
bool Names::match(U name,const char* s) const {
    char value[192];
    return copy(name,value,sizeof(value)) && !std::strcmp(value,s);
}
bool function(const Names& names,const Byte* data,U length,Script& out) {
    out={};
    // Unversioned cooked UFunction, no child UFields and no replicated network fields.
    if (!data || length<39 || length>pageSize || data[0]!=4 || data[1]!=1 || le(data+2) || le(data+10))
        return false;
    U count=le(data+14),p=18;
    if (count>(length-38)/43) return false;
    for (U i=0;i<count;++i) if (!property(names,data,length,p,0)) return false;
    if (p>length-21) return false;
    U logical=le(data+p),bytes=le(data+p+4);
    if (!logical || logical>pageSize*4 || bytes!=length-p-20 || data[length-13]!=0x53) return false;
    out={data+p+8,bytes,logical,le(data+length-12),count};
    return true;
}
namespace {
// UE jump addresses count the source VM's pointer and FName widths, not disk bytes
// and not the host CPU's pointer width. Only accept top-level instruction boundaries.
struct Walker {
    const Script& f;
    U p=0,pc=0;
    U last=0;
    CallSink sink=nullptr;
    void* context=nullptr;
    std::vector<std::pair<U,U>>* starts=nullptr;
    void note(Byte op) const { if (sink) sink(context,op,f.code+p,f.bytes-p); }
    bool counted(Byte terminal,U depth) {
        return take(4,4) && list(terminal,depth);
    }
    bool text(U depth) {
        if (!take(1,1)) return false;
        switch (f.code[p-1]) {
        case 0x00: case 0xff: return true;              // empty, none
        case 0x01: return expr(depth+1) && expr(depth+1) && expr(depth+1); // localized
        case 0x02: case 0x03: return expr(depth+1);     // invariant, literal string
        // 4: string table entry. 5 occurs in this 5.8 build with the same layout
        // (null table object, table id, key); accepted because the logical length still balances.
        case 0x04: case 0x05: return take(4,8) && expr(depth+1) && expr(depth+1);
        default: return false;
        }
    }
    bool cases(U depth) {
        if (f.bytes-p<2) return false;
        U count=f.code[p]|(U(f.code[p+1])<<8);
        if (!take(6,6) || !expr(depth+1)) return false;
        for (U i=0;i<count;++i) if (!expr(depth+1) || !take(4,4) || !expr(depth+1)) return false;
        return expr(depth+1);
    }
    bool take(U n,U logical) {
        if (n>f.bytes-p || logical>f.logical-pc) return false;
        p+=n; pc+=logical; return true;
    }
    bool path() {
        if (f.bytes-p<8) return false;
        U count=le(f.code+p);
        return count<=(f.bytes-p-8)/8 && take(8+8*count,8);
    }
    bool list(Byte terminal,U level) {
        while (p<f.bytes && f.code[p]!=terminal) if (!expr(level+1)) return false;
        return take(1,1);
    }
    bool expr(U depth) {
        last=p;
        if (starts) starts->push_back({pc,p});
        if (depth>32 || !take(1,1)) return false;
        const Byte op=f.code[p-1];
        switch (op) {
        case 0x00: case 0x01: case 0x02: case 0x33: case 0x48: return path();
        case 0x04: case 0x4e: case 0x4f: case 0x51: case 0x5d: case 0x67: return expr(depth+1);
        case 0x14: case 0x5f: case 0x60: case 0x5c: case 0x62: return expr(depth+1) && expr(depth+1);
        case 0x07: return take(4,4) && expr(depth+1);
        case 0x06: case 0x4c: case 0x1d: case 0x1e: case 0x5b: return take(4,4);
        case 0x0b: case 0x17: case 0x25: case 0x26: case 0x27: case 0x28: case 0x2a:
        case 0x2d: case 0x4d: case 0x53: return true;
        case 0x0f: return path() && expr(depth+1) && expr(depth+1);
        case 0x19: case 0x1a: case 0x12: return expr(depth+1) && take(4,4) && path() && expr(depth+1);
        case 0x1c: case 0x46: case 0x68: note(op); return take(4,8) && list(0x16,depth);
        case 0x1b: case 0x45: note(op); return take(8,12) && list(0x16,depth);
        case 0x20: note(op); return take(4,8);
        case 0x2e: case 0x52: case 0x54: case 0x55: case 0x13: note(op); return take(4,8) && expr(depth+1);
        case 0x15: case 0x50: case 0x5a: case 0x5e: return true;
        case 0x09: return take(3,3) && expr(depth+1);              // EX_Assert
        case 0x0c: return take(4,4);                               // EX_NothingInt32
        case 0x11: return path() && take(1,1);                     // EX_BitFieldConst
        case 0x18: return take(4,4) && expr(depth+1);              // EX_Skip
        case 0x22: case 0x23: return take(24,24);                  // double rotator, vector
        case 0x2b: return take(80,80);                             // double transform
        case 0x41: return take(12,12);                             // EX_Vector3fConst
        case 0x29: return text(depth);
        case 0x31: return expr(depth+1) && list(0x32,depth);       // EX_SetArray
        case 0x39: return expr(depth+1) && counted(0x3a,depth);    // EX_SetSet
        case 0x3b: return expr(depth+1) && counted(0x3c,depth);    // EX_SetMap
        case 0x3d: return path() && counted(0x3e,depth);           // EX_SetConst
        case 0x3f: return path() && path() && counted(0x40,depth); // EX_MapConst
        case 0x65: return path() && counted(0x66,depth);           // EX_ArrayConst
        case 0x43: case 0x44: case 0x6b: return expr(depth+1) && expr(depth+1);
        case 0x63: note(op); return take(4,8) && expr(depth+1) && list(0x16,depth);
        case 0x69: return cases(depth);                            // EX_SwitchValue
        case 0x6c: return path();
        case 0x34:
            for (;;) {
                if (f.bytes-p<2) return false;
                const bool end=!f.code[p] && !f.code[p+1];
                if (!take(2,2)) return false;
                if (end) return true;
            }
        case 0x21: case 0x4b: return take(8,12);
        case 0x24: case 0x2c: return take(1,1);
        case 0x35: case 0x36: case 0x37: return take(8,8);
        case 0x38: return take(1,1) && expr(depth+1);
        case 0x42: case 0x64: return path() && expr(depth+1);
        case 0x61: return take(8,12) && expr(depth+1) && expr(depth+1);
        case 0x1f:
            while (p<f.bytes && f.code[p]) if (!take(1,1)) return false;
            return take(1,1);
        case 0x2f: return take(8,12) && list(0x30,depth);
        case 0x6d: return path();                                  // EX_FieldPathConst
        case 0x6a: {                                               // EX_InstrumentationEvent
            if (!take(1,1)) return false;
            return f.code[p-1]!=4 || take(8,12);
        }
        default: return false;
        }
    }
};
}
bool translate(const Script& script,U address,U& position) {
    if (!script.code || !script.bytes || script.bytes>pageSize || address>=script.logical) return false;
    Walker w{script};
    U result=~0u;
    while (w.p<script.bytes) {
        if (w.pc==address) result=w.p;
        if (script.code[w.p]==0x53 && w.p+1!=script.bytes) return false;
        if (!w.expr(0)) return false;
    }
    if (result==~0u || w.pc!=script.logical || script.code[script.bytes-1]!=0x53) return false;
    position=result;
    return true;
}
bool walk(const Script& script,CallSink sink,void* context,U& failedAt) {
    failedAt=~0u;
    if (!script.code || !script.bytes || script.bytes>pageSize) return false;
    Walker w{script};
    w.sink=sink;
    w.context=context;
    while (w.p<script.bytes) {
        if (!w.expr(0)) { failedAt=w.last; return false; }
    }
    return w.pc==script.logical && script.code[script.bytes-1]==0x53;
}
bool addresses(const Script& script,std::vector<std::pair<U,U>>& starts) {
    starts.clear();
    if (!script.code || !script.bytes) return false;
    Walker w{script};
    w.starts=&starts;
    while (w.p<script.bytes) if (!w.expr(0)) return false;
    starts.push_back({w.pc,w.p});
    return w.pc==script.logical;
}
bool skipExpression(const Script& script,U& p) {
    Script relaxed=script;
    relaxed.logical=~0u;
    Walker w{relaxed};
    w.p=p;
    if (!w.expr(0)) return false;
    p=w.p;
    return true;
}
bool functionProperties(const Names& names,const Byte* data,U length,std::vector<FunctionProperty>& out) {
    out.clear();
    if (!data || length<39 || data[0]!=4 || data[1]!=1) return false;
    U count=le(data+14),p=18;
    if (count>(length-38)/43) return false;
    for (U i=0;i<count;++i) {
        if (length-p<43) return false;
        FunctionProperty fp;
        fp.name=le(data+p+8);
        fp.number=le(data+p+12);
        fp.flags=le(data+p+24)|(std::uint64_t(le(data+p+28))<<32);
        fp.type=le(data+p);
        if (!property(names,data,length,p,0)) return false;
        out.push_back(fp);
    }
    return true;
}
}
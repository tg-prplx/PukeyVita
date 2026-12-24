#include "core/script.hpp"
#include <cstring>

namespace pv::io {
namespace {
U le(const Byte* p) { return p[0]|(U(p[1])<<8)|(U(p[2])<<16)|(U(p[3])<<24); }
std::uint64_t wide(const Byte* p) { return le(p)|(std::uint64_t(le(p+4))<<32); }
}
bool Symbols::init(const Byte* data,U length) {
    if (!names.open(data,length)) return false;
    const Byte* end=names.text+names.length;
    U tail=U(data+length-end);
    if (tail<4 || le(end)!=classes.objects || (tail-4)/32!=classes.objects) return false;
    records=end+4;
    names.mark(marks);
    return true;
}
bool Symbols::describe(std::uint64_t key,char* dest,U cap,U depth) const {
    if (depth>=10) return false;
    auto* sym=classes.find(key);
    if (!sym) return false;
    U index=U(sym-classes.symbols);
    if (index>=classes.objects) return false;
    const Byte* record=records+32*index;
    if (wide(record+8)!=key) return false;
    if (sym->parent!=UINT64_MAX) {
        if (!describe(sym->parent,dest,cap,depth+1)) return false;
        U n=U(std::strlen(dest));
        if (n+1>=cap) return false;
        dest[n]='.';
        dest+=n+1; cap-=n+1;
    }
    return names.copy(le(record),dest,cap,&marks);
}
namespace {
struct Package {
    const Byte* data;
    U n;
    Names names{};
    U header=0,imports=0,exports=0,count=0;
    bool open(const Startup& startup) {
        if (!data || n<76 || n>pageSize || le(data)) return false;
        header=le(data+4); imports=le(data+28); exports=le(data+32);
        U limit=le(data+36);
        if (header>n || imports<76 || imports>exports || exports>limit || limit>header ||
            (exports-imports)%8 || (limit-exports)%72 || !names.open(data+60,imports-60)) return false;
        count=(limit-exports)/72;
        char path[192];
        if (!names.copy(le(data+8),path,sizeof(path))) return false;
        auto* dot=std::strrchr(startup.map,'.');
        return dot && std::strlen(path)==std::size_t(dot-startup.map) &&
               !std::memcmp(path,startup.map,std::strlen(path));
    }
    const Byte* row(U oneBased) const { return data+exports+(oneBased-1)*72; }
    bool load(U id,std::uint64_t cls,Script& script) const {
        if (!id || id>count) return false;
        auto* r=row(id);
        const auto start=wide(r),size=wide(r+8);
        return wide(r+32)==cls && start<=n-header && size<=n-header-start &&
               function(names,data+header+U(start),U(size),script);
    }
};

// Bounded interpreter for local one-argument calls, flow stack operations,
// computed jumps and boolean assignments. Stop before any unbound native call.
struct Frame {
    const Package& package;
    const Symbols& symbols;
    Trace& trace;
    Stop run(U id,U argument,U depth) {
        if (depth>8) return Stop::limit;
        Script script{};
        if (!package.load(id,symbols.classes.id[0],script)) return Stop::invalid;
        auto* code=script.code;
        U stack[16]{},top=0,p=0;
        while (p<script.bytes) {
            if (++trace.steps>1024) return Stop::limit;
            trace.opcode=code[p++];
            const U left=script.bytes-p;
            switch (trace.opcode) {
            case 0x46: { // EX_LocalFinalFunction, EX_IntConst, EX_EndFunctionParms
                if (left<10 || code[p+4]!=0x1d || code[p+9]!=0x16) return Stop::unsupported;
                U target=le(code+p);
                if (!target || target>package.count || wide(package.row(target)+24)!=wide(package.row(id)+24))
                    return Stop::invalid;
                trace.callee=target;
                Stop s=run(target,le(code+p+5),depth+1);
                if (s!=Stop::returned) return s;
                p+=10;
                break;
            }
            case 0x4c: // EX_PushExecutionFlow
                if (left<4 || top==16 || !translate(script,le(code+p),stack[top])) return Stop::invalid;
                ++top; p+=4; break;
            case 0x4d: // EX_PopExecutionFlow
                if (!top) return Stop::invalid;
                p=stack[--top]; break;
            case 0x06:
                if (left<4 || !translate(script,le(code+p),p)) return Stop::invalid;
                break;
            case 0x4e: { // EX_ComputedJump, single local int field of this function
                if (!depth || left<17 || code[p]!=0 || le(code+p+1)!=1 || le(code+p+13)!=id ||
                    !script.params || le(code+p+5)!=le(package.data+package.header+U(wide(package.row(id)))+26))
                    return Stop::unsupported;
                trace.jump=argument;
                if (!translate(script,argument,p)) return Stop::invalid;
                break;
            }
            case 0x14: { // EX_LetBool: local destination followed by EX_CallMath(Self)
                if (left<24 || code[p]!=0 || le(code+p+1)!=1 || le(code+p+13)!=id ||
                    code[p+17]!=0x68 || code[p+22]!=0x17 || code[p+23]!=0x16) return Stop::unsupported;
                const U encoded=le(code+p+18);
                if (!(encoded>>31)) return Stop::unsupported;
                const U slot=~encoded;
                if (slot>=(package.exports-package.imports)/8) return Stop::invalid;
                auto key=wide(package.data+package.imports+slot*8);
                trace.opcode=code[p+17];
                if (!symbols.describe(key,trace.native,sizeof(trace.native))) return Stop::invalid;
                return Stop::missingNative;
            }
            case 0x04:
                return left==2 && code[p]==0x0b && code[p+1]==0x53 ? Stop::returned : Stop::unsupported;
            default: return Stop::unsupported;
            }
        }
        return Stop::invalid;
    }
};
}
bool traceEvent(const Classes& classes,const Byte* globals,U globalBytes,const Byte* data,U n,
                const Startup& startup,Trace& t) {
    t={};
    Package package{data,n};
    Symbols symbols{classes};
    if (!package.open(startup) || !symbols.init(globals,globalBytes)) return false;
    t.exports=package.count;
    auto* worldName=std::strrchr(startup.map,'.')+1;
    for (U j=1;j<=package.count;++j) {
        const auto* r=package.row(j);
        auto cls=wide(r+32);
        if (cls==classes.id[0]) {
            ++t.functions;
            if (package.names.match(le(r+16),"ReceiveBeginPlay")) {
                if (t.entry) return false;
                t.entry=j;
            }
        } else if ((cls>>62)==1) {
            char type[128];
            if (!symbols.describe(cls,type,sizeof(type))) return false;
            if (!std::strcmp(type,"/Script/Engine.World") && package.names.match(le(r+16),worldName)) {
                if (t.world) return false;
                t.world=j;
            }
            if (!t.requiredClass[0] && classes.module(cls)==classes.id[3])
                std::memcpy(t.requiredClass,type,std::strlen(type)+1);
        }
    }
    if (!t.entry || !t.world) return false;
    Frame vm{package,symbols,t};
    t.stop=vm.run(t.entry,0,0);
    return t.stop!=Stop::invalid;
}
Status boot(const Store& main,const Source& archive,Decoder& codec,const Classes& classes,
            const Byte* globals,U globalBytes,const Startup& startup,Byte* page,Trace& trace) {
    U id=0;
    Entry entry{};
    if (!page || !main.lookup(startup.leaf,id) || !main.entry(id,entry) ||
        entry.kind!=1 || entry.length>pageSize) return Status::badIndex;
    Status s=codec.verify(main,archive,id);
    if (s!=Status::ok) return s;
    s=codec.read(main,archive,id,0,page,entry.length);
    if (s!=Status::ok) return s;
    return traceEvent(classes,globals,globalBytes,page,entry.length,startup,trace) ? Status::ok : Status::script;
}
}

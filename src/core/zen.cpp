#include "core/script.hpp"
#include <cstring>

namespace pv::io {
namespace {
U word(const Byte* p) {
    return p[0] | (U(p[1])<<8) | (U(p[2])<<16) | (U(p[3])<<24);
}
std::uint64_t pair(const Byte* p) {
    return word(p) | (std::uint64_t(word(p+4))<<32);
}
}
namespace {
U bucket(std::uint64_t key) {
    return (U(key)^U(key>>32)) & (Classes::capacity*2-1);
}
}
const Classes::Symbol* Classes::find(std::uint64_t key) const {
    U pos=bucket(key);
    while (slots[pos]) {
        const auto& sym=symbols[slots[pos]-1];
        if (sym.key==key) return &sym;
        pos=(pos+1)%(capacity*2);
    }
    return nullptr;
}
std::uint64_t Classes::module(std::uint64_t key) const {
    for (U depth=0;depth<32;++depth) {
        const auto* sym=find(key);
        if (!sym) break;
        if (sym->parent==UINT64_MAX) return key;
        key=sym->parent;
    }
    return 0;
}
// Resolve class references through the runtime's global name and script-object
// tables. No function code or scene content is reproduced here.
bool Classes::resolve(const Byte* data,U length) {
    objects=0;
    std::memset(id,0,sizeof(id));
    std::memset(slots,0,sizeof(slots));
    if (!data || length<20) return false;
    const U count=word(data), bytes=word(data+4);
    if (!count || count>(length-20)/10 || bytes>length-20-count*10) return false;
    U pos=16+count*10;
    const U end=pos+bytes;
    const char* names[]={"Function","BlueprintGeneratedClass","WidgetBlueprintGeneratedClass",
                         "/Script/Bacchus","/Script/UMG","/Script/Engine"};
    U keys[6]={~0u,~0u,~0u,~0u,~0u,~0u};
    for (U i=0;i<count;++i) {
        const auto* field=data+16+count*8+i*2;
        const U code=(U(field[0])<<8)+field[1];
        const U n=(code&32767u)*(1+(code>>15));
        if (n>end-pos) return false;
        if (!(code&32768u)) for (U k=0;k<6;++k)
            if (n==std::strlen(names[k]) && !std::memcmp(data+pos,names[k],n)) keys[k]=i;
        pos+=n;
    }
    if (pos!=end) return false;
    const U refs=word(data+end);
    if (refs>capacity || refs>(length-end-4)/32 || end+4+refs*32!=length) return false;
    for (U i=0;i<refs;++i) {
        auto* record=data+end+4+i*32;
        U name=word(record)&0x3fffffffu;
        if (name>=count) return false;
        symbols[i]={pair(record+8),pair(record+16)};
        U slot=bucket(symbols[i].key);
        while (slots[slot]) {
            if (symbols[slots[slot]-1].key==symbols[i].key) return false;
            slot=(slot+1)%(capacity*2);
        }
        slots[slot]=i+1;
        for (U k=0;k<6;++k) if (name==keys[k]) {
            if (id[k]) return false;
            id[k]=pair(record+8);
        }
    }
    if (!id[0] || !id[1] || !id[2]) return false;
    objects=refs;
    return true;
}

bool Classes::inspect(const Byte* data,U available,U fileSize,Summary& total) const {
    if (!objects || !data || available<60 || word(data)!=0) return false;
    const U header=word(data+4), imports=word(data+28), exports=word(data+32), bundles=word(data+36);
    if (header>available || header>fileSize || imports<60 || imports>exports || exports>bundles ||
        bundles>header || (exports-imports)%8 || (bundles-exports)%72) return false;
    Names names{};
    if (!names.open(data+60,imports-60)) return false;
    Summary result=total;
    result.imports+=(exports-imports)/8;
    for (U pos=imports;pos<exports;pos+=8) {
        const auto ref=pair(data+pos);
        if ((ref>>62)!=1) continue;
        ++result.scriptRefs;
        const auto mod=module(ref);
        if (!mod) continue;
        ++result.linkedRefs;
        result.appRefs+=mod==id[3];
        result.uiRefs+=mod==id[4];
        result.engineRefs+=mod==id[5];
    }
    result.appPackages+=result.appRefs>total.appRefs;
    for (U pos=exports;pos<bundles;pos+=72) {
        const auto* record=data+pos;
        const auto offset=pair(record), size=pair(record+8), cls=pair(record+32);
        if (offset>fileSize-header || size>fileSize-header-offset) return false;
        ++result.exports;
        if (cls==id[0]) {
            ++result.functions;
            Script script{};
            if (offset<=available-header && size<=available-header-offset &&
                function(names,data+header+U(offset),U(size),script)) {
                ++result.scriptCount;
                result.scriptBytes+=script.bytes;
                result.nativeFlags+=(script.flags&0x400)!=0;
            }
        }
        result.blueprints+=cls==id[1];
        result.widgets+=cls==id[2];
    }
    ++result.packages;
    total=result;
    return true;
}
}

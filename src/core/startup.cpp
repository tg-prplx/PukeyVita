#include "core/startup.hpp"
#include <cstring>
#include <string_view>

namespace pv::io {
namespace {
using View=std::string_view;
U le(const Byte* p) { return p[0]|(U(p[1])<<8)|(U(p[2])<<16)|(U(p[3])<<24); }
template<unsigned N> bool save(char (&out)[N],View v) {
    if (v.empty() || v.size()>=N || v.find('\0')!=View::npos) return false;
    std::memcpy(out,v.data(),v.size());
    out[v.size()]=0;
    return true;
}
View trim(View s) {
    while (!s.empty() && s.front()<=' ') s.remove_prefix(1);
    while (!s.empty() && s.back()<=' ') s.remove_suffix(1);
    return s;
}
struct Cursor {
    const Byte* p;
    U left;
    bool take(U n) {
        if (n>left) return false;
        p+=n; left-=n; return true;
    }
    bool integer(U& n) {
        if (!take(4)) return false;
        n=le(p-4); return true;
    }
    bool string(View& s,bool terminated=true) {
        U n;
        if (!integer(n)) return false;
        const Byte* start=p;
        const bool wide=n>0x7fffffffu;
        if (wide) {
            n=0u-n;
            if (n>left/2) return false;
            n*=2;
        }
        if (!take(n) || (n && terminated && p[-1])) return false;
        s=n && !wide ? View(reinterpret_cast<const char*>(start),n-U(terminated)) : View{};
        return true;
    }
};
// Compact 32-bit entries with one unencrypted compressed block, PAK v12.
bool block(const Source& pak,const Byte* index,U len,U at,Block& b) {
    if (at>len || len-at<16 || le(index+at)!=0xe0800040) return false;
    const Byte* row=index+at;
    U offset=le(row+4), raw=le(row+8), packed=le(row+12);
    Byte h[73];
    if (!raw || raw>pageSize || !packed || packed>pageSize || !pak.read(offset,h,73) ||
        le(h) || le(h+4) || le(h+8)!=packed || le(h+12) || le(h+16)!=raw || le(h+20) ||
        le(h+24)!=1 || le(h+48)!=1 || le(h+52)!=73 || le(h+56) || le(h+60)!=73+packed ||
        le(h+64) || h[68] || le(h+69)!=raw || packed>pak.size-offset-73) return false;
    b={offset+73,packed,raw,1};
    return true;
}
bool locate(const Source& pak,Byte* buf,U cap,U& files,Block& ini,Block& project) {
    Byte footer[205];
    if (!buf || pak.size<205 || !pak.read(pak.size-205,footer,205) || footer[0] ||
        le(footer+1)!=0x5a6f12e1 || le(footer+5)!=12 || le(footer+13) || le(footer+21)) return false;
    U off=le(footer+9),len=le(footer+17);
    if (off>pak.size-205 || len>pak.size-205-off || len>cap || !pak.read(off,buf,len)) return false;
    Cursor index{buf,len};
    View mount;
    if (!index.string(mount) || mount!="../../../" || !index.integer(files) || !files ||
        !index.take(8+40+40)) return false;
    const Byte* dir=index.p-40;
    U start=le(dir+4),bytes=le(dir+12),encoded=0;
    if (le(dir)!=1 || le(dir+8) || le(dir+16) || bytes>cap-len ||
        !index.integer(encoded) || encoded>index.left || !pak.read(start,buf+len,bytes)) return false;
    Cursor paths{buf+len,bytes};
    U dirs=0,seen=0,config=~0u,descriptor=~0u;
    if (!paths.integer(dirs)) return false;
    for (U i=0;i<dirs;++i) {
        View folder;
        U count;
        if (!paths.string(folder) || !paths.integer(count) || count>files-seen) return false;
        seen+=count;
        for (U j=0;j<count;++j) {
            View name;
            U locator;
            if (!paths.string(name,false) || !paths.integer(locator)) return false;
            if (folder=="PUKEY_GODDESS_SHOT_TRICK/Config/" && name=="DefaultEngine.ini") {
                if (config!=~0u) return false;
                config=locator;
            }
            if (folder=="PUKEY_GODDESS_SHOT_TRICK/" && name=="PUKEY_GODDESS_SHOT_TRICK.uproject") {
                if (descriptor!=~0u) return false;
                descriptor=locator;
            }
        }
    }
    return seen==files && !paths.left && block(pak,index.p,encoded,config,ini) &&
           block(pak,index.p,encoded,descriptor,project);
}
// Restricted to the verified descriptor schema. No nested objects or escaped module names.
View field(View obj,View key) {
    auto at=obj.find(key);
    if (at==View::npos) return {};
    View value=trim(obj.substr(at+key.size()));
    if (value.empty() || value.front()!=':') return {};
    value=trim(value.substr(1));
    if (value.empty() || value.front()!='"') return {};
    auto end=value.find('"',1);
    return end==View::npos ? View{} : value.substr(1,end-1);
}
}
bool readIni(const char* config,U length,Startup& result) {
    if (!config) return false;
    View lines(config,length),section,map,viewport;
    if (lines.substr(0,3)=="\xef\xbb\xbf") lines.remove_prefix(3);
    while (!lines.empty()) {
        auto n=lines.find('\n');
        View line=trim(lines.substr(0,n));
        lines.remove_prefix(n==View::npos ? lines.size() : n+1);
        if (line.empty() || line.front()==';') continue;
        if (line.front()=='[') { section=line; continue; }
        auto eq=line.find('=');
        if (eq==View::npos) continue;
        View key=trim(line.substr(0,eq)),v=trim(line.substr(eq+1));
        if (section=="[/Script/EngineSettings.GameMapsSettings]" && key=="GameDefaultMap") map=v;
        if (section=="[/Script/Engine.Engine]" && key=="GameViewportClientClassName") viewport=v;
    }
    auto dot=map.rfind('.'),slash=map.rfind('/');
    if (map.substr(0,6)!="/Game/" || map.find("..")!=View::npos || dot==View::npos ||
        slash==View::npos || dot<=slash+1 || viewport.substr(0,8)!="/Script/") return false;
    View leaf=map.substr(slash+1,dot-slash-1);
    if (leaf!=map.substr(dot+1) || leaf.size()+6>sizeof(result.leaf) ||
        !save(result.map,map) || !save(result.viewport,viewport) || !save(result.leaf,leaf)) return false;
    std::memcpy(result.leaf+leaf.size(),".umap",6);
    return true;
}
bool readProject(const char* json,U length,Startup& result) {
    if (!json) return false;
    View body(json,length);
    auto at=body.find("\"Modules\"");
    if (at==View::npos) return false;
    body=trim(body.substr(at+9));
    if (body.empty() || body.front()!=':') return false;
    body=trim(body.substr(1));
    if (body.empty() || body.front()!='[') return false;
    result.count=0;
    for (;;) {
        body=trim(body.substr(1));
        if (body.empty() || body.front()!='{') return false;
        auto end=body.find('}');
        if (end==View::npos) return false;
        auto row=body.substr(1,end-1);
        if (row.find_first_of("{\\")!=View::npos) return false;
        auto type=field(row,"\"Type\"");
        if (type.empty()) return false;
        auto deny=row.find("\"TargetConfigurationDenyList\"");
        bool excluded=false;
        if (deny!=View::npos) {
            auto begin=row.find('[',deny),last=row.find(']',begin);
            if (last==View::npos) return false;
            excluded=row.substr(begin,last-begin).find("\"Shipping\"")!=View::npos;
        }
        if (type=="Runtime" && !excluded) {
            if (result.count>=8) return false;
            auto& m=result.modules[result.count++];
            if (!save(m.name,field(row,"\"Name\"")) || !save(m.phase,field(row,"\"LoadingPhase\""))) return false;
        }
        body=trim(body.substr(end+1));
        if (body.empty()) return false;
        if (body.front()==']') return result.count!=0;
        if (body.front()!=',') return false;
    }
}
Status readStartup(const Source& pak,Decoder& codec,Byte* work,U capacity,Startup& result,U& entries) {
    Startup parsed{};
    Block ini{},project{};
    U count=0;
    if (!locate(pak,work,capacity,count,ini,project)) return Status::pakDirectory;
    Status s=codec.load(pak,ini);
    if (s!=Status::ok) return s;
    const auto* raw=reinterpret_cast<const char*>(codec.raw);
    if (!readIni(raw,ini.raw,parsed)) return Status::ini;
    s=codec.load(pak,project);
    if (s!=Status::ok) return s;
    if (!readProject(raw,project.raw,parsed)) return Status::project;
    result=parsed;
    entries=count;
    return Status::ok;
}
}

// Native surface of the start-up chain. PC development tool, not part of the VPK.
// Verifies the five external files through Mount, then follows hard package
// imports from GameDefaultMap, walks the bytecode of every UFunction export and
// lists the /Script objects those packages instantiate or call. Nothing is executed
// and no package content is written; the output contains object paths only.
#include "core/mount.hpp"
#include "core/objects.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace pv::io;
namespace {
U le(const Byte* p) { return p[0]|(U(p[1])<<8)|(U(p[2])<<16)|(U(p[3])<<24); }
std::uint64_t wide(const Byte* p) { return le(p)|(std::uint64_t(le(p+4))<<32); }
bool fetch(void* f,U start,Byte* out,U n) {
    auto* file=static_cast<std::FILE*>(f);
    return !std::fseek(file,long(start),SEEK_SET) && std::fread(out,1,n,file)==n;
}
struct Archive {
    std::vector<Byte> toc;
    std::FILE* data=nullptr;
    Source src{};
    Store store{};
    ~Archive() { if (data) std::fclose(data); }
    bool open(const std::string& root,const char* utoc,const char* ucas) {
        std::FILE* t=std::fopen((root+"/"+utoc).c_str(),"rb");
        if (!t) return false;
        std::fseek(t,0,SEEK_END);
        toc.resize(size_t(std::ftell(t)));
        std::fseek(t,0,SEEK_SET);
        const bool ok=std::fread(toc.data(),1,toc.size(),t)==toc.size();
        std::fclose(t);
        data=std::fopen((root+"/"+ucas).c_str(),"rb");
        if (!ok || !data) return false;
        std::fseek(data,0,SEEK_END);
        src={data,U(std::ftell(data)),fetch};
        return store.open(toc.data(),U(toc.size()),src.size);
    }
};
std::string str(const Names& n,U id) {
    char b[256];
    return n.copy(id,b,sizeof(b)) ? std::string(b) : std::string("?");
}
struct Package {
    std::vector<Byte> d;
    Names names{},imported{};
    U header=0,imports=0,exports=0,bundles=0;
    bool open() {
        if (d.size()<64 || le(d.data())) return false;
        const Byte* p=d.data();
        header=le(p+4); imports=le(p+28); exports=le(p+32); bundles=le(p+36);
        const U list=le(p+48);
        if (header>d.size() || imports<60 || imports>exports || exports>bundles || bundles>header ||
            (exports-imports)%8 || (bundles-exports)%72 || !names.open(p+60,imports-60)) return false;
        // ImportedPackageNames batch (UE 5.3+ Zen summary). Empty when no package imports.
        if (list>=bundles && list<header && header-list>=16) imported.open(p+list,header-list);
        return true;
    }
    std::string name() const { return str(names,le(d.data()+8)); }
    U count() const { return (bundles-exports)/72; }
    const Byte* row(U i) const { return d.data()+exports+i*72; }
    std::uint64_t import(U slot) const { return wide(d.data()+imports+slot*8); }
    U importCount() const { return (exports-imports)/8; }
};
bool endsWith(const std::string& s,const std::string& tail) {
    return s.size()>=tail.size() && !s.compare(s.size()-tail.size(),tail.size(),tail);
}
struct Census {
    const Symbols& symbols;
    const Classes& classes;
    std::map<std::string,U> calls,virtuals,types,classesUsed,foreign;
    U localCalls=0,failed=0,functions=0,bytes=0,unparsed=0;
    std::map<int,U> failOps;
    std::vector<std::string> failures;
    const Package* pkg=nullptr;
    std::string object(std::uint64_t key) const {
        if ((key>>62)!=1) return std::string();
        char b[256]{};
        return symbols.describe(key,b,sizeof(b)) ? std::string(b) : std::string("?unresolved");
    }
    void reference(Byte op,const Byte* operand,U left) {
        if (op==0x1b || op==0x45) {
            if (left>=8) ++virtuals[str(pkg->names,le(operand))];
            return;
        }
        if (left<4) return;
        const U encoded=le(operand);
        if (op==0x46) { ++localCalls; return; }
        if (!encoded) return;
        if (!(encoded>>31)) { // export of the same package
            if (op==0x1c || op==0x68 || op==0x63) ++localCalls;
            return;
        }
        const U slot=~encoded;
        if (slot>=pkg->importCount()) { ++foreign["?bad import slot"]; return; }
        const auto key=pkg->import(slot);
        const U type=U(key>>62);
        if (type==1) {
            auto& bucket=(op==0x1c || op==0x68 || op==0x63) ? calls : types;
            ++bucket[object(key)];
        } else if (type==2) {
            const U index=U(key>>32)&0x3fffffffu;
            ++foreign[pkg->imported.count>index ? str(pkg->imported,index) : std::string("?package")];
        }
    }
    static void sink(void* self,Byte op,const Byte* operand,U left) {
        static_cast<Census*>(self)->reference(op,operand,left);
    }
    void scan(const Package& p) {
        pkg=&p;
        for (U i=0;i<p.count();++i) {
            const auto* r=p.row(i);
            const auto cls=wide(r+32);
            if ((cls>>62)==1) ++classesUsed[object(cls)];
            if (cls!=classes.id[0]) continue;
            ++functions;
            const auto start=wide(r),size=wide(r+8);
            if (start>p.d.size()-p.header || size>p.d.size()-p.header-start) { ++unparsed; continue; }
            Script s{};
            if (!function(p.names,p.d.data()+p.header+U(start),U(size),s)) { ++unparsed; continue; }
            bytes+=s.bytes;
            U at=0;
            if (!walk(s,sink,this,at)) {
                ++failed;
                ++failOps[at<s.bytes ? s.code[at] : -1];
                char line[160];
                int n=std::snprintf(line,sizeof(line),"%s.%s at %u of %u:",p.name().c_str(),
                                    str(p.names,le(r+16)).c_str(),at,s.bytes);
                for (U k=at;k<s.bytes && k<at+24 && n>0 && n<int(sizeof(line))-4;++k)
                    n+=std::snprintf(line+n,sizeof(line)-n," %02x",s.code[k]);
                failures.push_back(line);
            }
        }
    }
};
// Widget tree: a widget, its own serialized values, then each slot of its Slots array with
// the slot's values and the widget in Content.
void widget(const Objects& o,int id,int depth,std::set<int>& seen) {
    if (id<0 || depth>40 || !seen.insert(id).second) return;
    const Object& w=o.all[std::size_t(id)];
    std::printf("%*s%s [%s]",depth*2,"",w.name.c_str(),w.cls.c_str());
    for (auto& v:w.props) if (v.name!="Slots" && v.name!="Slot")
        std::printf(" %s=%s",v.name.c_str(),o.format(v,2).c_str());
    std::printf("\n");
    const Value* slots=o.property(id,"Slots");
    if (!slots) return;
    for (auto& ref:slots->items) {
        if (ref.object<0) continue;
        const Object& slot=o.all[std::size_t(ref.object)];
        std::printf("%*s- %s [%s]",depth*2+2,"",slot.name.c_str(),slot.cls.c_str());
        for (auto& v:slot.props) if (v.name!="Parent" && v.name!="Content")
            std::printf(" %s=%s",v.name.c_str(),o.format(v,2).c_str());
        std::printf("\n");
        if (const Value* content=o.property(ref.object,"Content")) widget(o,content->object,depth+2,seen);
    }
}
void print(std::FILE* out,const char* title,const std::map<std::string,U>& m) {
    std::fprintf(out,"\n## %s (%u)\n",title,U(m.size()));
    for (auto& [k,v]:m) std::fprintf(out,"%5u  %s\n",v,k.c_str());
}
}

int main(int argc,char** argv) {
    if (argc<2) return 0; // CTest smoke: nothing to scan without the owner's files.
    const std::string root=argv[1];
    static Mount mount;
    mount.begin(argv[1]);
    while (mount.step()) {}
    const auto& report=mount.report();
    if (report.phase!=Phase::mounted) {
        std::fprintf(stderr,"mount phase %d error %d\n",int(report.phase),int(report.error));
        return 1;
    }
    Archive global,main;
    if (!global.open(root,files[0],files[1]) || !main.open(root,files[2],files[3])) return 2;
    static Decoder codec;
    Entry g{};
    if (!global.store.entry(0,g)) return 3;
    std::vector<Byte> table(g.length);
    if (codec.read(global.store,global.src,0,0,table.data(),g.length)!=Status::ok) return 3;
    static Classes classes;
    if (!classes.resolve(table.data(),g.length)) return 4;
    Symbols symbols{classes};
    if (!symbols.init(table.data(),g.length)) return 4;

    // Package name -> TOC entry, from each export-bundle chunk's own Zen summary.
    std::map<std::string,U> byName;
    U packages=0;
    for (U i=0;i<main.store.count;++i) {
        Entry e{};
        if (!main.store.entry(i,e) || e.kind!=1) continue;
        ++packages;
        Package p;
        p.d.resize(std::min(e.length,pageSize));
        if (codec.read(main.store,main.src,i,0,p.d.data(),U(p.d.size()))!=Status::ok) return 5;
        const Byte* b=p.d.data();
        if (p.d.size()<64 || le(b) || le(b+28)>p.d.size()) continue;
        Names n{};
        if (!n.open(b+60,le(b+28)-60)) continue;
        byName[str(n,le(b+8))]=i;
    }
    // --dump /Game/Path/Package writes that package's export data to build/dump/ for
    // offline format work. Local only: build/ is ignored by Git.
    // --list <text> prints the package names containing the text.
    for (int a=2;a+1<argc;++a) if (!std::strcmp(argv[a],"--list")) {
        for (auto& [k,v]:byName) if (k.find(argv[a+1])!=std::string::npos) std::printf("%s\n",k.c_str());
        return 0;
    }
    for (int a=2;a<argc;++a) if (!std::strcmp(argv[a],"--dump-global")) {
        std::FILE* o=std::fopen("build/dump/ScriptObjects.bin","wb");
        if (!o || std::fwrite(table.data(),1,table.size(),o)!=table.size()) return 8;
        std::fclose(o);
        std::printf("dumped ScriptObjects %u bytes\n",U(table.size()));
        return 0;
    }
    for (int a=2;a+1<argc;++a) if (!std::strcmp(argv[a],"--dump")) {
        auto it=byName.find(argv[a+1]);
        Entry e{};
        if (it==byName.end() || !main.store.entry(it->second,e)) return 8;
        std::vector<Byte> bytes(e.length);
        if (codec.read(main.store,main.src,it->second,0,bytes.data(),e.length)!=Status::ok) return 8;
        std::string leaf=argv[a+1];
        leaf=leaf.substr(leaf.rfind('/')+1);
        std::FILE* o=std::fopen(("build/dump/"+leaf+".bin").c_str(),"wb");
        if (!o || std::fwrite(bytes.data(),1,bytes.size(),o)!=bytes.size()) return 8;
        std::fclose(o);
        std::printf("dumped %s %u bytes\n",argv[a+1],e.length);
        return 0;
    }
    std::string start=report.startup.map;
    start=start.substr(0,start.rfind('.'));
    std::vector<std::string> queue{start};
    for (int a=2;a<argc;++a) {
        if (argv[a][0]=='/' && std::find(queue.begin(),queue.end(),argv[a])==queue.end()) queue.push_back(argv[a]);
        if (!std::strcmp(argv[a],"--all")) for (auto& [k,v]:byName) if (k!=start) queue.push_back(k);
    }
    // --dump-closure writes every package of the closure to build/dump/ (local only) and
    // their leaf names to build/dump/closure.txt.
    bool dumpClosure=false;
    std::string dumpList;
    for (int a=2;a<argc;++a) dumpClosure|=!std::strcmp(argv[a],"--dump-closure");
    // --objects <schema.txt> loads every object of the closure with src/core/objects and
    // writes one line per Blueprint class and object to build/objects.txt.
    const char* schemaPath=nullptr;
    for (int a=2;a+1<argc;++a) if (!std::strcmp(argv[a],"--objects")) schemaPath=argv[a+1];
    std::vector<std::pair<std::string,std::vector<Byte>>> kept;
    std::set<std::string> seen(queue.begin(),queue.end()),missing;
    Census census{symbols,classes};
    U scanned=0,logical=0;
    for (size_t q=0;q<queue.size();++q) {
        auto it=byName.find(queue[q]);
        if (it==byName.end()) { missing.insert(queue[q]); continue; }
        Entry e{};
        main.store.entry(it->second,e);
        Package p;
        p.d.resize(e.length);
        if (codec.read(main.store,main.src,it->second,0,p.d.data(),e.length)!=Status::ok || !p.open()) {
            std::fprintf(stderr,"cannot open %s\n",queue[q].c_str());
            return 6;
        }
        ++scanned; logical+=e.length;
        if (dumpClosure) {
            std::string leaf=queue[q].substr(queue[q].rfind('/')+1);
            std::FILE* o=std::fopen(("build/dump/"+leaf+".bin").c_str(),"wb");
            if (!o || std::fwrite(p.d.data(),1,p.d.size(),o)!=p.d.size()) return 8;
            std::fclose(o);
            dumpList+=leaf+"\n";
        }
        for (U k=0;k<p.imported.count;++k) {
            auto name=str(p.imported,k);
            if (seen.insert(name).second) queue.push_back(name);
        }
        census.scan(p);
        if (schemaPath) kept.emplace_back(queue[q].substr(queue[q].rfind('/')+1),std::move(p.d));
    }
    if (schemaPath) {
        std::FILE* in=std::fopen(schemaPath,"rb");
        if (!in) return 9;
        std::string text;
        char chunk[65536];
        for (std::size_t n;(n=std::fread(chunk,1,sizeof(chunk),in))>0;) text.append(chunk,n);
        std::fclose(in);
        Objects objects;
        if (!objects.loadSchema(text.data(),text.size())) return 9;
        std::FILE* log=std::fopen("build/objects.txt","wb");
        if (!log) return 9;
        objects.context=log;
        objects.sink=[](void* c,const char* leaf,const char* object,const char* cls,bool exact,const char* why) {
            if (*cls) std::fprintf(static_cast<std::FILE*>(c),"%s.%s [%s] %s %s\n",leaf,object,cls,exact ? "exact" : "fail",why);
            else std::fprintf(static_cast<std::FILE*>(c),"class %s.%s: %s %s\n",leaf,object,exact ? "ok" : "error",why);
        };
        for (auto& [leaf,bytes]:kept) if (!objects.addClasses(leaf.c_str(),bytes.data(),U(bytes.size()),symbols)) return 9;
        for (auto& [leaf,bytes]:kept) if (!objects.readObjects(leaf.c_str(),bytes.data(),U(bytes.size()),symbols)) return 9;
        std::fclose(log);
        // --tree <leaf> prints the widget tree of every WidgetTree in that package.
        for (int a=2;a+1<argc;++a) if (!std::strcmp(argv[a],"--tree")) {
            const std::string suffix=std::string("/")+argv[a+1];
            for (std::size_t k=0;k<objects.all.size();++k) {
                const Object& t=objects.all[k];
                if (t.cls!="WidgetTree" || !endsWith(t.package,suffix)) continue;
                std::printf("# %s\n",objects.fullName(int(k)).c_str());
                std::set<int> shown;
                if (const Value* top=objects.property(int(k),"RootWidget")) widget(objects,top->object,1,shown);
            }
        }
        // --functions <package path> lists the Blueprint functions and events of the package.
        for (int a=2;a+1<argc;++a) if (!std::strcmp(argv[a],"--functions"))
            for (std::size_t k=0;k<objects.all.size();++k)
                if (objects.all[k].package==argv[a+1] && objects.all[k].cls=="Function")
                    std::printf("%s (%u bytes)\n",objects.fullName(int(k)).c_str(),objects.all[k].size);
        // --classes <text> counts loaded objects by class, for classes containing the text.
        for (int a=2;a+1<argc;++a) if (!std::strcmp(argv[a],"--classes")) {
            std::map<std::string,int> count;
            for (auto& ob:objects.all) if (ob.cls.find(argv[a+1])!=std::string::npos) ++count[ob.cls];
            for (auto& [k,n]:count) std::printf("%6d %s\n",n,k.c_str());
        }
        // --of <class text>: every loaded object whose class contains the text, by full name.
        for (int a=2;a+1<argc;++a) if (!std::strcmp(argv[a],"--of"))
            for (std::size_t k=0;k<objects.all.size();++k)
                if (objects.all[k].cls.find(argv[a+1])!=std::string::npos) std::printf("%s [%s]\n",objects.fullName(int(k)).c_str(),objects.all[k].cls.c_str());
        // --show <package path> <object> prints the object's values; <outer>.<object> chooses among namesakes.
        for (int a=2;a+2<argc;++a) if (!std::strcmp(argv[a],"--show")) {
            int id=-1;
            const std::string want=argv[a+2];
            if (want.find('.')==std::string::npos) id=objects.find(argv[a+1],want);
            else for (std::size_t k=0;k<objects.all.size() && id<0;++k) {
                const std::string name="."+objects.fullName(int(k)), tail="."+want;
                if (objects.all[k].package==argv[a+1] && name.size()>=tail.size() && !name.compare(name.size()-tail.size(),tail.size(),tail)) id=int(k);
            }
            if (id<0) { std::printf("not found %s %s\n",argv[a+1],argv[a+2]); continue; }
            std::printf("# %s [%s]\n",objects.fullName(id).c_str(),objects.all[std::size_t(id)].cls.c_str());
            for (auto& v:objects.all[std::size_t(id)].props) std::printf("  %s = %s\n",v.name.c_str(),objects.format(v,6).c_str());
        }
        // --script <package path>: the commands of a ChobiScript asset as a tree, with values.
        for (int a=2;a+1<argc;++a) if (!std::strcmp(argv[a],"--script")) {
            std::function<void(const Value&,int)> list=[&](const Value& arr,int depth) {
                for (auto& item:arr.items) {
                    if (item.object<0) { std::printf("%*s? %s\n",depth*2,"",item.s.c_str()); continue; }
                    const Object& ob=objects.all[std::size_t(item.object)];
                    std::string line;
                    for (auto& v:ob.props) {
                        if (v.kind==Kind::array && (v.name=="ThenCommands" || v.name=="ElseCommands" || v.name=="Commands" || v.name=="Cases" || v.name=="SubCommands" || v.name=="Conditions")) continue;
                        line+=" "+v.name+"="+objects.format(v,3).substr(0,160);
                    }
                    std::printf("%*s%s%s\n",depth*2,"",ob.cls.c_str(),line.c_str());
                    for (auto& v:ob.props)
                        if (v.kind==Kind::array && (v.name=="Conditions" || v.name=="ThenCommands" || v.name=="ElseCommands" || v.name=="Commands" || v.name=="Cases" || v.name=="SubCommands")) {
                            std::printf("%*s%s:\n",depth*2+2,"",v.name.c_str());
                            list(v,depth+2);
                        }
                }
            };
            const std::string path=argv[a+1];
            const int id=objects.find(path,path.substr(path.rfind('/')+1));
            if (id<0) { std::printf("not found %s\n",path.c_str()); continue; }
            if (const Value* cmds=objects.property(id,"Commands")) list(*cmds,0);
        }
        const auto& c=objects.counts;
        std::printf("objects: packages %u, blueprint classes %u of %u, objects exact %u of %u, without class layout %u\n",
                    c.packages,c.classes,c.classes+c.classErrors,c.exact,c.objects,c.unknown);
        return 0;
    }
    if (dumpClosure) {
        std::FILE* o=std::fopen("build/dump/closure.txt","wb");
        if (!o || std::fwrite(dumpList.data(),1,dumpList.size(),o)!=dumpList.size()) return 8;
        std::fclose(o);
    }
    std::FILE* out=stdout;
    std::fprintf(out,"# Native surface of %s\n",report.startup.map);
    std::fprintf(out,"packages in container %u, indexed by name %u\n",packages,U(byName.size()));
    std::fprintf(out,"hard closure %u packages, %u bytes; not in this container %u\n",scanned,logical,U(missing.size()));
    std::fprintf(out,"functions %u, bytecode %u bytes, undecoded properties %u, walk failures %u, local calls %u\n",
                 census.functions,census.bytes,census.unparsed,census.failed,census.localCalls);
    for (auto& [op,n]:census.failOps) std::fprintf(out,"  failure at opcode %02x: %u\n",op,n);
    for (auto& f:census.failures) std::fprintf(out,"  %s\n",f.c_str());
    std::map<std::string,U> modules;
    for (auto& [k,v]:census.calls) ++modules[k.substr(0,k.find('.'))];
    print(out,"Called native functions by module",modules);
    print(out,"Called native functions",census.calls);
    print(out,"Virtual calls by name (native or script)",census.virtuals);
    print(out,"Native classes of exports",census.classesUsed);
    print(out,"Native types referenced by casts and constants",census.types);
    print(out,"Calls into other packages",census.foreign);
    std::fprintf(out,"\n## Packages outside this container (%u)\n",U(missing.size()));
    for (auto& m:missing) std::fprintf(out,"%s\n",m.c_str());
    std::fprintf(out,"\n## Closure (%u)\n",U(queue.size()-missing.size()));
    for (auto& q:queue) if (!missing.count(q)) std::fprintf(out,"%s\n",q.c_str());
    // A function that cannot be decoded would hide its calls: fail the run.
    return census.failed || census.unparsed ? 7 : 0;
}

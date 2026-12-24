#include "core/mount.hpp"
#include <chrono>
#include <string>
#include <cstdio>
#include <cstring>

using namespace pv::io;
#define CHECK(test) do { if (!(test)) { std::fprintf(stderr,"line %d %s\n",__LINE__,#test); return 1; } } while (0)
int main(int argc,char** argv) {
    static Mount m;
    Byte buf[64]{};
    CHECK(m.read("missing",0,buf,4)==Status::badIndex);
    m.begin(nullptr);
    CHECK(m.report().phase==Phase::absent && !m.step());
    Store empty{};
    CHECK(!empty.open(buf,64,0));
    if (argc<2) return 0;
    const char* schema=nullptr;
    const char* marker=nullptr;
    for (int a=2;a<argc;++a) {
        if (!std::strcmp(argv[a],"--schema") && a+1<argc) schema=argv[++a];
        else if (!std::strcmp(argv[a],"--marker") && a+1<argc) marker=argv[++a];
    }
    // R049 marker test: a full check writes the marker, the second run trusts it and skips
    // hashing, a corrupted digest forces a full check and rewrites the marker.
    if (marker) {
        using Clock=std::chrono::steady_clock;
        auto ms=[](Clock::time_point a,Clock::time_point b) {
            return std::chrono::duration<double,std::milli>(b-a).count();
        };
        auto readText=[](const char* path,std::string& out) {
            out.clear();
            std::FILE* f=std::fopen(path,"rb");
            if (!f) return false;
            char chunk[1024];
            for (std::size_t n;(n=std::fread(chunk,1,sizeof(chunk),f))>0;) out.append(chunk,n);
            std::fclose(f);
            return true;
        };
        std::remove(marker);
        static Mount tm;
        const auto t0=Clock::now();
        tm.begin(argv[1],nullptr,marker);
        while (tm.report().phase==Phase::hashing && tm.step()) {}
        const double fullMs=ms(t0,Clock::now());
        CHECK(tm.report().phase==Phase::metadata && tm.report().verify==Verify::full);
        std::string text;
        CHECK(readText(marker,text));
        CHECK(text.rfind("pukeyvita-verified 1\n",0)==0 && !text.empty() && text.back()=='\n');
        unsigned lines=0;
        for (char ch:text) if (ch=='\n') ++lines;
        CHECK(lines==1+fileCount && text.find(" 0 ")==std::string::npos);
        const std::string original=text;
        const auto t1=Clock::now();
        tm.begin(argv[1],nullptr,marker);
        while (tm.report().phase==Phase::hashing && tm.step()) {}
        const double markerMs=ms(t1,Clock::now());
        CHECK(tm.report().phase==Phase::metadata && tm.report().verify==Verify::marker);
        CHECK(markerMs<fullMs);
        const std::size_t first=text.find('\n')+1;
        const std::size_t end=text.find('\n',first);
        CHECK(first>0 && end!=std::string::npos && end>first);
        text[end-1]=(text[end-1]=='0' ? '1' : '0');
        {
            std::FILE* f=std::fopen(marker,"wb");
            CHECK(f);
            CHECK(std::fwrite(text.data(),1,text.size(),f)==text.size());
            std::fclose(f);
        }
        const auto t2=Clock::now();
        tm.begin(argv[1],nullptr,marker);
        while (tm.report().phase==Phase::hashing && tm.step()) {}
        const double corruptMs=ms(t2,Clock::now());
        CHECK(tm.report().phase==Phase::metadata && tm.report().verify==Verify::full);
        std::string rewritten;
        CHECK(readText(marker,rewritten) && rewritten==original);
        std::printf("marker test: full %.1f ms, marker %.3f ms, corrupt marker full %.1f ms\n",
                    fullMs,markerMs,corruptMs);
        return 0;
    }
    m.begin(argv[1],schema);
    while (m.step()) {}
    const auto& r=m.report();
    std::printf("phase %d current %u bytes %u entries %u blocks %u compressed %u PAK %u probes %u error %d\n",
                int(r.phase),r.current,r.amount,r.mainCount,r.mainBlocks,r.compressed,r.pakEntries,r.checked,int(r.error));
    std::printf("Verify %s\n",r.verify==Verify::marker ? "marker" : "full");
    std::printf("Global %u imports %u exports %u functions %u blueprint %u widget %u\n",r.objects,
                r.summary.imports,r.summary.exports,r.summary.functions,r.summary.blueprints,r.summary.widgets);
    std::printf("Script imports %u resolved origins %u Bacchus %u across %u packages UMG %u Engine %u\n",
                r.summary.scriptRefs,r.summary.linkedRefs,r.summary.appRefs,r.summary.appPackages,
                r.summary.uiRefs,r.summary.engineRefs);
    const auto& t=r.trace;
    std::printf("Map %s viewport %s. Modules %u. Parsed %u scripts, %u bytes, native flags %u\n",
                r.startup.map,r.startup.viewport,r.startup.count,r.summary.scriptCount,r.summary.scriptBytes,r.summary.nativeFlags);
    for (U j=0;j<r.startup.count;++j) std::printf("%s %s\n",r.startup.modules[j].name,r.startup.modules[j].phase);
    std::printf("World %u exports %u functions %u class %s BeginPlay %u callee %u jump %u steps %u stop %d op %02x %s\n",
                t.world,t.exports,t.functions,t.requiredClass,t.entry,t.callee,t.jump,t.steps,int(t.stop),t.opcode,t.native);
    if (argc==3 && !std::strcmp(argv[2],"--reject")) {
        CHECK(r.phase==Phase::wrong || r.phase==Phase::absent);
        return 0;
    }
    CHECK(r.phase==Phase::mounted && r.checked==probeCount);
    CHECK(r.pakEntries==4633 && r.mainCount==5970 && r.mainBlocks==24930);
    CHECK(r.summary.functions==84 && r.summary.packages==14 && r.summary.appRefs==101);
    CHECK(r.summary.linkedRefs==497 && r.summary.appPackages==14);
    for (U j=0;j<probeCount;++j) std::printf("Module refs %s: %u\n",sampleNames[j],r.moduleImports[j]);
    if (schema) {
        const auto& o=r.loaded;
        std::printf("Objects of the start closure: schema %d, closure %u, missing %u, packages %u, blueprint classes %u of %u, exact %u of %u, without layout %u\n",
                    int(r.schema),r.closure,r.missingPackages,o.packages,o.classes,o.classes+o.classErrors,o.exact,o.objects,o.unknown);
        CHECK(r.schema && o.packages==r.closure && r.closure==129 && !r.missingPackages && !o.classErrors);
        CHECK(o.classes==26 && o.objects==845 && o.exact==767 && !o.unknown);
        // Object model (R020): widget tree of WB_Boot with its slots and values.
        const Objects& m2=*m.objects();
        const std::string boot="/Game/Bacchus/Art/UI/Boot/WB_Boot";
        const int tree=m2.find(boot,"WidgetTree");
        CHECK(tree>=0 && m2.all[tree].cls=="WidgetTree" && m2.all[m2.all[tree].outer].name=="WB_Boot_C");
        const Value* root=m2.property(tree,"RootWidget");
        CHECK(root && root->object>=0 && m2.all[root->object].cls=="CanvasPanel");
        const Value* slots=m2.property(root->object,"Slots");
        CHECK(slots && slots->items.size()==5);
        std::string names;
        for (auto& s:slots->items) {
            const Value* content=m2.property(s.object,"Content");
            CHECK(content && content->object>=0);
            names+=m2.all[content->object].name+" ";
        }
        std::printf("WB_Boot root slots: %s\n",names.c_str());
        CHECK(names=="black AA_logo Attention Fam SkipButton ");
        const int logo=m2.find(boot,"AA_logo");
        const Value* brush=m2.property(logo,"Brush");
        const Value* size=brush ? brush->field("ImageSize") : nullptr;
        CHECK(size && size->items.size()==2 && size->items[0].f==1920 && size->items[1].f==1080);
        const Value* resource=brush->field("ResourceObject");
        CHECK(resource && (resource->object>=0 ? m2.all[resource->object].name=="MP_Logo_Video_Mat" :
              resource->s.size()>17 && !resource->s.compare(resource->s.size()-17,17,"MP_Logo_Video_Mat")));
        std::printf("AA_logo brush %gx%g, resource %s\n",size->items[0].f,size->items[1].f,
                    resource->object>=0 ? m2.fullName(resource->object).c_str() : resource->s.c_str());
        const Value* heading=m2.property(m2.find(boot,"TextBlock_Heading"),"Text");
        CHECK(heading && heading->type=="DA_LocalizeTextData_UI" && heading->s=="SYS_ATTENTION_010");
        // Text tables (R021): the heading in each language of the table.
        const auto* table=m2.table("DA_LocalizeTextData_UI");
        CHECK(table && table->languages.size()>=8 && table->languages[0]=="ja" && table->languages[1]=="en");
        std::string languages,english,japanese;
        for (auto& l:table->languages) languages+=l+" ";
        std::printf("Text languages: %s keys %u\n",languages.c_str(),U(table->keys.size()));
        CHECK(m2.localize(*heading,"en",english) && m2.localize(*heading,"ja",japanese) && !english.empty());
        std::printf("WB_Boot heading: en \"%s\"\n",english.c_str());
        const std::string title="/Game/Bacchus/Art/UI/Title/WB_Title";
        for (const char* button:{"Button_NewGame","Button_Continue","Button_Setting","Button_Exit"}) {
            const Value* label=m2.property(m2.find(title,button),"ComponentText");
            std::string text;
            CHECK(label && m2.localize(*label,"en",text));
            std::printf("WB_Title %s: \"%s\"\n",button,text.c_str());
        }
    }
    CHECK(m.read("WB_Title.uasset",65504,buf,sizeof(buf))==Status::ok);
    CHECK(m.read("Entry.umap",2114,buf,2)==Status::badIndex);
    CHECK(m.read("absent",0,buf,1)==Status::badIndex);
    CHECK(m.read("Boot.umap",0,buf,64)==Status::ok);
    if (argc>2 && !std::strcmp(argv[2],"--headers")) {
        for (auto* name:sampleNames) {
            U fields[16]{};
            CHECK(m.read(name,0,reinterpret_cast<Byte*>(fields),64)==Status::ok);
            std::printf("%s",name);
            for (U v:fields) std::printf(" %u",v);
            std::puts("");
        }
    }
    if (argc>2 && !std::strcmp(argv[2],"--full")) {
        U passed=0;
        Status result=m.checkAll(passed);
        std::printf("Verified records %u of %u, error %d\n",passed,r.mainCount,int(result));
        CHECK(result==Status::ok);
    }
    m.begin(nullptr);
    CHECK(m.read("Boot.umap",0,buf,4)==Status::badIndex);
    return 0;
}

// ARM-only integration test. Inputs are supplied in RAM by the test host.
// This file and all host substitutes are excluded from the installed application.
#include "core/data_view.hpp"
#include "core/texture.hpp"
#include <cstring>
#include <string>
#include <vector>

using namespace pv::io;
// Heap of the test: a region mapped by the host at 0x40000000. Never reused, so live and
// peak bytes are exact; each block carries its size in front.
constexpr std::uintptr_t heapBase=0x40000000, heapSize=256u*1024*1024;
static std::uintptr_t heapTop=heapBase;
struct HeapStats { U live, peak, total, failed; };
extern "C" { HeapStats arm_heap{}; }
extern "C" void* __wrap_malloc(unsigned size) {
    const std::uintptr_t need=(std::uintptr_t(size)+8+15)&~std::uintptr_t(15);
    if (need>heapBase+heapSize-heapTop) { ++arm_heap.failed; return nullptr; }
    auto* block=reinterpret_cast<U*>(heapTop);
    heapTop+=need;
    block[0]=size;
    arm_heap.live+=size;
    arm_heap.total+=size;
    if (arm_heap.live>arm_heap.peak) arm_heap.peak=arm_heap.live;
    return block+2;
}
extern "C" void __wrap_free(void* p) {
    if (p) arm_heap.live-=static_cast<U*>(p)[-2];
}
// Objects of the probe packages (R019). The host places schema.txt at 0x60000000 as
// u32 length + text; without it the stage is skipped.
extern "C" { ObjectCounts arm_objects{}; char arm_text[256]{}; U arm_closure[2]{}; U arm_texture[3]{}; }
constexpr std::uintptr_t schemaBase=0x60000000;
static bool copyRange(void* data,U pos,Byte* out,U length) {
    std::memcpy(out,static_cast<Byte*>(data)+pos,length);
    return true;
}
extern "C" int arm_loader(const Byte* toc,Byte* archive,const Byte* globals,std::uint32_t* pixels) {
    static Decoder codec;
    static Byte header[pageSize];
    Store s{};
    static Classes classes{};
    if (!s.open(toc,849459,390163568)) return 1;
    if (!classes.resolve(globals,3485858)) return 2;
    Source src{archive,390163568,copyRange};
    Report r{};
    r.total=r.amount=986971132;
    static Byte work[configScratch];
    Source pak{reinterpret_cast<void*>(0x30000000),592471391,copyRange};
    Status cfg=readStartup(pak,codec,work,sizeof(work),r.startup,r.pakEntries);
    if (cfg!=Status::ok) return 80+int(cfg);
    if (r.pakEntries!=4633 || r.startup.count!=2 ||
        std::strcmp(r.startup.modules[0].name,"BacchusBoot") ||
        std::strcmp(r.startup.modules[1].name,"Bacchus")) return 90;
    if (boot(s,src,codec,classes,globals,3485858,r.startup,header,r.trace)!=Status::ok) return 91;
    const Trace& t=r.trace;
    if (t.stop!=Stop::missingNative || t.world!=23 || t.functions!=11 ||
        t.entry!=13 || t.callee!=6 || t.jump!=1229 || t.opcode!=0x68 ||
        std::strcmp(t.native,"/Script/Bacchus.BCS_BootFlowSubsystem.ShouldPlayBootFlow")) return 92;
    r.compressed=s.compressed;
    r.mainCount=s.count;
    r.mainBlocks=s.pages;
    for (auto& f:r.state) f=State::verified;
    for (U j=0;j<probeCount;++j) {
        Entry e{};
        U id=0;
        if (!s.lookup(sampleNames[j],id) || !s.entry(id,e)) return 10+j;
        const Status status=codec.verify(s,src,id);
        if (status!=Status::ok) return 100*unsigned(status)+j;
        const U length=e.length<pageSize ? e.length : pageSize;
        if (codec.read(s,src,id,0,header,length)!=Status::ok) return 30+j;
        if (!classes.inspect(header,length,e.length,r.summary)) return 50+j;
        ++r.checked;
    }
    if (r.summary.functions!=84 || r.summary.exports!=455 || classes.objects!=53036 ||
        r.summary.linkedRefs!=497 || r.summary.appRefs!=101 || r.summary.appPackages!=14) return 70;
    if (r.summary.scriptCount!=84 || r.summary.scriptBytes!=19782 || r.summary.nativeFlags) return 93;
    const U schemaBytes=*reinterpret_cast<const U*>(schemaBase);
    if (schemaBytes) {
        Objects objects;
        if (!objects.loadSchema(reinterpret_cast<const char*>(schemaBase+4),schemaBytes)) return 94;
        Symbols symbols{classes};
        if (!symbols.init(globals,3485858)) return 95;
        std::vector<Byte> bytes;
        std::vector<U> ids;
        U missing=0;
        std::string start=r.startup.map;
        start.resize(start.rfind('.'));
        if (closure(s,src,codec,{start,"/Game/Bacchus/Text/DA_LocalizeTextData_UI",
                    "/Game/Bacchus/Text/DA_LocalizeTextData_System"},ids,missing)!=Status::ok) return 96;
        arm_closure[0]=U(ids.size()); arm_closure[1]=missing;
        std::string self;
        std::vector<std::string> imports;
        U buttonPackage=~0u;
        for (U pass=0;pass<2;++pass) for (U id:ids) {
            Entry e{};
            if (!s.entry(id,e)) return 96;
            bytes.resize(e.length);
            if (const Status st=codec.read(s,src,id,0,bytes.data(),e.length); st!=Status::ok) {
                arm_closure[0]=id; arm_closure[1]=U(st)|(e.length<<8);
                return 97;
            }
            const bool done=pass ? objects.readObjects("",bytes.data(),e.length,symbols)
                                 : objects.addClasses("",bytes.data(),e.length,symbols);
            if (!done) return 98;
            if (!pass && packageSummary(bytes.data(),e.length,self,imports) &&
                self=="/Game/Bacchus/Art/UI/Common/Texture/title03_Button_Normal_") buttonPackage=id;
        }
        // Texture (R022): the same BC7 button as tests/check_texture.cpp, hashed.
        {
            const int button=objects.find("/Game/Bacchus/Art/UI/Common/Texture/title03_Button_Normal_","title03_Button_Normal_");
            Entry e{};
            if (button<0 || buttonPackage==~0u || !s.entry(buttonPackage,e)) return 106;
            bytes.resize(e.length);
            if (codec.read(s,src,buttonPackage,0,bytes.data(),e.length)!=Status::ok) return 106;
            std::vector<BulkEntry> bulk;
            Texture t;
            const Object& ob=objects.all[std::size_t(button)];
            if (!bulkMap(bytes.data(),e.length,bulk) || !parseTexture(bytes.data(),e.length,ob.body,ob.size,ob.tail,bulk,t) ||
                t.format!="PF_BC7" || t.mips.size()!=1) return 107;
            std::vector<Byte> rgba(std::size_t(t.width)*t.height*4);
            if (!decode(t.format,bytes.data()+t.mips[0].at,U(bulk[t.mips[0].bulk].size),t.width,t.height,rgba.data())) return 108;
            U h=2166136261u;
            for (Byte c:rgba) h=(h^c)*16777619u;
            arm_texture[0]=t.width; arm_texture[1]=t.height; arm_texture[2]=h;
        }
        // Object model (R020): the same WB_Boot tree as tests/check_data.cpp.
        const std::string boot="/Game/Bacchus/Art/UI/Boot/WB_Boot";
        const int tree=objects.find(boot,"WidgetTree");
        const Value* root=tree>=0 ? objects.property(tree,"RootWidget") : nullptr;
        if (!root || root->object<0 || objects.all[root->object].cls!="CanvasPanel") return 99;
        const Value* slots=objects.property(root->object,"Slots");
        if (!slots || slots->items.size()!=5) return 100;
        std::string names;
        for (auto& slot:slots->items) {
            const Value* content=objects.property(slot.object,"Content");
            if (!content || content->object<0) return 101;
            names+=objects.all[content->object].name+" ";
        }
        if (names!="black AA_logo Attention Fam SkipButton ") return 102;
        const Value* brush=objects.property(objects.find(boot,"AA_logo"),"Brush");
        const Value* size=brush ? brush->field("ImageSize") : nullptr;
        if (!size || size->items.size()!=2 || size->items[0].f!=1920 || size->items[1].f!=1080) return 103;
        const Value* heading=objects.property(objects.find(boot,"TextBlock_Heading"),"Text");
        if (!heading || heading->type!="DA_LocalizeTextData_UI" || heading->s!="SYS_ATTENTION_010") return 104;
        std::string english;
        if (!objects.localize(*heading,"en",english) || english.empty()) return 105;
        static_assert(sizeof(arm_text)>1,"");
        for (U c=0;c<english.size() && c+1<sizeof(arm_text);++c) arm_text[c]=english[c];
        arm_objects=objects.counts;
        r.schema=true;
        r.loaded=objects.counts;
    }
    r.phase=Phase::mounted;
    display(r,pixels,pv::Layout::abgr);
    return 0;
}

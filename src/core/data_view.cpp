#include "core/data_view.hpp"
#include "core/canvas.hpp"

namespace pv::io {
using namespace graphics;
namespace {
const char* title(Phase p) {
    switch (p) {
        case Phase::absent: return "GAME FILES NOT FOUND";
        case Phase::wrong: return "WRONG GAME VERSION";
        case Phase::hashing: return "CHECKING FILES";
        case Phase::metadata: return "READING INDEX";
        case Phase::decoding: return "LOADING PACKAGES";
        case Phase::objects: return "READING OBJECTS";
        case Phase::mounted: return "GAME START STOPPED";
        default: return "READ ERROR";
    }
}
const char* label(State s) {
    switch (s) {
        case State::absent: return "MISSING";
        case State::pending: return "WAITING";
        case State::wrongSize: return "SIZE";
        case State::changed: return "HASH";
        default: return "OK";
    }
}
}
unsigned version(const Report& r) {
    return unsigned(r.phase)*10000 + 1000*r.current + r.amount/2097152 + r.checked + 37*r.loadStep;
}
void display(const Report& r,std::uint32_t* pixels, Layout layout) {
    const bool vita = layout==Layout::abgr;
    Canvas c{pixels,width,layout};
    const bool ok=r.phase==Phase::mounted;
    const bool busy=r.phase==Phase::hashing || r.phase==Phase::metadata || r.phase==Phase::decoding ||
                    r.phase==Phase::objects;
    const auto accent = busy || ok ? cyan : orange;
    c.box(0,0,width,height,ink);
    c.box(38,33,6,27,accent);
    c.text(57,36,"PUKEYVITA",3,white);
    c.text(250,41,"IOSTORE   04",2,muted);
    c.text(708,41,"GAME DATA   1.0.2",2,muted);
    c.text(38,99,title(r.phase),4,white);
    c.box(38,155,884,5,grid);
    if (r.total && (busy || ok)) c.box(38,155,static_cast<int>(884ull*r.amount/r.total),5,accent);
    if (busy) {
        c.number(777,103,r.amount/1048576,3,cyan);
        c.text(851,109,"MIB",2,muted);
    }
    const char* names[]={"GLOBAL.UTOC","GLOBAL.UCAS","WINDOWS.UTOC","WINDOWS.UCAS","WINDOWS.PAK"};
    for (U i=0;i<fileCount;++i) {
        int y=189+int(i)*44;
        c.box(38,y,431,40,panel);
        const State state=r.state[i];
        const bool reading=r.phase==Phase::hashing && r.current==i;
        const Pixel color=reading || state==State::verified ? cyan : state==State::pending ? muted : orange;
        c.box(52,y+16,8,8,color);
        c.text(74,y+13,names[i],2,white);
        c.text(329,y+13,reading ? "READING" : label(state),2,color);
    }
    c.box(493,189,429,216,panel);
    if (ok) {
        c.text(513,207,"START MAP",2,muted);
        c.text(513,237,r.startup.map,2,white);
        c.text(513,280,"MAP FUNCTIONS",2,muted);
        c.number(811,280,r.trace.functions,2,white);
        if (r.schema) {
            c.text(513,320,"EXACT OBJECTS",2,muted);
            c.number(751,320,r.loaded.exact,2,white);
            c.text(811,320,"OF",2,muted);
            c.number(851,320,r.loaded.objects,2,white);
            c.text(513,359,"BLUEPRINT CLASSES",2,muted);
            c.number(811,359,r.loaded.classes,2,white);
        } else {
            c.text(513,320,"TYPE SCHEMA",2,muted);
            c.text(513,359,"SCHEMA.TXT NOT FOUND",2,orange);
        }
    } else if (r.phase==Phase::decoding || r.phase==Phase::objects) {
        const char* keys[]={"PAK ENTRIES","UCAS ENTRIES","KRAKEN BLOCKS","ZEN PACKAGES","FUNCTION OBJECTS","BACCHUS LINKS"};
        const U vals[]={r.pakEntries,r.mainCount,r.compressed,r.checked,r.summary.functions,r.summary.appRefs};
        for (int i=0;i<6;++i) {
            c.text(513,204+i*34,keys[i],2,muted);
            c.number(811,204+i*34,vals[i],2,white);
        }
    } else {
        c.text(513,216,"DATA FOLDER",2,muted);
        c.text(513,258,vita ? "UX0:DATA/PUKEYVITA/PAKS" : "PAKS NEAR THE EXE OR STEAM",2,white);
        c.text(513,321,busy ? "BLAKE3 CHECK" : "CHECK THESE FIVE FILES",2,accent);
        if (r.phase==Phase::error) {
            c.text(513,362,"ERROR CODE",2,orange);
            c.number(698,362,unsigned(r.error),2,orange);
        } else c.text(513,362,"DO NOT RENAME THE FILES",2,muted);
    }
    if (ok && r.trace.stop==Stop::missingNative) {
        c.text(38,420,"METHOD IS NOT IMPLEMENTED",2,orange);
        c.text(38,447,r.trace.native,2,white);
    } else c.text(38,437,ok ? "EVENT CHECKED ON ITS OWN" :
           busy ? "LOADING FROM LOCAL STORAGE" : "FILES FROM CONTENT/PAKS ARE REQUIRED",2,ok ? orange : muted);
    c.box(38,478,884,1,grid);
    if (!busy) c.text(38,499,vita ? "CROSS   RETRY" : "ENTER   RETRY",2,cyan);
    c.text(770,499,vita ? "CIRCLE  EXIT" : "ESC    EXIT",2,white);
}
}

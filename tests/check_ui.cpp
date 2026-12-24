// UMG screens of the original game drawn by the engine (R022). With the owner's Paks folder and
// schema.txt (local only, nothing written outside build/png):
//   check_ui <Paks> <schema> [language] [--dump] [--time s]          WB_Boot and WB_Title alone
//   check_ui <Paks> <schema> [language] [--dump] [--time s] --boot   the game from the Boot map
// --boot runs the start map's level script at 30 Hz and writes the viewport at fixed times; it
// checks that the flow reaches the title screen (WB_Title in the viewport). Without arguments:
// nothing to check (CTest smoke).
#include "sampler.hpp"
#include "core/audio.hpp"
#include "core/game.hpp"
#include "core/memstat.hpp"
#include "core/scene.hpp"
#include "core/watchdog.hpp"
#include "png.hpp"
#include "pseudo.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <set>

using namespace pv::io;
#define CHECK(x) do { if (!(x)) { std::printf("line %d %s\n",__LINE__,#x); return 1; } } while (0)

namespace {
void dump(const pv::ui::Widget& w,const Objects& o,int depth) {
    std::printf("%*s%s [%s/%s] %.0f,%.0f %.0fx%.0f (desired %.0fx%.0f)",depth*2,"",w.name(o).c_str(),w.cls.c_str(),
                w.native.c_str(),w.rect.x,w.rect.y,w.rect.w,w.rect.h,w.desiredW,w.desiredH);
    for (auto& [k,v]:w.values) std::printf(" %s=%s",k.c_str(),o.format(v,2).substr(0,80).c_str());
    std::printf("\n");
    if (w.tree) dump(*w.tree,o,depth+1);
    for (auto& c:w.children) dump(*c,o,depth+1);
}
}

int main(int argc,char** argv) {
    if (argc<3) return 0;
    static Mount mount;
    mount.begin(argv[1],argv[2]);
    while (mount.step()) {}
    CHECK(mount.report().phase==Phase::mounted && mount.objects());
    const std::string language=argc>3 && argv[3][0]!='-' ? argv[3] : "en";
    bool verbose=false, boot=false, memTrace=false, nullBackend=false, books=false;
    std::string watchdogDir;                  // --watchdog <dir>: hang.log/slow.log there
    std::string profileFile;                  // --profile <file>: per-stage averages/maxima (boot)
    std::string sampleFile;                   // --sample <file>: stack sampling of the profile window (Windows)
    double profileStart=0, profileEnd=1e30;   // --profile-start/--profile-end seconds
    unsigned renderEvery=0;                   // --render-every N: render every N-th boot frame
    double memEvery=5.0;                      // --mem: trace interval seconds
    double seconds=3;                         // animations and latent actions advanced to this time
    std::vector<double> keys;                 // --key t: any key pressed at t seconds (--boot)
    double swallowAt=0;
    std::vector<std::pair<double,int>> pads;   // --down t, --up t, --accept t (--boot)
    struct Tap { double at, x, y; bool press; };
    std::vector<Tap> taps;
    std::vector<std::pair<double,std::string>> actions;   // --act t <action> (--boot, R061)
    struct Stick { double at,until,lx,ly,rx,ry; };
    std::vector<Stick> sticks;                 // --stick t dur lx ly rx ry (--boot, R035)
    struct Hold { double at,until; std::string name; };
    std::vector<Hold> holds;
    struct Wheel { double at; int steps; };
    std::vector<Wheel> wheels;
    for (int a=3;a<argc;++a) {
        verbose|=!std::strcmp(argv[a],"--dump");
        boot|=!std::strcmp(argv[a],"--boot");
        memTrace|=!std::strcmp(argv[a],"--mem");
        books|=!std::strcmp(argv[a],"--books");         // at the end: all pictures of Fam for the cache
        nullBackend|=!std::strcmp(argv[a],"--null");
        if (!std::strcmp(argv[a],"--watchdog") && a+1<argc) watchdogDir=argv[++a];
        if (!std::strcmp(argv[a],"--profile") && a+1<argc) profileFile=argv[++a];
        if (!std::strcmp(argv[a],"--sample") && a+1<argc) sampleFile=argv[++a];   // stack samples of the --profile window
        if (!std::strcmp(argv[a],"--profile-start") && a+1<argc) profileStart=std::atof(argv[++a]);
        if (!std::strcmp(argv[a],"--profile-end") && a+1<argc) profileEnd=std::atof(argv[++a]);
        if (!std::strcmp(argv[a],"--render-every") && a+1<argc) renderEvery=unsigned(std::atoi(argv[++a]));
        if (!std::strcmp(argv[a],"--mem-every") && a+1<argc) memEvery=std::max(0.5,std::atof(argv[a+1]));
        if (!std::strcmp(argv[a],"--time") && a+1<argc) seconds=std::atof(argv[a+1]);
        if (!std::strcmp(argv[a],"--key") && a+1<argc) keys.push_back(std::atof(argv[a+1]));
        if (!std::strcmp(argv[a],"--swallow") && a+1<argc) swallowAt=std::atof(argv[a+1]);
        if (!std::strcmp(argv[a],"--down") && a+1<argc) pads.push_back({std::atof(argv[a+1]),1});
        if (!std::strcmp(argv[a],"--up") && a+1<argc) pads.push_back({std::atof(argv[a+1]),-1});
        if (!std::strcmp(argv[a],"--accept") && a+1<argc) pads.push_back({std::atof(argv[a+1]),0});
        // --tap t x y / --hover t x y: the pointer at canvas pixels (960x540).
        if ((!std::strcmp(argv[a],"--tap") || !std::strcmp(argv[a],"--hover")) && a+3<argc)
            taps.push_back({std::atof(argv[a+1]),std::atof(argv[a+2]),std::atof(argv[a+3]),!std::strcmp(argv[a],"--tap")});
        if (!std::strcmp(argv[a],"--act") && a+2<argc) {
            actions.push_back({std::atof(argv[a+1]),argv[a+2]});
            a+=2;
        }
        // --hold t seconds up|down|left|right: a direction kept pressed; --wheel t steps.
        if (!std::strcmp(argv[a],"--hold") && a+3<argc) {
            holds.push_back({std::atof(argv[a+1]),std::atof(argv[a+1])+std::atof(argv[a+2]),argv[a+3]});
            a+=3;
            continue;
        }
        if (!std::strcmp(argv[a],"--wheel") && a+2<argc) {
            wheels.push_back({std::atof(argv[a+1]),std::atoi(argv[a+2])});
            a+=2;
            continue;
        }
        if (!std::strcmp(argv[a],"--stick") && a+6<argc) {
            const double at=std::atof(argv[a+1]), dur=std::atof(argv[a+2]);
            sticks.push_back({at,at+dur,std::atof(argv[a+3]),std::atof(argv[a+4]),std::atof(argv[a+5]),std::atof(argv[a+6])});
            a+=6;
        }
    }
    // --pak-list <text>: files of the PAK archive containing text; --pak-cat <path>: one file.
    for (int a=3;a+1<argc;++a) {
        if (!std::strcmp(argv[a],"--pak-list")) {
            std::vector<std::string> paths;
            if (mount.pak()) mount.pak()->list(paths);
            for (auto& p:paths) if (p.find(argv[a+1])!=std::string::npos) std::printf("%s\n",p.c_str());
            return 0;
        }
        if (!std::strcmp(argv[a],"--pak-cat")) {
            std::vector<Byte> data;
            CHECK(mount.pakFile(argv[a+1],data)==Status::ok);
            std::fwrite(data.data(),1,data.size(),stdout);
            return 0;
        }
    }
    // --package <path> <file>: the bytes of a cooked package as they are (diagnostics, R088).
    for (int a=3;a+2<argc;++a) if (!std::strcmp(argv[a],"--package")) {
        std::vector<Byte> data;
        CHECK(mount.require(argv[a+1])==Status::ok && mount.packageData(argv[a+1],data)==Status::ok);
        std::FILE* f=std::fopen(argv[a+2],"wb");
        CHECK(f && std::fwrite(data.data(),1,data.size(),f)==data.size());
        std::fclose(f);
        return 0;
    }
    if (!watchdogDir.empty()) {
        const std::string sep=watchdogDir.back()=='/' || watchdogDir.back()=='\\' ? "" : "\\";
        pv::watchdog::start(watchdogDir+sep+"hang.log",watchdogDir+sep+"slow.log");
    }
    // --null: accept the command lists without rasterizing (measures the GXM-path CPU cost).
    struct NullBackend final : pv::gfx::Backend {
        bool render(const pv::gfx::Frame*,const pv::gfx::Frame&) override { return true; }
        void present() override {}
        bool overlayWanted() const override { return false; }
    } nullBackendImpl;
    if (nullBackend) pv::gfx::setBackend(&nullBackendImpl);
    if (!profileFile.empty()) pv::watchdog::profileReset();
    pv::game::Game game(mount,language);
    game.eventByConfirm=sticks.empty();
    game.mainGame.padFocus=sticks.empty();
    // --hand-limit n (diagnostics): the hand limit of the match is n instead of the level's, so
    // discarding can be reached in the first turns (R029).
    for (int a=3;a+1<argc;++a) if (!std::strcmp(argv[a],"--hand-limit"))
        game.machine.wrap(std::string("BCS_PlayerProgressSubsystem"))->values["@testHandLimit"]=pv::vm::makeInt(std::atoi(argv[a+1]));
    // --params <class package> <function>: parameters of a Blueprint function (name, flags).
    for (int a=3;a+2<argc;++a) if (!std::strcmp(argv[a],"--params")) {
        CHECK(game.machine.require(argv[a+1]));
        const std::string pkg=argv[a+1];
        const int cls=game.machine.classOf(pkg.substr(pkg.rfind('/')+1)+"_C");
        const pv::vm::Function* f=game.machine.find(cls,argv[a+2]);
        CHECK(f);
        for (auto& p:f->props) std::printf("%s flags %llx\n",p.name.c_str(),static_cast<unsigned long long>(p.flags));
        return 0;
    }
    // --code <package> [function]: pseudo-code of the package's Blueprint functions.
    // --props <package>... or --props @<file with a list>: the properties of its objects as they are stored.
    for (int a=3;a+1<argc;++a) if (!std::strcmp(argv[a],"--props")) {
        std::vector<std::string> wanted;
        if (argv[a+1][0]=='@') {
            std::ifstream in(argv[a+1]+1);
            for (std::string line;std::getline(in,line);) {
                while (!line.empty() && (line.back()=='\r' || line.back()==' ')) line.pop_back();
                if (!line.empty() && line[0]=='/') wanted.push_back(line);
            }
        } else for (int b=a+1;b<argc && argv[b][0]=='/';++b) wanted.push_back(argv[b]);
        const auto& o=game.machine.objects;
        const std::function<void(const pv::io::Value&,int)> print=[&](const pv::io::Value& v,int depth) {
            using pv::io::Kind;
            const bool real=v.kind==Kind::float32 || v.kind==Kind::float64;
            const std::string value=v.object>=0 ? o.all[std::size_t(v.object)].name : !v.s.empty() ? v.s :
                                    real ? std::to_string(v.f) : v.items.empty() ? std::to_string(v.i) : "";
            std::printf("%*s%s = %s\n",depth*2,"",v.name.empty() ? "-" : v.name.c_str(),value.c_str());
            for (const auto& item:v.items) print(item,depth+1);
        };
        for (const auto& package:wanted) {
            if (wanted.size()>1) std::printf("# %s\n",package.c_str());
            if (!game.machine.require(package)) { std::printf("not loaded %s\n",package.c_str()); CHECK(wanted.size()>1); continue; }
            for (const auto& ob:o.all) {
                if (ob.package!=package) continue;
                std::printf("%s [%s]\n",ob.name.c_str(),ob.cls.c_str());
                for (const auto& p:ob.props) print(p,1);
            }
        }
        return 0;
    }
    for (int a=3;a+1<argc;++a) if (!std::strcmp(argv[a],"--code")) {
        for (int b=a+1;b<argc && argv[b][0]=='/';++b) {
            if (!game.machine.require(argv[b])) { std::printf("not loaded %s\n",argv[b]); continue; }
            const std::string only=b+1<argc && argv[b+1][0]!='/' && argv[b+1][0]!='-' ? argv[b+1] : "";
            const auto& o=game.machine.objects;
            for (std::size_t k=0;k<o.all.size();++k)
                if (o.all[k].package==argv[b] && o.all[k].cls=="Function" && (only.empty() || o.all[k].name==only))
                    if (const pv::vm::Function* f=game.machine.load(int(k))) pvtest::Pseudo{o,*f}.print();
        }
        return 0;
    }
    // --coverage <census>: the native functions called by the game (native_census) that the machine cannot
    // run; each is called with empty arguments (R087).
    for (int a=3;a+1<argc;++a) if (!std::strcmp(argv[a],"--coverage")) {
        std::ifstream in(argv[a+1]);
        CHECK(in);
        std::string line;
        bool listed=false;
        int total=0, absent=0;
        while (std::getline(in,line)) {
            if (!line.compare(0,3,"## ")) { listed=line.find("Called native functions (")!=std::string::npos; continue; }
            const std::size_t at=line.find("/Script/");
            if (!listed || at==std::string::npos) continue;
            std::string key=line.substr(line.find('.',at)+1);
            while (!key.empty() && std::isspace(static_cast<unsigned char>(key.back()))) key.pop_back();
            const std::string name=key.substr(key.find('.')+1);
            ++total;
            auto& m=game.machine;
            if (m.natives.count(key) || m.natives.count(name)) continue;
            std::vector<pv::io::Value> values(12);
            std::vector<pv::io::Value*> args;
            for (auto& v:values) args.push_back(&v);
            pv::io::Value result;
            pv::vm::Call call{m,nullptr,args,result,name,&key};
            bool ran=false;
            try { ran=m.fallback && m.fallback(call); } catch (...) {}
            if (!ran) { ++absent; std::printf("absent %s\n",line.substr(line.find_first_not_of(' ')).c_str()); }
        }
        std::printf("coverage: %d called, %d absent\n",total,absent);
        return 0;
    }
    // --census <file with packages>: the classes of the objects of each package and how many there are.
    for (int a=3;a+1<argc;++a) if (!std::strcmp(argv[a],"--census")) {
        std::ifstream in(argv[a+1]);
        CHECK(in);
        std::string package;
        while (std::getline(in,package)) {
            while (!package.empty() && std::isspace(static_cast<unsigned char>(package.back()))) package.pop_back();
            if (package.empty() || !game.machine.require(package)) continue;
            std::map<std::string,int> count;
            for (auto& ob:game.machine.objects.all) if (ob.package==package) ++count[ob.cls];
            for (auto& c:count) std::printf("%s\t%s\t%d\n",package.c_str(),c.first.c_str(),c.second);
        }
        return 0;
    }
    // --native <package> <object> [bytes]: native tail of an export (after its properties) as hex,
    // and the package's bulk data map. --class <package> <class>: objects of a class there.
    // --texts <table package> <language index>: every key of a DA_LocalizeTextData table and its text.
    for (int a=3;a+2<argc;++a) if (!std::strcmp(argv[a],"--texts")) {
        CHECK(game.machine.require(argv[a+1]));
        const auto& o=game.machine.objects;
        const std::size_t lang=std::size_t(std::atoi(argv[a+2]));
        for (std::size_t k=0;k<o.all.size();++k) if (o.all[k].package==argv[a+1])
            for (auto& v:o.all[k].props) for (auto& e:v.items) {
                const auto* key=e.field("Key");
                const auto* texts=e.field("Texts");
                if (key && texts && lang<texts->items.size()) std::printf("%s\t%s\n",key->s.c_str(),texts->items[lang].s.c_str());
            }
        return 0;
    }
    for (int a=3;a+2<argc;++a) if (!std::strcmp(argv[a],"--native") || !std::strcmp(argv[a],"--class")) {
        // Objects of the package read inexactly are reported with the reason (diagnostics only).
        const_cast<Objects*>(mount.objects())->sink=[](void*,const char*,const char* object,const char* cls,bool exact,const char* why) {
            if (!exact) std::printf("inexact %s [%s]: %s\n",object,cls,why);
        };
        CHECK(game.machine.require(argv[a+1]));
        const auto& o=game.machine.objects;
        if (!std::strcmp(argv[a],"--class")) {
            for (std::size_t k=0;k<o.all.size();++k)
                if (o.all[k].package==argv[a+1] && (o.all[k].cls==argv[a+2] || !std::strcmp(argv[a+2],"*"))) {
                    std::printf("%zu %s [%s] outer %d%s:",k,o.all[k].name.c_str(),o.all[k].cls.c_str(),o.all[k].outer,o.all[k].exact ? "" : " (inexact)");
                    for (auto& v:o.all[k].props) std::printf(" %s=%s",v.name.c_str(),o.format(v,6).c_str());
                    std::printf("\n");
                }
            return 0;
        }
        const int id=o.find(argv[a+1],argv[a+2]);
        CHECK(id>=0);
        const auto& ob=o.all[std::size_t(id)];
        std::vector<Byte> pkg;
        CHECK(mount.packageData(ob.package,pkg)==Status::ok);
        std::vector<pv::io::BulkEntry> bulk;
        pv::io::bulkMap(pkg.data(),U(pkg.size()),bulk);
        std::printf("%s [%s] body %u size %u tail %u package %zu\n",ob.name.c_str(),ob.cls.c_str(),ob.body,ob.size,ob.tail,pkg.size());
        for (std::size_t k=0;k<bulk.size();++k)
            std::printf("bulk %zu offset %llu size %llu flags %x\n",k,static_cast<unsigned long long>(bulk[k].offset),
                        static_cast<unsigned long long>(bulk[k].size),bulk[k].flags);
        const U limit=a+3<argc ? U(std::atoi(argv[a+3])) : 1024;
        const U from=ob.tail+(a+4<argc ? U(std::atoi(argv[a+4])) : 0);
        for (U k=from;k<ob.size && k<from+limit;k+=32) {
            std::printf("%6u:",k-ob.tail);
            for (U j=k;j<k+32 && j<ob.size;++j) std::printf(" %02x",pkg[ob.body+j]);
            std::printf("\n");
        }
        return 0;
    }
    // --scene x y z yaw pitch fov out.png <package>...: CPU render of the level packages.
    for (int a=3;a+7<argc;++a) if (!std::strcmp(argv[a],"--scene")) {
        std::vector<std::string> packages;
        for (int b=a+8;b<argc && argv[b][0]=='/';++b) { CHECK(game.machine.require(argv[b])); packages.push_back(argv[b]); }
        pv::scene::Scene scene;
        scene.load(mount,packages);
        for (auto& [w,c]:scene.failures) std::printf("mesh failure %s x%d\n",w.c_str(),c);
        double lo[3]={1e30,1e30,1e30},hi[3]={-1e30,-1e30,-1e30};
        for (auto& d:scene.draws) for (int k=0;k<3;++k) { lo[k]=std::min(lo[k],d.m[9+k]); hi[k]=std::max(hi[k],d.m[9+k]); }
        std::printf("actor origins x %.0f..%.0f y %.0f..%.0f z %.0f..%.0f\n",lo[0],hi[0],lo[1],hi[1],lo[2],hi[2]);
        pv::scene::Camera cam;
        cam.x=std::atof(argv[a+1]); cam.y=std::atof(argv[a+2]); cam.z=std::atof(argv[a+3]);
        cam.yaw=std::atof(argv[a+4]); cam.pitch=std::atof(argv[a+5]); cam.fov=std::atof(argv[a+6]);
        std::vector<Byte> image(960*540*4);
        scene.render(mount,cam,image.data(),960,540);
        CHECK(pvtest::png(argv[a+7],image.data(),960,540));
        std::printf("draws %zu culled %zu meshes %zu triangles %zu wrote %s\n",scene.draws.size(),scene.culled,scene.meshes.size(),scene.triangles,argv[a+7]);
        return 0;
    }
    // --picture <folder> <texture>...: saves textures of the game as <folder>/<name>.png, without alpha.
    for (int a=3;a+2<argc;++a) if (!std::strcmp(argv[a],"--picture")) {
        for (int b=a+2;b<argc && argv[b][0]=='/';++b) {
            const std::string pkg=argv[b], name=pkg.substr(pkg.rfind('/')+1);
            CHECK(game.machine.require(pkg));
            const int texture=game.machine.objects.find(pkg,name);
            pv::io::Texture t;
            U w=0,h=0;
            std::vector<Byte> image;
            CHECK(mount.texture(texture,4096,t,w,h,image,0)==Status::ok);
            std::size_t clear=0, solid=0;
            const int corner=image.empty() ? 0 : image[3];
            for (std::size_t i=3;i<image.size();i+=4) { clear+=image[i]<8; solid+=image[i]>247; image[i]=255; }
            CHECK(pvtest::png((std::string(argv[a+1])+"/"+name+".png").c_str(),image.data(),int(w),int(h)));
            const double part=100.0/std::max<std::size_t>(1,image.size()/4);
            std::printf("%s %ux%u %s, corner alpha %d, clear %.0f%%, solid %.0f%%\n",name.c_str(),unsigned(w),unsigned(h),t.format.c_str(),corner,clear*part,solid*part);
        }
        return 0;
    }
    // --meshes <package>...: loads the packages, parses every StaticMesh (LOD 0), reports failures.
    for (int a=3;a+1<argc;++a) if (!std::strcmp(argv[a],"--meshes")) {
        for (int b=a+1;b<argc && argv[b][0]=='/';++b) CHECK(game.machine.require(argv[b]));
        const auto& o=game.machine.objects;
        std::map<std::string,int> reasons;
        int good=0,all=0;
        std::size_t vertices=0,triangles=0;
        for (std::size_t k=0;k<o.all.size();++k) {
            if (o.all[k].cls!="StaticMesh") continue;
            ++all;
            pv::io::StaticMeshData m;
            std::string why;
            if (mount.staticMesh(int(k),m,&why)!=Status::ok) {
                if (!reasons[why]++) std::printf("fail %s: %s\n",o.all[k].package.c_str(),why.c_str());
                continue;
            }
            ++good;
            vertices+=m.vertices;
            triangles+=m.indices.size()/3;
        }
        for (auto& [w,c]:reasons) std::printf("reason %s x%d\n",w.c_str(),c);
        std::printf("static meshes %d of %d, vertices %zu, triangles %zu\n",good,all,vertices,triangles);
        CHECK(good>0);
        return 0;
    }
    auto& machine=game.machine;
    auto& screen=game.screen;
    if (verbose) machine.trace=[](const std::string& s) { std::printf("vm: %s\n",s.c_str()); std::fflush(stdout); };
    std::vector<Byte> canvas(960*540*4);
    auto memSample=[&]() {
        std::vector<const Instance*> roots;
        if (game.level) roots.push_back(game.level);
        for (auto* a:game.actors) roots.push_back(a);
        for (auto* a:game.mainGame.actors) roots.push_back(a);
        pv::memstat::sampleDynamic(&machine.objects,&screen,roots.data(),int(roots.size()));
    };
    double memNext=memEvery;
    if (memTrace) { memSample(); pv::memstat::trace(0.0,true); }
#ifdef _WIN32
    pvtest::Sampler sampler;
    if (!sampleFile.empty()) sampler.start();
#endif
    if (boot) {
        CHECK(game.start());
        std::vector<double> frames={0.5,2,4,6,8,10,12.3,13.2,15,16,17,18,20,25,30,45,50,55,60};
        // --frames a,b,c: capture times instead of the default ones.
        for (int a=3;a+1<argc;++a) if (!std::strcmp(argv[a],"--frames")) {
            frames.clear();
            for (const char* s=argv[a+1];*s;) {
                char* end=nullptr;
                frames.push_back(std::strtod(s,&end));
                s=*end ? end+1 : end;
            }
        }
        std::string last;
        unsigned long long bootFrames=0;
        for (double at:frames) {
            if (at>seconds) break;
            while (game.time<at) {
                for (double k:keys) if (k>=game.time && k<game.time+1.0/30) { game.anyKey(); std::printf("key at %.2f\n",game.time); }
                // --swallow t: from t on the dialogue goes by, the soul is taken, the result stays open.
        if (swallowAt>0 && game.time>=swallowAt && !game.souls.open() && !game.gameMenu.resultOpen()) {
            swallowAt=game.time+1;
            const pv::ui::Widget* top=game.screen.topWidget();
            if (top && top->cls=="WB_Choise_C") { game.move(1); std::printf("swallow at %.2f\n",game.time); }
            game.accept();
        } else if (swallowAt>0 && game.time>=swallowAt) { std::printf("soul result at %.2f\n",game.time); swallowAt=0; }
        for (auto& [k,b]:pads) if (k>=game.time && k<game.time+1.0/30) {
                    if (b) game.move(b); else game.accept();
                    std::printf("%s at %.2f, current %s\n",b>0 ? "down" : b<0 ? "up" : "accept",game.time,
                                screen.navCurrent ? screen.navCurrent->name(machine.objects).c_str() : "none");
                }
                for (auto& [k,name]:actions) if (k>=game.time && k<game.time+1.0/30) {
                    using Act=pv::game::Game::Action;
                    bool ok=true;
                    if (name=="up") game.action(Act::Up);
                    else if (name=="down") game.action(Act::Down);
                    else if (name=="left") game.action(Act::Left);
                    else if (name=="right") game.action(Act::Right);
                    else if (name=="confirm" || name=="cross") game.action(Act::Confirm);
                    else if (name=="back" || name=="circle" || name=="cancel") game.action(Act::Back);
                    else if (name=="prev" || name=="l") game.action(Act::PrevTab);
                    else if (name=="next" || name=="r") game.action(Act::NextTab);
                    else if (name=="pause" || name=="start") game.action(Act::Pause);
                    else if (name=="skip" || name=="select") game.action(Act::Skip);
                    else if (name=="viewhand" || name=="triangle") game.action(Act::ViewHand);
                    else if (name=="viewstatus" || name=="square") game.action(Act::ViewStatus);
                    else if (name.rfind("script:",0)==0) {      // script:/Game/.../CS_Name: runs it now
                        pv::io::Value path;
                        path.s=name.substr(7);
                        path.s+="."+path.s.substr(path.s.rfind('/')+1);
                        const int script=machine.resolve(path);
                        ok=script>=0;
                        if (ok) game.chobi.start(script);
                    }
                    else ok=false;
                    if (ok) std::printf("act %s at %.2f, current %s\n",name.c_str(),game.time,
                                        screen.navCurrent ? screen.navCurrent->name(machine.objects).c_str() : "none");
                    else std::printf("act unknown %s\n",name.c_str());
                }
                for (auto& p:taps) if (p.at>=game.time && p.at<game.time+1.0/30) {
                    game.render(canvas.data(),960,540,0.5f);      // the pointer sees the last drawn frame
                    game.pointer(p.x,p.y,p.press);
                    std::printf("%s %.0f %.0f at %.2f, current %s\n",p.press ? "tap" : "hover",p.x,p.y,game.time,
                                screen.navCurrent ? screen.navCurrent->name(machine.objects).c_str() : "none");
                }
                double slx=0,sly=0,srx=0,sry=0;
                for (auto& e:sticks) if (game.time+1e-9>=e.at && game.time<e.until-1e-9) {
                    slx=e.lx; sly=e.ly; srx=e.rx; sry=e.ry;
                }
                game.stick(slx,sly,srx,sry);
                {
                    using Act=pv::game::Game::Action;
                    static const std::map<std::string,Act> directions{{"up",Act::Up},{"down",Act::Down},{"left",Act::Left},{"right",Act::Right}};
                    const Act* held=nullptr;
                    for (auto& e:holds) if (game.time+1e-9>=e.at && game.time<e.until-1e-9)
                        if (const auto it=directions.find(e.name); it!=directions.end()) held=&it->second;
                    game.hold(held,1.0/30);
                    for (auto& e:wheels) if (e.at>=game.time && e.at<game.time+1.0/30) game.wheel(e.steps);
                }
                if (!profileFile.empty()) {
                    const bool inside=game.time+1e-9>=profileStart && game.time<=profileEnd+1e-9;
                    pv::watchdog::profileSetEnabled(inside);
#ifdef _WIN32
                    if (!sampleFile.empty()) sampler.enabled=inside;
#endif
                }
                pv::audio::silentClock(1.0/30); game.update(1.0/30);
                ++bootFrames;
                if (renderEvery && bootFrames%renderEvery==0)
                    game.render(canvas.data(),960,540,0.5f);
                if (memTrace && game.time+1e-9>=memNext) {
                    memSample();
                    pv::memstat::trace(game.time,true);
                    while (memNext<=game.time) memNext+=memEvery;
                }
            }
            game.render(canvas.data(),960,540,0.5f);
            char path[96];
            std::snprintf(path,sizeof(path),"build/png/boot_%05.1f.png",at);
            CHECK(pvtest::png(path,canvas.data(),960,540));
            last.clear();
            for (auto& v:screen.viewport) last+=v.second->cls+" ";
            std::printf("t=%.1f viewport [%s] wrote %s\n",at,last.c_str(),path);
            if (memTrace) { memSample(); pv::memstat::trace(game.time,true); }
        }
        if (books) std::printf("books: %d pictures\n",game.mainGame.prepareBooks(mount));
        if (verbose) for (auto& v:screen.viewport) dump(*v.second,machine.objects,0);
        { std::set<std::string> u(screen.missing.begin(),screen.missing.end()); for (auto& m:u) std::printf("missing: %s\n",m.c_str()); }
        for (auto& [k,n]:machine.missing) std::printf("vm missing: %s x%d\n",k.c_str(),n);
        std::printf("vm: calls %u steps %u\n",machine.calls,machine.steps);
        if (memTrace) { memSample(); pv::memstat::finish(game.time); }
        if (!profileFile.empty()) pv::watchdog::profileWrite(profileFile);
#ifdef _WIN32
        if (!sampleFile.empty()) sampler.stop(sampleFile,{"pv::video::"});
#endif
        // The logo movie lasts 40.6 s: from 45 s the title must be shown.
        if (seconds>=45 && keys.empty() && taps.empty()) CHECK(last.find("WB_Title_C")!=std::string::npos);
        return 0;
    }
    for (const char* package:{"/Game/Bacchus/Art/UI/Boot/WB_Boot","/Game/Bacchus/Art/UI/Title/WB_Title"}) {
        auto root=screen.create(package);
        CHECK(root);
        screen.construct(*root);
        for (double t=0;t<seconds;t+=1.0/30) screen.tick(1.0/30);
        screen.layout(*root,1920,1080);
        screen.layout(*root,1920,1080);
        if (verbose) dump(*root,machine.objects,0);
        std::fill(canvas.begin(),canvas.end(),Byte(0));
        for (std::size_t i=3;i<canvas.size();i+=4) canvas[i]=255;
        screen.draw(*root,canvas.data(),960,540,0.5f);
        const std::string leaf=std::string(package).substr(std::string(package).rfind('/')+1);
        const std::string path="build/png/"+leaf+"_"+language+".png";
        CHECK(pvtest::png(path.c_str(),canvas.data(),960,540));
        std::printf("%s: wrote %s\n",leaf.c_str(),path.c_str());
    }
    std::set<std::string> unique(screen.missing.begin(),screen.missing.end());
    for (auto& m:unique) std::printf("missing: %s\n",m.c_str());
    for (auto& [k,n]:machine.missing) std::printf("vm missing: %s x%d\n",k.c_str(),n);
    std::printf("vm: calls %u steps %u\n",machine.calls,machine.steps);
    if (memTrace) { memSample(); pv::memstat::finish(seconds); }
    return 0;
}

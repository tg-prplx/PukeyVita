#include "core/mount.hpp"
#include "core/memstat.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <deque>
#include <functional>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <atomic>
#include <map>
#include <mutex>

#include <thread>
#include <unordered_set>
#include <sys/stat.h>
#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include "core/vitalog.hpp"
#endif

namespace pv::io {
// Fingerprints of the 1.0.2 (Steam build 27430232) installation. Only the latest build is
// supported; do not send unknown data to the legacy decoder.
namespace {
#ifdef __vita__
// Diagnostic mode (R065): existence of ux0:data/PukeyVita/perf.txt writes per-texture load
// timings to ux0:data/PukeyVita/tex.log. No effect without the file.
bool perfOnVita() {
    static const bool on=[](){ if (std::FILE* f=std::fopen("ux0:data/PukeyVita/perf.txt","rb")) { std::fclose(f); return true; } return false; }();
    return on;
}
long long perfUsVita() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}
// R076: native (packed DXT1/DXT5 -> GXM UBC) textures stay off unless explicitly requested:
// the current GXM backend still decodes packed data to RGBA8 and needs swizzled power-of-two
// UBC textures with aligned rows (R052 crash); keep the old packed path only behind the flag.
bool bcPackedEnabled() {
    static const bool on=[](){ if (std::FILE* f=std::fopen("ux0:data/PukeyVita/bcnative.txt","rb")) { std::fclose(f); return true; } return false; }();
    return on;
}
#endif
// R076: decoded RGBA textures cached on the memory card as ux0:data/PukeyVita/cache/t<blake3>.rgba.
// The key hashes the texture identity, output limit and slice; a cache hit skips both the BC
// decode and re-decoding the package that holds the texture pixels. On the PC PV_TEXCACHE=<dir>
// writes the same files with the limits of the Vita: tools/texcache.ps1 prepares them (R080).
const char* texCacheDir() {
#ifdef __vita__
    static const bool once=[](){ sceIoMkdir("ux0:data/PukeyVita/cache",0777); return true; }();
    (void)once;
    return "ux0:data/PukeyVita/cache";
#else
    static const char* dir=std::getenv("PV_TEXCACHE");
    return dir && *dir ? dir : nullptr;
#endif
}
void put32(Byte* p,U v) { p[0]=Byte(v); p[1]=Byte(v>>8); p[2]=Byte(v>>16); p[3]=Byte(v>>24); }
U get32(const Byte* p) { return U(p[0])|(U(p[1])<<8)|(U(p[2])<<16)|(U(p[3])<<24); }
int texFormatCode(const std::string& f) {
    if (f=="PF_DXT1") return 1;
    if (f=="PF_DXT5") return 2;
    if (f=="PF_BC4") return 3;
    if (f=="PF_BC5") return 4;
    if (f=="PF_BC7") return 5;
    if (f=="PF_B8G8R8A8") return 6;
    if (f=="PF_R8G8B8A8") return 7;
    if (f=="PF_G8") return 8;
    return 0;
}
const char* texFormatName(U code) {
    switch (code) {
    case 1: return "PF_DXT1";
    case 2: return "PF_DXT5";
    case 3: return "PF_BC4";
    case 4: return "PF_BC5";
    case 5: return "PF_BC7";
    case 6: return "PF_B8G8R8A8";
    case 7: return "PF_R8G8B8A8";
    case 8: return "PF_G8";
    default: return nullptr;
    }
}
std::string texCachePath(const Object& ob,U limit,U slice,bool trimmed=false) {
    std::string key="pvtex1|";
    key+=ob.package; key+='|'; key+=ob.name;
    key+='|'; key+=std::to_string(limit);
    key+='|'; key+=std::to_string(slice);
    if (trimmed) key+="|trim";
    blake3_hasher h;
    blake3_hasher_init(&h);
    blake3_hasher_update(&h,key.data(),key.size());
    Byte digest[32];
    blake3_hasher_finalize(&h,digest,sizeof(digest));
    static const char hex[]="0123456789abcdef";
    std::string path=texCacheDir();
    path+="/t";
    for (int i=0;i<16;++i) { path+=hex[digest[i]>>4]; path+=hex[digest[i]&15]; }
    path+=".rgba";
    return path;
}
// The header is checked against the size of the file, which is read in one request. Version 2 is a
// trimmed picture: 16 bytes more say where it lies in the whole one.
bool texFromFile(const std::vector<Byte>& file,Texture& t,U& outW,U& outH,std::vector<Byte>& rgba,Mount::Trim* trim=nullptr) {
    const std::size_t head=trim ? 48 : 32;
    if (file.size()<head || std::memcmp(file.data(),"PVTC",4)) return false;
    const Byte* hdr=file.data();
    const U version=get32(hdr+4), w=get32(hdr+8), h=get32(hdr+12), fw=get32(hdr+16), fh=get32(hdr+20),
            fmt=get32(hdr+24), bytes=get32(hdr+28);
    const char* name=texFormatName(fmt);
    if (version!=(trim ? 2u : 1u) || !w || !h || w>4096 || h>4096 || !fw || !fh || fw>8192 || fh>8192 || !name ||
        bytes!=U(std::uint64_t(w)*h*4u) || file.size()!=std::size_t(bytes)+head) return false;
    if (trim) {
        *trim={get32(hdr+32),get32(hdr+36),get32(hdr+40),get32(hdr+44)};
        if (trim->w>4096 || trim->h>4096 || trim->x>trim->w || trim->y>trim->h ||
            w>trim->w-trim->x || h>trim->h-trim->y) return false;
    }
    rgba.assign(file.begin()+std::ptrdiff_t(head),file.end());
    t={};
    t.format=name; t.width=fw; t.height=fh;
    outW=w; outH=h;
    return true;
}
std::vector<Byte> texToFile(const Texture& t,U w,U h,const std::vector<Byte>& rgba,const Mount::Trim* trim=nullptr) {
    const int fmt=texFormatCode(t.format);
    if (!fmt || rgba.size()!=std::size_t(w)*h*4u) return {};
    const std::size_t head=trim ? 48 : 32;
    std::vector<Byte> file(rgba.size()+head);
    Byte* hdr=file.data();
    std::memcpy(hdr,"PVTC",4);
    put32(hdr+4,trim ? 2 : 1); put32(hdr+8,w); put32(hdr+12,h); put32(hdr+16,t.width);
    put32(hdr+20,t.height); put32(hdr+24,U(fmt)); put32(hdr+28,U(rgba.size()));
    if (trim) { put32(hdr+32,trim->x); put32(hdr+36,trim->y); put32(hdr+40,trim->w); put32(hdr+44,trim->h); }
    std::memcpy(hdr+head,rgba.data(),rgba.size());
    return file;
}
// R085: the visible part of a picture with an empty edge of one texel around it. A frame of Fam
// fills a third of its canvas. Empty texels next to the figure take its colour: filtering would
// draw a dark line there otherwise.
void trimPicture(std::vector<Byte>& rgba,U& w,U& h,Mount::Trim& trim) {
    constexpr Byte seen=4;                          // of 255: less cannot be seen
    U x0=w, x1=0, y0=h, y1=0;
    for (U y=0;y<h;++y) {
        const Byte* row=rgba.data()+std::size_t(y)*w*4+3;
        U a=0;
        while (a<w && row[std::size_t(a)*4]<seen) ++a;
        if (a==w) continue;
        U b=w-1;
        while (row[std::size_t(b)*4]<seen) --b;
        x0=std::min(x0,a); x1=std::max(x1,b);
        y0=std::min(y0,y); y1=y;
    }
    trim={0,0,w,h};
    if (x0>x1 || y0>y1) { rgba.assign(4,0); w=h=1; return; }
    if (x0) --x0;
    if (y0) --y0;
    x1=std::min(w-1,x1+1); y1=std::min(h-1,y1+1);
    const U cw=x1-x0+1, ch=y1-y0+1;
    std::vector<Byte> out(std::size_t(cw)*ch*4);
    for (U y=0;y<ch;++y) {
        const Byte* row=rgba.data()+(std::size_t(y0+y)*w+x0)*4;
        Byte* to=out.data()+std::size_t(y)*cw*4;
        std::memcpy(to,row,std::size_t(cw)*4);
        for (U x=0;x<cw;++x) if (row[std::size_t(x)*4+3]<seen) {
            const Byte* best=nullptr;
            auto look=[&](const Byte* p) { if (p[3]>=seen && (!best || p[3]>best[3])) best=p; };
            const Byte* p=row+std::size_t(x)*4;
            if (x) look(p-4);
            if (x+1<cw) look(p+4);
            if (y) look(p-std::size_t(w)*4);
            if (y+1<ch) look(p+std::size_t(w)*4);
            if (best) std::memcpy(to+std::size_t(x)*4,best,3);
        }
    }
    trim.x=x0; trim.y=y0;
    rgba=std::move(out);
    w=cw; h=ch;
}
bool writeTexCache(const std::string& path,const std::vector<Byte>& file) {
    const std::string tmp=path+".tmp";
    std::FILE* f=std::fopen(tmp.c_str(),"wb");
    if (!f) return false;
    bool ok=std::fwrite(file.data(),1,file.size(),f)==file.size();
    if (std::fclose(f)!=0) ok=false;
    if (ok && std::rename(tmp.c_str(),path.c_str())==0) return true;
    std::remove(tmp.c_str());
    return false;
}
// The chosen mip as RGBA, not wider or taller than the limit.
bool reduceMip(const std::string& format,const Byte* src,U bytes,U mipW,U mipH,U limit,bool vita,
               U& width,U& height,std::vector<Byte>& rgba) {
    // R065: when the chosen mip is larger than the limit, decode block formats straight to
    // the 1/2 or 1/4 size instead of allocating the full RGBA and running halve() twice.
    U outW=mipW, outH=mipH;
    int reductions=0;
    while (outW>limit || outH>limit) { outW=(outW+1)/2; outH=(outH+1)/2; ++reductions; }
    if (reductions>=1 && reductions<=2 && outW==mipW/(1u<<reductions) && outH==mipH/(1u<<reductions)) {
        width=outW; height=outH;
        rgba.resize(std::size_t(width)*height*4);
        return decodeDownsampled(format,src,bytes,mipW,mipH,width,height,reductions,rgba.data());
    }
    // Three halvings and more: a quarter straight from the blocks, the rest by halve().
    const bool quarter=vita && reductions>2 && !(mipW&3) && !(mipH&3);
    width=quarter ? mipW/4 : mipW; height=quarter ? mipH/4 : mipH;
    rgba.resize(std::size_t(width)*height*4);
    if (!(quarter ? decodeDownsampled(format,src,bytes,mipW,mipH,width,height,2,rgba.data())
                  : decode(format,src,bytes,width,height,rgba.data()))) return false;
    while (width>limit || height>limit) halve(rgba,width,height);
    return true;
}
#ifdef __vita__
bool loadTexCache(const std::string& path,Texture& t,U& outW,U& outH,std::vector<Byte>& rgba,std::vector<Byte>& file,
                  Mount::Trim* trim=nullptr) {
    const SceUID fd=sceIoOpen(path.c_str(),SCE_O_RDONLY,0);
    if (fd<0) return false;
    const SceOff size=sceIoLseek(fd,0,SCE_SEEK_END);
    bool ok=size>32 && size<=4096*4096;
    if (ok) {
        file.resize(std::size_t(size));
        ok=sceIoPread(fd,file.data(),SceSize(size),0)==SceSSize(size);
    }
    sceIoClose(fd);
    return ok && texFromFile(file,t,outW,outH,rgba,trim);
}
// Writing and renaming a file on the memory card takes tens of milliseconds: a thread below the
// main one does it (R080). A full queue drops the file; it is written in a later session.
struct TexWrite { std::string path; std::vector<Byte> file; };
pv::SpinLock texWriteLock;
TexWrite* texWrites[32];
int texWriteCount=0;
std::size_t texWriteBytes=0;
int texWriter(SceSize,void*) {
    for (;;) {
        TexWrite* w=nullptr;
        {
            pv::SpinGuard lock(texWriteLock);
            if (texWriteCount) w=texWrites[0];
        }
        if (!w) { sceKernelDelayThread(50000); continue; }
        writeTexCache(w->path,w->file);
        pv::SpinGuard lock(texWriteLock);
        texWriteBytes-=w->file.size();
        --texWriteCount;
        for (int k=0;k<texWriteCount;++k) texWrites[k]=texWrites[k+1];
        delete w;
    }
    return 0;
}
bool saveTexCache(const std::string& path,std::vector<Byte> file) {
    if (file.empty()) return false;
    static const bool running=[](){
        const SceUID th=sceKernelCreateThread("pv_texcache",texWriter,0xB0,0x4000,0,0,nullptr);
        return th>=0 && sceKernelStartThread(th,0,nullptr)>=0;
    }();
    if (!running) return false;
    pv::SpinGuard lock(texWriteLock);
    if (texWriteCount==int(sizeof(texWrites)/sizeof(texWrites[0])) || texWriteBytes+file.size()>6u*1024*1024) return false;
    texWriteBytes+=file.size();
    texWrites[texWriteCount++]=new TexWrite{path,std::move(file)};
    return true;
}
#else
bool saveTexCache(const std::string& path,std::vector<Byte> file) { return !file.empty() && writeTexCache(path,file); }
#endif
constexpr U sizes[]={842,3485872,849459,390163568,592471391};
constexpr const char* digests[]={
    "e4b0b00403124ca923455923ee8391f3e436c9ba56f9229e3eccd515c258b2dd",
    "fb9cd33c34592ca2eb999204928d59c8a0a4762700aa8b7b689c7e6f127d5b17",
    "2ae6c0513adb4c05e21d092b810d03784f9305f418b2da1ddebb06efb973fa42",
    "4ffe362ebc4a3038e6c8623c632526535128e2371e612bea24d528c59fa76769",
    "b79f30991f41373e99dbdb8a8a52de40da56ae76c9ecbdb191d7f122ea6b931f"
};
bool matches(const blake3_hasher& h,const char* expected) {
    Byte bytes[32];
    blake3_hasher_finalize(&h,bytes,32);
    const char* alphabet="0123456789abcdef";
    for (U i=0;i<32;++i)
        if (alphabet[bytes[i]>>4]!=expected[2*i] || alphabet[bytes[i]&15]!=expected[2*i+1]) return false;
    return true;
}
bool fetch(void* f,U start,Byte* out,U length) {
    auto* file=static_cast<std::FILE*>(f);
    return !std::fseek(file,static_cast<long>(start),SEEK_SET) && std::fread(out,1,length,file)==length;
}
// Marker of the full verification (R049): header plus name, size, mtime and digest per file.
// Any mismatch or read error falls back to a full check and a rewrite.
constexpr const char* markerHeader="pukeyvita-verified 1";
bool fileInfo(const char* path,unsigned long long& size,unsigned long long& mtime) {
#ifdef _WIN32
    struct __stat64 st{};
    if (_stat64(path,&st)!=0) return false;
#else
    struct stat st{};
    if (stat(path,&st)!=0) return false;
#endif
    if (st.st_size<0 || st.st_mtime<0) return false;
    size=static_cast<unsigned long long>(st.st_size);
    mtime=static_cast<unsigned long long>(st.st_mtime);
    return true;
}
bool parseUnsigned(const char* s,unsigned long long& out) {
    if (!*s) return false;
    unsigned long long v=0;
    for (;*s;++s) {
        if (*s<'0' || *s>'9') return false;
        v=v*10+static_cast<unsigned>(*s-'0');
    }
    out=v;
    return true;
}
bool splitFields(char* line,char* fields[4]) {
    char* p=line;
    for (int i=0;i<4;++i) {
        while (*p==' ' || *p=='\t') ++p;
        if (!*p || *p=='\n' || *p=='\r') return false;
        fields[i]=p;
        while (*p && *p!=' ' && *p!='\t' && *p!='\n' && *p!='\r') ++p;
        if (*p) *p++=0;
    }
    while (*p==' ' || *p=='\t' || *p=='\n' || *p=='\r') ++p;
    return !*p;
}
bool markerMatches(const char* path,const unsigned long long mtimes[]) {
    std::FILE* f=std::fopen(path,"rb");
    if (!f) return false;
    char line[512];
    bool ok=false;
    auto readLine=[&]() {
        if (!std::fgets(line,sizeof(line),f)) return false;
        std::size_t n=std::strlen(line);
        while (n && (line[n-1]=='\n' || line[n-1]=='\r')) line[--n]=0;
        return true;
    };
    if (readLine() && !std::strcmp(line,markerHeader)) {
        ok=true;
        for (U i=0;ok && i<fileCount;++i) {
            char* fields[4]{};
            unsigned long long size=0, mtime=0;
            ok=readLine() && splitFields(line,fields) &&
               !std::strcmp(fields[0],files[i]) && parseUnsigned(fields[1],size) &&
               parseUnsigned(fields[2],mtime) && size==sizes[i] && mtime==mtimes[i] &&
               !std::strcmp(fields[3],digests[i]);
        }
        if (ok) ok=std::fgetc(f)==EOF;
    }
    std::fclose(f);
    return ok;
}
void putNumber(char*& p,unsigned long long v) {
    char tmp[24];
    int n=0;
    do { tmp[n++]=static_cast<char>('0'+v%10); v/=10; } while (v);
    while (n) *p++=tmp[--n];
}
bool writeMarker(const char* path,const unsigned long long mtimes[]) {
    char buf[2048];
    char* p=buf;
    auto put=[&](const char* s) { while (*s) *p++=*s++; };
    put(markerHeader); *p++='\n';
    for (U i=0;i<fileCount;++i) {
        put(files[i]); *p++=' ';
        putNumber(p,static_cast<unsigned long long>(sizes[i])); *p++=' ';
        putNumber(p,mtimes[i]); *p++=' ';
        put(digests[i]); *p++='\n';
    }
    std::FILE* f=std::fopen(path,"wb");
    if (!f) return false;
    const std::size_t bytes=static_cast<std::size_t>(p-buf);
    bool ok=std::fwrite(buf,1,bytes,f)==bytes;
    if (std::fclose(f)!=0) ok=false;
    return ok;
}
}
const char* const sampleNames[probeCount]={
    "Entry.umap","Boot.umap","BP_GameMode_Boot.uasset","BP_PlayerController_Boot.uasset",
    "WB_Boot.uasset","WB_Title.uasset","WB_Title_Logo.uasset","CS_Title_Continue.uasset",
    "CS_Title_NewGame.uasset","CS_Title_Settings.uasset","CS_Title_Exit.uasset",
    "LV_Sandbox_Opening_Env.umap","LV_Sandbox_Opening_Light.umap","LV_Sandbox_Opening_Prop.umap"
};

// ---- animation frames prepared ahead (R081) ----------------------------------------------
struct Mount::Ahead {
#ifdef __vita__
    using Lock=pv::SpinLock;
#else
    using Lock=std::mutex;
#endif
    enum : int { waiting, working, ready, failed };
    struct Task {
        std::atomic<int> state{waiting};
        int object=-1;
        U limit=0, slice=0, urgency=0;
        bool trimmed=false, unwanted=false;         // unwanted: deleted once the thread is done with it
        std::string cachePath;
        // R085: where a Texture2D lies is looked up by the thread too (find), from its export.
        bool find=false, array=false;
        bool big=false;                             // failed: too large to look into here, the caller does it
        U package=0, body=0, size=0, tail=0;
        Trim trim;
        Texture info;
        U chunk=0, at=0, bytes=0, mipWidth=0, mipHeight=0;
        U width=0, height=0;
        std::vector<Byte> rgba;
    };
    // Where the chosen mip of a texture lies in the archive, for all its slices.
    struct Place { bool ok=false; Texture info; U chunk=0, at=0, bytes=0, width=0, height=0, slices=0; };
    static constexpr std::size_t kMaxTasks=256;
    // What nobody waits for yet: at most so much is held ready, and so much of the heap stays free
    // (R085; the memory outside the heap was asked for before, which these pictures never use).
    static constexpr std::size_t kHeld=32u*1024*1024;
    static constexpr long long kSpare=24ll*1024*1024;
    Lock lock;                                      // of the list and of the fields before `info`
    std::vector<Task*> tasks;
    std::deque<std::function<void()>> works;        // Mount::later()
    struct Fetch {                                  // Mount::bring()
        std::string package;
        bool whole=false;
        U id=0;
        std::atomic<int> state{waiting};
        std::vector<std::string> names;
        Decoder::Pages pages;
    };
    std::unique_ptr<Fetch> parcel;
    std::function<bool(const std::string&)> known;  // loaded already
    std::map<std::tuple<U,U,U>,Place> looked;       // this thread only: by package, export and limit

    std::vector<Byte> sheet;                        // package being looked at, and its decoded pages
    std::vector<char> sheetPages;
    std::map<std::pair<int,U>,Place> places;        // main thread only
    U clock=0;
    std::atomic<bool> stop{false};
    const Store* store=nullptr;
    std::FILE* file=nullptr;
    Source source{};
    Decoder codec;
#ifdef __vita__
    SceUID thread=-1;
    static int entry(SceSize,void* arg) {
        Ahead* self=nullptr;
        std::memcpy(&self,arg,sizeof(self));
        self->run();
        return 0;
    }
    static void rest() { sceKernelDelayThread(4000); }
#else
    std::thread thread;
    static void rest() { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
#endif
    bool start(const Store& archive,const std::string& path,U size) {
        store=&archive;
        codec.own=true;
        file=std::fopen(path.c_str(),"rb");
        if (!file) return false;
#ifdef __vita__
        std::setvbuf(file,nullptr,_IONBF,0);
#endif
        source={file,size,fetch};
#ifdef __vita__
        // Below the main thread; the console gives it another core while that one is busy.
        thread=sceKernelCreateThread("pv_ahead",entry,0xB0,0x40000,0,0,nullptr);
        void* self=this;
        return thread>=0 && sceKernelStartThread(thread,sizeof(self),&self)>=0;
#else
        thread=std::thread([this] { run(); });
        return true;
#endif
    }
    ~Ahead() {
        stop=true;
#ifdef __vita__
        if (thread>=0) { sceKernelWaitThreadEnd(thread,nullptr,nullptr); sceKernelDeleteThread(thread); }
#else
        if (thread.joinable()) thread.join();
#endif
        for (Task* k:tasks) delete k;

        if (file) std::fclose(file);
    }
    U bring(U package,U from,U to) {                // as Mount::decodePages()
        const U size=U(sheet.size());
        if (to>size) return 0;
        const U first=from/pageSize, last=to ? (to-1)/pageSize : 0, count=U(sheetPages.size());
        for (U k=first;k<=last;++k) if (!sheetPages[k]) {
            const U start=k*pageSize;
            if (codec.read(*store,source,package,start,sheet.data()+start,std::min(size-start,pageSize),false)!=Status::ok) return 0;
            sheetPages[k]=1;
        }
        U ready=last+1;
        while (ready<count && sheetPages[ready]) ++ready;
        return std::min(size,ready*pageSize);
    }
    bool find(Task& k) {
        if (k.array) {
            const auto it=looked.find(std::make_tuple(k.package,k.body,k.limit));
            if (it!=looked.end()) return place(k,it->second);
        }
        Entry entry{};
        if (!store->entry(k.package,entry) || entry.length<64) return false;
        if (k.array && entry.length>6u*1024*1024) { k.big=true; return false; }
        sheet.resize(entry.length);
        sheetPages.assign((entry.length+pageSize-1)/pageSize,0);
        const std::function<U(U,U)> need=[&](U from,U to) { return bring(k.package,from,to); };
        if (!need(0,64)) return false;
        const U head=get32(sheet.data()+4);
        if (head>entry.length || !need(0,head)) return false;
        std::vector<BulkEntry> bulk;
        if (!bulkMap(sheet.data(),entry.length,bulk) ||
            !parseTexture(sheet.data(),entry.length,k.body,k.size,k.tail,bulk,k.info,nullptr,k.array,&need) ||
            k.info.mips.empty() || !decodable(k.info.format)) return false;
        const auto& mips=k.info.mips;
        std::size_t pick=0;
        while (pick+1<mips.size() && (mips[pick].width>k.limit || mips[pick].height>k.limit)) ++pick;
        const BulkEntry& b=bulk[mips[pick].bulk];
        k.mipWidth=mips[pick].width; k.mipHeight=mips[pick].height;
        k.bytes=mipBytes(k.info.format,k.mipWidth,k.mipHeight);
        k.chunk=k.package;
        k.at=b.inlined() ? mips[pick].at : U(b.offset);
        if (k.array) {
            Place& p=looked[std::make_tuple(k.package,k.body,k.limit)];
            p.slices=std::max<U>(1,mips[pick].depth);
            p.info=k.info; p.chunk=k.chunk; p.at=k.at; p.bytes=k.bytes; p.width=k.mipWidth; p.height=k.mipHeight;
            p.ok=k.bytes && b.size>=std::uint64_t(k.bytes)*p.slices &&
                 (b.inlined() || store->sibling(k.package,b.chunkType(),p.chunk));
            return place(k,p);
        }
        return k.bytes && b.size>=k.bytes && (b.inlined() || store->sibling(k.package,b.chunkType(),k.chunk));
    }
    static bool place(Task& k,const Place& p) {
        if (!p.ok || k.slice>=p.slices) return false;
        k.info=p.info; k.chunk=p.chunk; k.at=p.at+p.bytes*k.slice; k.bytes=p.bytes;
        k.mipWidth=p.width; k.mipHeight=p.height;
        return true;
    }
    bool bring(Fetch& f) {
        constexpr std::size_t kMost=160;            // pages, ten megabytes
        if (heapShort()) return false;
        std::vector<U> ids;
        U missing=0;
        codec.rawEntry=~0u;                         // what it holds now was not recorded
        codec.record=&f.pages;
        bool ok=true;
        if (f.whole) ids.push_back(f.id);
        else {
            const std::function<void(U,const std::string&)> note=[&](U,const std::string& name) { f.names.push_back(name); };
            ok=closure(*store,source,codec,{f.package},ids,missing,&known,nullptr,&note)==Status::ok && !ids.empty();
        }
        for (std::size_t n=0;ok && n<ids.size() && f.pages.size()<kMost;++n) {
            Entry e{};
            Byte head[8];
            if (!store->entry(ids[n],e) || e.length<64 || codec.read(*store,source,ids[n],0,head,8,false)!=Status::ok) continue;
            // The header and the properties behind it; small packages are taken whole.
            const U all=(e.length+pageSize-1)/pageSize, most=f.whole || all<=4 ? all : std::min(all,get32(head+4)/pageSize+2);
            for (U k=1;k<most && f.pages.size()<kMost;++k)
                if (!f.pages.count({ids[n],k}) && codec.read(*store,source,ids[n],k*pageSize,head,1,false)!=Status::ok) break;
        }
        codec.record=nullptr;
        return ok;
    }
    bool prepare(Task& k,std::vector<Byte>& packed,std::vector<Byte>& out) {
        out.clear();
#ifdef __vita__
        if (loadTexCache(k.cachePath,k.info,k.width,k.height,k.rgba,packed,k.trimmed ? &k.trim : nullptr)) return true;
#endif
        if (k.find && !find(k)) return false;
        packed.resize(k.bytes);
        if (codec.read(*store,source,k.chunk,k.at,packed.data(),k.bytes,false)!=Status::ok) return false;
        if (!reduceMip(k.info.format,packed.data(),k.bytes,k.mipWidth,k.mipHeight,k.limit,!k.cachePath.empty(),
                       k.width,k.height,k.rgba)) return false;
        if (k.trimmed) trimPicture(k.rgba,k.width,k.height,k.trim);
        if (!k.cachePath.empty()) out=texToFile(k.info,k.width,k.height,k.rgba,k.trimmed ? &k.trim : nullptr);
        return true;
    }

    void run() {
        std::vector<Byte> packed, out;
        int later=0;                                // rests before the next thing nobody waits for
        while (!stop) {
            Task* k=nullptr;
            Fetch* wanted=nullptr;
            std::function<void()> job;
            if (later) --later;
            {
                std::lock_guard<Lock> guard(lock);
                std::size_t held=0;
                for (Task* t:tasks) {
                    if (t->state==ready) held+=t->rgba.size();
                    if (t->state==waiting && (!k || t->urgency>k->urgency)) k=t;
                }
                if (k && !k->urgency && (later || held>kHeld)) k=nullptr;
                if (parcel && parcel->state==waiting && !(k && k->urgency)) { wanted=parcel.get(); wanted->state=working; k=nullptr; }
                else if (k) k->state=working;
                else if (!works.empty()) { job=std::move(works.front()); works.pop_front(); }
            }
            if (wanted) {
                const int state=bring(*wanted) ? ready : failed;
                std::lock_guard<Lock> guard(lock);
                wanted->state=state;                // the main thread may take it now
                continue;
            }
            if (job) {
                if (!heapShort()) job();
                continue;
            }
            if (k && !k->urgency && heapShort()) {
                std::lock_guard<Lock> guard(lock);
                k->state=waiting;
                later=250;
                continue;
            }
            if (!k) {
                if (!sheet.empty() || packed.capacity()) for (std::vector<Byte>* v:{&sheet,&packed,&out}) std::vector<Byte>().swap(*v);
                rest();
                continue;
            }
            const std::string path=k->cachePath;
            const int state=prepare(*k,packed,out) ? ready : failed;
            {
                std::lock_guard<Lock> guard(lock);
                if (k->unwanted) { tasks.erase(std::find(tasks.begin(),tasks.end(),k)); delete k; }
                else k->state=state;                // the main thread may delete it now
            }
            if (!out.empty()) writeTexCache(path,out);
        }
    }
    static bool heapShort() { const long long left=pv::memstat::freeHeap(); return left>=0 && left<kSpare; }
};
bool Mount::aheadPossible() {
#ifdef __vita__
    return true;
#else
    static const bool on=[] { const char* v=std::getenv("PV_TEXAHEAD"); return v && *v=='1'; }();
    return on;
#endif
}
bool Mount::aheadReady() {
    if (!aheadPossible() || !loader) return false;
    if (!ahead) {
        ahead=new Ahead;
        ahead->known=[this](const std::string& name) {
            std::lock_guard<Ahead::Lock> guard(ahead->lock);
            return packageIds.count(name)!=0;
        };
        if (!ahead->start(main,mainPath,sources[3].size)) ahead->stop=true;
    }
    return !ahead->stop;
}
int Mount::bring(const std::string& package,std::vector<std::string>& names,bool whole) {
    if (!aheadReady()) return -1;
    std::unique_ptr<Ahead::Fetch> done;
    {
        std::lock_guard<Ahead::Lock> guard(ahead->lock);
        auto& f=ahead->parcel;
        if (f && f->state==Ahead::working) return 0;
        if (f && f->package==package && f->whole==whole) {
            if (f->state==Ahead::waiting) return 0;
            done=std::move(f);
        }
    }
    if (done) {
        if (done->state!=Ahead::ready) return -1;
        given=std::move(done->pages);
        decoder.given=&given;
        names=std::move(done->names);
        return 1;
    }
    auto next=std::make_unique<Ahead::Fetch>();
    next->package=package;
    next->whole=whole;
    if (whole) {
        const auto it=packageIds.find(package);
        if (it==packageIds.end()) return -1;
        next->id=it->second;
    }
    std::lock_guard<Ahead::Lock> guard(ahead->lock);
    ahead->parcel=std::move(next);
    return 0;
}
void Mount::bringDone() {
    decoder.given=nullptr;
    given.clear();
}
void Mount::later(std::function<void()> job) {
    if (!aheadPossible() || !loader) { job(); return; }
    if (!aheadReady()) return;
    std::lock_guard<Ahead::Lock> guard(ahead->lock);
    ahead->works.push_back(std::move(job));
}
bool Mount::textureAhead(int object,U limit,U slice,bool urgent,bool trimmed) {
    if (!aheadPossible() || !loader || object<0 || std::size_t(object)>=loader->all.size()) return false;
    if (texCacheDir() && limit>512 && !trimmed) limit=512;
    if (!aheadReady()) return false;
    bool big=false;
    {
        std::lock_guard<Ahead::Lock> guard(ahead->lock);
        for (std::size_t n=0;n<ahead->tasks.size();++n) {
            Ahead::Task* k=ahead->tasks[n];
            if (k->object!=object || k->slice!=slice || k->limit!=limit || k->trimmed!=trimmed) continue;
            if (k->state==Ahead::failed && k->big) {
                big=true;
                delete k;
                ahead->tasks.erase(ahead->tasks.begin()+std::ptrdiff_t(n));
                break;
            }
            if (k->state==Ahead::failed) return false;
            k->unwanted=false;
            if (urgent) k->urgency=++ahead->clock;
            return true;
        }
        if (ahead->tasks.size()>=Ahead::kMaxTasks) {
            // Prepared long ago and never drawn: the oldest one makes room for a frame on the screen.
            std::size_t victim=ahead->tasks.size();
            for (std::size_t k=0;urgent && k<ahead->tasks.size();++k)
                if (ahead->tasks[k]->state==Ahead::ready) { victim=k; break; }
            if (victim==ahead->tasks.size()) return urgent;
            delete ahead->tasks[victim];
            ahead->tasks.erase(ahead->tasks.begin()+std::ptrdiff_t(victim));
        }
    }
    const Object& ob=loader->all[std::size_t(object)];
    // R092: of an animation too the thread itself looks where it lies, and only when its frames are
    // not on the card yet. The largest packages stay with the main thread, in its cache.
    const bool array=ob.cls=="Texture2DArray";
    if (ob.cls=="Texture2D" || (array && !big && !ahead->places.count({object,limit}))) {
        const auto known=packageIds.find(ob.package);
        if ((slice && !array) || known==packageIds.end()) return false;
        auto* k=new Ahead::Task;
        k->object=object; k->limit=limit; k->slice=slice; k->trimmed=trimmed;
        k->find=true; k->array=array;
        k->package=known->second; k->body=ob.body; k->size=ob.size; k->tail=ob.tail;
        if (texCacheDir()) k->cachePath=texCachePath(ob,limit,slice,trimmed);
        std::lock_guard<Ahead::Lock> guard(ahead->lock);
        if (urgent) k->urgency=++ahead->clock;
        ahead->tasks.push_back(k);
        return true;
    }
    Ahead::Place& place=ahead->places[{object,limit}];
    if (!place.slices) {
        place.slices=1;
        U id=0;
        PkgEntry* lazy=nullptr;
        const std::vector<Byte>* pkg=packageParts(ob.package,lazy,&id);
        std::vector<BulkEntry> bulk;
        const NeedBytes need=[&](U from,U to) { return lazy ? decodePages(*lazy,from,to) : U(pkg->size()); };
        if (pkg && bulkMap(pkg->data(),U(pkg->size()),bulk) &&
            parseTexture(pkg->data(),U(pkg->size()),ob.body,ob.size,ob.tail,bulk,place.info,nullptr,ob.cls=="Texture2DArray",&need) &&
            !place.info.mips.empty() && decodable(place.info.format)) {
            const auto& mips=place.info.mips;
            std::size_t pick=0;
            while (pick+1<mips.size() && (mips[pick].width>limit || mips[pick].height>limit)) ++pick;
            const BulkEntry& b=bulk[mips[pick].bulk];
            place.width=mips[pick].width; place.height=mips[pick].height;
            place.bytes=mipBytes(place.info.format,place.width,place.height);
            place.slices=std::max<U>(1,mips[pick].depth);
            place.chunk=id;
            place.at=b.inlined() ? mips[pick].at : U(b.offset);
            place.ok=place.bytes && b.size>=std::uint64_t(place.bytes)*place.slices &&
                     (b.inlined() || main.sibling(id,b.chunkType(),place.chunk));
        }
        // Tens of megabytes that only this thread's reader needs from now on.
        if (lazy && lazy->data.size()>4u*1024u*1024u) packageDrop(std::size_t(lazy-pkgCache.data()));
    }
    if (!place.ok || slice>=place.slices) return false;
    auto* k=new Ahead::Task;
    k->object=object; k->limit=limit; k->slice=slice; k->trimmed=trimmed;
    if (texCacheDir()) k->cachePath=texCachePath(ob,limit,slice,trimmed);
    k->info=place.info;
    k->chunk=place.chunk; k->at=place.at+place.bytes*slice; k->bytes=place.bytes;
    k->mipWidth=place.width; k->mipHeight=place.height;
    std::lock_guard<Ahead::Lock> guard(ahead->lock);
    if (urgent) k->urgency=++ahead->clock;
    ahead->tasks.push_back(k);
    return true;
}
void Mount::textureForget(int object,U limit) {
    if (!ahead) return;
    if (texCacheDir() && limit>512) limit=512;
    std::lock_guard<Ahead::Lock> guard(ahead->lock);
    for (std::size_t k=0;k<ahead->tasks.size();++k) {
        Ahead::Task* x=ahead->tasks[k];
        if (x->object!=object || x->limit!=limit || x->slice || x->trimmed) continue;
        if (x->state==Ahead::working) { x->unwanted=true; continue; }
        delete x;
        ahead->tasks.erase(ahead->tasks.begin()+std::ptrdiff_t(k--));
    }
}

int Mount::textureTake(int object,U limit,U slice,Texture& t,U& width,U& height,std::vector<Byte>& rgba,Trim* trim,bool wanted) {
    if (!ahead) return -1;
    if (texCacheDir() && limit>512 && !trim) limit=512;
    Ahead::Task* found=nullptr;
    {
        std::lock_guard<Ahead::Lock> guard(ahead->lock);
        for (std::size_t k=0;k<ahead->tasks.size();++k) {
            Ahead::Task* x=ahead->tasks[k];
            if (x->object!=object || x->slice!=slice || x->limit!=limit || x->trimmed!=(trim!=nullptr)) continue;
            const int state=x->state;
            if (state==Ahead::failed) return -1;                // stays in the list: not tried again, but if big
            if (state!=Ahead::ready) { if (wanted) x->urgency=++ahead->clock; return 0; }
            found=x;
            ahead->tasks.erase(ahead->tasks.begin()+std::ptrdiff_t(k));
            break;
        }
    }
    if (!found) return -1;
    t=std::move(found->info);
    width=found->width; height=found->height;
    if (trim) *trim=found->trim;
    rgba=std::move(found->rgba);
    delete found;
    pv::memstat::trackVector(rgba.data(),pv::memstat::Cat::textures,rgba.capacity(),1,"ahead");
    statTexBytes+=rgba.size();
    return 1;
}

Mount::~Mount() { close(); }
void Mount::close() {
    delete ahead;
    ahead=nullptr;
    for (auto& f:handles) { if (f) std::fclose(f); f=nullptr; }
    for (auto& s:sources) s={};
    pkgCache.clear(); pkgAt.clear(); pkgCacheBytes=0; pkgScratch.clear();
    bringDone();
    decoder.clear();
    statPackages=statPkgBytes=statHeaderHits=0;
    statTexDecoded=statTexHits=statTexWrites=statTexBytes=0;
    pv::memstat::untrack(globalTable);
    pv::memstat::untrack(mainTable);
    main={}; global={};
}
Mount::Stats Mount::stats() const {
    Stats out;
    out.packages=statPackages;
    out.pkgDecodedBytes=statPkgBytes;
    out.pages=decoder.pagesDecoded;
    out.krakenPages=decoder.pagesKraken;
    out.rawPages=decoder.pagesRaw;
    out.pageCacheHits=decoder.pagesCached;
    out.headerCacheHits=statHeaderHits;
    out.bytesStored=decoder.bytesStored;
    out.bytesRaw=decoder.bytesRaw;
    out.cachedBytes=decoder.cachedBytes;
    out.texturesDecoded=statTexDecoded;
    out.textureCacheHits=statTexHits;
    out.textureCacheWrites=statTexWrites;
    out.textureBytes=statTexBytes;
    return out;
}
void Mount::resetCounters() {
    statPackages=statPkgBytes=statHeaderHits=0;
    statTexDecoded=statTexHits=statTexWrites=statTexBytes=0;
    decoder.resetStats();
}
void Mount::logStats(const char* tag) const {
#ifdef __vita__
    if (!perfOnVita()) return;
    if (std::FILE* f=std::fopen("ux0:data/PukeyVita/tex.log","ab")) {
        const Stats s=stats();
        std::fprintf(f,"stats %s packages=%llu pkgKB=%llu pages=%llu kraken=%llu rawPages=%llu pageCacheHits=%llu headerCacheHits=%llu storedKB=%llu rawKB=%llu cachedKB=%llu texDecoded=%llu texCached=%llu texWrites=%llu texKB=%llu\n",
                     tag ? tag : "", s.packages, s.pkgDecodedBytes/1024, s.pages, s.krakenPages, s.rawPages,
                     s.pageCacheHits, s.headerCacheHits, s.bytesStored/1024, s.bytesRaw/1024, s.cachedBytes/1024,
                     s.texturesDecoded, s.textureCacheHits, s.textureCacheWrites, s.textureBytes/1024);
        std::fclose(f);
    }
#else
    (void)tag;
#endif
}
bool Mount::fail(Status error) {
    if (info.phase==Phase::hashing && !markerPath.empty()) std::remove(markerPath.c_str());
    info.phase=Phase::error;
    info.error=error;
    close();
    return false;
}
void Mount::begin(const char* root,const char* schema,const char* marker) {
    close();
    info={};
    position=0;
    schemaPath=schema ? schema : "";
    markerPath=marker ? marker : "";
    loader.reset();
    scriptObjects.reset();
    scriptBytes=0;
    info.phase=Phase::hashing;
    char paths[fileCount][1024]{};
    bool markerInfoOk=true;
    for (U i=0;i<fileCount;++i) {
        const int n=root ? std::snprintf(paths[i],sizeof(paths[i]),"%s/%s",root,files[i]) : -1;
        if (n>0 && n<int(sizeof(paths[i]))) handles[i]=std::fopen(paths[i],"rb");
        auto* f=handles[i];
        if (!f) { info.phase=Phase::absent; continue; }
#ifdef __vita__
        // The stdio buffer of newlib has 1 KB and splits every read into such requests: a page of
        // 64 KB took up to 64 of them (R080). Without a buffer fread() asks the card once.
        std::setvbuf(f,nullptr,_IONBF,0);
#endif
        if (std::fseek(f,0,SEEK_END) || std::ftell(f)!=static_cast<long>(sizes[i]) ||
            std::fseek(f,0,SEEK_SET)) {
            info.state[i]=State::wrongSize;
            info.phase=Phase::wrong;
            continue;
        }
        sources[i]={f,sizes[i],fetch};
        if (i==3) mainPath=paths[i];
        info.state[i]=State::pending;
        info.total+=sizes[i];
        if (!markerPath.empty()) {
            unsigned long long size=0, mtime=0;
            if (fileInfo(paths[i],size,mtime) && size==sizes[i]) mtimes[i]=mtime;
            else markerInfoOk=false;
        }
    }
    if (info.phase!=Phase::hashing) {
        if (!markerPath.empty()) std::remove(markerPath.c_str());
        close();
        return;
    }
    if (!markerPath.empty() && markerInfoOk && markerMatches(markerPath.c_str(),mtimes)) {
        // The hashing phase also fills the two utoc tables; read them without hashing.
        if (std::fread(globalTable,1,sizes[0],handles[0])==sizes[0] &&
            std::fread(mainTable,1,sizes[2],handles[2])==sizes[2]) {
            for (U i=0;i<fileCount;++i) info.state[i]=State::verified;
            info.verify=Verify::marker;
            info.amount=info.total;
            info.current=fileCount;
            info.phase=Phase::metadata;
            return;
        }
        bool rewind=true;
        for (U i=0;i<fileCount;++i) if (std::fseek(handles[i],0,SEEK_SET)) rewind=false;
        if (!rewind) { fail(Status::readError); return; }
    }
    blake3_hasher_init(&hash);
}

bool Mount::step() {
    if (info.phase==Phase::hashing) {
        const U i=info.current;
        for (unsigned j=0;j<16 && position<sizes[i];++j) {
            U n=std::min(pageSize,sizes[i]-position);
            Byte* dst=i==0 ? globalTable+position : i==2 ? mainTable+position : decoder.packed;
            if (std::fread(dst,1,n,handles[i])!=n) return fail(Status::readError);
            blake3_hasher_update(&hash,dst,n);
            position+=n;
            info.amount+=n;
        }
        if (position==sizes[i]) {
            if (!matches(hash,digests[i])) {
                info.state[i]=State::changed;
                info.phase=Phase::wrong;
                if (!markerPath.empty()) std::remove(markerPath.c_str());
                close();
                return false;
            }
            info.state[i]=State::verified;
            if (++info.current==fileCount) {
                if (!markerPath.empty()) writeMarker(markerPath.c_str(),mtimes);
                info.phase=Phase::metadata;
            }
            position=0;
            blake3_hasher_init(&hash);
        }
        return true;
    }
    if (info.phase==Phase::metadata) {
        if (!global.open(globalTable,sizes[0],sizes[1]) || !main.open(mainTable,sizes[2],sizes[3]))
            return fail(Status::badIndex);
        pv::memstat::track(globalTable,pv::memstat::Cat::paks,sizeof(globalTable),0,"index");
        pv::memstat::track(mainTable,pv::memstat::Cat::paks,sizeof(mainTable),0,"index");
        info.mainCount=main.count;
        info.mainBlocks=main.pages;
        info.compressed=main.compressed;
        const Status result=decoder.verify(global,sources[1],0);
        if (result!=Status::ok) return fail(result);
        Entry entry{};
        if (!global.entry(0,entry) || entry.kind!=5 || entry.length>4*1024*1024) return fail(Status::badIndex);
        std::unique_ptr<Byte[]> table(new(std::nothrow) Byte[entry.length]);
        if (!table) return fail(Status::readError);
        const Status cfg=readStartup(sources[4],decoder,table.get(),entry.length,info.startup,info.pakEntries);
        if (cfg!=Status::ok) return fail(cfg);
        if (decoder.read(global,sources[1],0,0,table.get(),entry.length)!=Status::ok) return fail(Status::readError);
        if (!classes.resolve(table.get(),entry.length)) return fail(Status::badIndex);
        scriptBytes=entry.length;
        info.objects=classes.objects;
        const Status outcome=boot(main,sources[3],decoder,classes,table.get(),entry.length,
                                  info.startup,header,info.trace);
        if (outcome!=Status::ok) return fail(outcome);
        scriptObjects=std::move(table);
        pv::memstat::track(scriptObjects.get(),pv::memstat::Cat::paks,scriptBytes,0,"script_objects");
        info.phase=Phase::decoding;
        return true;
    }
    if (info.phase==Phase::decoding) {
        U index=0;
        if (!main.lookup(sampleNames[info.checked],index)) return fail(Status::badIndex);
        const Status result=decoder.verify(main,sources[3],index);
        if (result!=Status::ok) return fail(result);
        Entry entry{};
        if (!main.entry(index,entry) || entry.kind!=1) return fail(Status::badIndex);
        const U n=std::min(pageSize,entry.length);
        const U before=info.summary.appRefs;
        if (decoder.read(main,sources[3],index,0,header,n)!=Status::ok ||
            !classes.inspect(header,n,entry.length,info.summary)) return fail(Status::badIndex);
        info.moduleImports[info.checked]=info.summary.appRefs-before;
        if (++info.checked==probeCount) {
            info.phase=schemaPath.empty() ? Phase::mounted : Phase::objects;
            return info.phase==Phase::objects;
        }
        return true;
    }
    if (info.phase==Phase::objects) return loadObjects();
    return false;
}
// Hard package closure (R021): starting from roots, follow the ImportedPackageNames of each
// package summary. A package is found by its file name and confirmed by the package name in
// its own summary, because the same file name exists in several folders.
namespace {
bool header(const Store& store,const Source& src,Decoder& codec,U id,std::vector<Byte>& out) {
    Entry e{};
    if (!store.entry(id,e) || e.length<64) return false;
    Byte head[8];
    if (codec.read(store,src,id,0,head,8)!=Status::ok) return false;
    const U size=head[4]|(U(head[5])<<8)|(U(head[6])<<16)|(U(head[7])<<24);
    if (size<64 || size>e.length) return false;
    out.resize(size);
    return codec.read(store,src,id,0,out.data(),size)==Status::ok;
}
}
Status closure(const Store& store,const Source& src,Decoder& codec,std::vector<std::string> queue,
               std::vector<U>& ids,U& missing,const std::function<bool(const std::string&)>* known,
               std::unordered_map<U,std::vector<Byte>>* headers,
               const std::function<void(U,const std::string&)>* onFound) {
    ids.clear();
    missing=0;
    std::vector<Byte> head;
    std::string self;
    std::vector<std::string> imports;
    std::unordered_set<std::string> queued(queue.begin(),queue.end());
    for (std::size_t q=0;q<queue.size();++q) {
        const std::string path=queue[q];
        if (path.compare(0,6,"/Game/")) continue;          // /Script and engine plugins are native
        if (known && (*known)(path)) continue;           // loaded with its own closure
        const std::string leaf=path.substr(path.rfind('/')+1);
        U found=~0u;
        for (const char* ext:{".uasset",".umap",""}) {
            U list[16], n=0;
            if (!store.candidates((leaf+ext).c_str(),list,16,n,!*ext)) continue;
            for (U k=0;k<n && found==~0u;++k)
                if (header(store,src,codec,list[k],head) && packageSummary(head.data(),U(head.size()),self,imports) &&
                    self==path) { found=list[k]; if (onFound) (*onFound)(found,path); }
            if (found!=~0u) break;
        }
        if (found==~0u) { ++missing; if (std::getenv("PV_CLOSURE")) std::fprintf(stderr,"missing %s\n",path.c_str()); continue; }
        ids.push_back(found);
        if (headers && headers->find(found)==headers->end()) (*headers)[found]=head;
        for (auto& name:imports)
            if (queued.insert(name).second) queue.push_back(name);
    }
    return Status::ok;
}// One step per call: the schema and the closure of the start map plus the menu text tables,
// then pass 1 (Blueprint classes) and pass 2 (objects), one package per step. Failing to read
// an object is counted, not fatal.
bool Mount::loadObjects() {
    if (!info.loadStep) {
        std::FILE* f=std::fopen(schemaPath.c_str(),"rb");
        std::string text;
        if (f) {
            char chunk[16384];
            for (std::size_t n;(n=std::fread(chunk,1,sizeof(chunk),f))>0;) text.append(chunk,n);
            std::fclose(f);
        }
        loader.reset(new(std::nothrow) Objects);
        if (!f || !loader || !loader->loadSchema(text.data(),text.size())) {
            loader.reset();
            info.phase=Phase::mounted;
            return false;
        }
        info.schema=true;
        std::string start=info.startup.map;
        start.resize(start.rfind('.'));
        const Status s=closure(main,sources[3],decoder,{start,"/Game/Bacchus/Text/DA_LocalizeTextData_UI",
                               "/Game/Bacchus/Text/DA_LocalizeTextData_System"},packages,info.missingPackages);
        if (s!=Status::ok) return fail(s);
        info.closure=U(packages.size());
        ++info.loadStep;
        return true;
    }
    Symbols symbols{classes};
    if (!symbols.init(scriptObjects.get(),scriptBytes)) return fail(Status::badIndex);
    const U k=info.loadStep-1, count=U(packages.size()), which=k%count;
    Entry entry{};
    if (!main.entry(packages[which],entry)) return fail(Status::badIndex);
    work.resize(entry.length);
    pv::memstat::trackVector(work.data(),pv::memstat::Cat::paks,work.capacity(),0,"work");
    const Status s=decoder.read(main,sources[3],packages[which],0,work.data(),entry.length,false);
    if (s!=Status::ok) return fail(s);
    const bool ok=k<count ? loader->addClasses("",work.data(),U(work.size()),symbols)
                          : loader->readObjects("",work.data(),U(work.size()),symbols);
    if (!ok) return fail(Status::script);
    if (k<count) {
        std::string self;
        std::vector<std::string> imports;
        if (packageSummary(work.data(),U(work.size()),self,imports)) packageIds[self]=packages[which];
    }
    info.loaded=loader->counts;
    if (++info.loadStep<=2*count) return true;
    work.clear();
    work.shrink_to_fit();
    info.phase=Phase::mounted;
    return false;
}
Status Mount::require(const std::string& package,U* added) {
    if (added) *added=0;
    if (!loader || info.phase!=Phase::mounted) return Status::badIndex;
    if (packageIds.count(package)) return Status::ok;
    std::vector<U> ids;
    U missing=0;
    Status s=Status::ok;
    std::unordered_map<U,std::vector<Byte>> headers;
    {
        pv::watchdog::Scope reqScope("req/closure");
        // The page with the header is decoded now; a package of one page is then complete, and
        // both passes below take it from the cache (R078: every such page was decoded twice).
        const std::function<void(U,const std::string&)> keep=[&](U id,const std::string&) {
            Entry e{};
            if (decoder.rawStore!=&main || decoder.rawEntry!=id || decoder.rawPage!=0 || packageKnown(id) ||
                !main.entry(id,e) || e.length>pageSize) return;
            if (PkgEntry* slot=packageSlot(id,e.length)) {
                std::memcpy(slot->data.data(),decoder.raw,e.length);
                slot->pages.clear();
                statPkgBytes+=e.length;
            }
        };
        const std::function<bool(const std::string&)> known=[&](const std::string& name) { return packageIds.count(name)!=0; };
        s=closure(main,sources[3],decoder,{package},ids,missing,&known,&headers,&keep);
    }
    if (s!=Status::ok) return s;
    Symbols symbols{classes};
    if (!symbols.init(scriptObjects.get(),scriptBytes)) return Status::badIndex;
    std::vector<U> fresh;
    std::vector<Byte> headerBuf;
    for (U id:ids) {
        // R067: most packages define no Blueprint class and pass 1 only needs their summary and
        // export map, which live in the package header: read just that (usually one 64 KB page)
        // and decode/read the whole package once, in the second pass. Packages with classes
        // still decode fully here (the class bodies follow the header) via the cache.
        const std::vector<Byte>* full=nullptr;
        const Byte* data=nullptr;
        U size=0;
        bool headerOnly=false;
        // R076: the closure already decoded this package header to read its summary and
        // imports; reuse those bytes instead of decoding/decompressing the first page again.
        auto cached=headers.find(id);
        if (cached!=headers.end() && cached->second.size()>=64) {
            ++statHeaderHits;
            const U headerSize=U(cached->second.size());
            if (headerSize<=4u*1024u*1024u) {
                const int state=packageClassState(cached->second.data(),headerSize,symbols);
                if (state==0) { data=cached->second.data(); size=headerSize; headerOnly=true; }
            }
        } else {
            Byte head[8]={};
            const Status hs=decoder.read(main,sources[3],id,0,head,8);
            if (hs!=Status::ok) return hs;
            const U headerSize=U(head[4])|(U(head[5])<<8)|(U(head[6])<<16)|(U(head[7])<<24);
            if (headerSize>=64 && headerSize<=4u*1024u*1024u) {
                headerBuf.resize(headerSize);
                const Status hr=decoder.read(main,sources[3],id,0,headerBuf.data(),headerSize);
                if (hr!=Status::ok) return hr;
                const int state=packageClassState(headerBuf.data(),headerSize,symbols);
                if (state==0) { data=headerBuf.data(); size=headerSize; headerOnly=true; }
            }
        }
        if (!headerOnly) {
            full=packageById(id,&s);
            if (!full) return s;
            data=full->data(); size=U(full->size());
        }
        std::string self;
        std::vector<std::string> imports;
        {
            pv::watchdog::Scope reqScope("req/summary");
            if (!packageSummary(data,size,self,imports) || packageIds.count(self)) continue;
        }
        {
            pv::watchdog::Scope reqScope("req/classes");
            if (!loader->addClasses("",data,size,symbols)) return Status::script;
        }
        if (ahead) {
            std::lock_guard<Ahead::Lock> guard(ahead->lock);
            packageIds[self]=id;
        } else packageIds[self]=id;
        fresh.push_back(id);
    }
    // Second pass in reverse order so the most recently decoded packages (still in the LRU) hit.
    for (std::size_t k=fresh.size();k-->0;) {
        const U id=fresh[k];
        if (PkgEntry* lazy=packageLazy(id,&s)) {
            // Only the pages with the properties: most of a texture or sound package is bulk data.
            const NeedBytes need=[&](U from,U to) { return decodePages(*lazy,from,to,&s); };
            pv::watchdog::Scope reqScope("req/objects");
            if (!loader->readObjects("",lazy->data.data(),U(lazy->data.size()),symbols,&need)) return Status::script;
            if (s!=Status::ok) return s;
            continue;
        }
        if (s!=Status::ok) return s;
        const std::vector<Byte>* data=packageById(id,&s);
        if (!data) return s;
        pv::watchdog::Scope reqScope("req/objects");
        if (!loader->readObjects("",data->data(),U(data->size()),symbols)) return Status::script;
    }
    packages.insert(packages.end(),fresh.begin(),fresh.end());
    info.loaded=loader->counts;
    info.missingPackages+=missing;
    statPackages+=fresh.size();
    if (added) *added=U(fresh.size());
    return Status::ok;
}
Status Mount::load(const char* name,std::vector<Byte>& out) {
    U id=0;
    Entry entry{};
    if (!main.lookup(name,id) || !main.entry(id,entry) || entry.kind!=1) return Status::badIndex;
    out.resize(entry.length);
    pv::memstat::trackVector(out.data(),pv::memstat::Cat::paks,out.capacity(),0,"package");
    return decoder.read(main,sources[3],id,0,out.data(),entry.length,false);
}
Status Mount::package(const char* name,std::vector<Byte>& out) {
    if (info.phase!=Phase::mounted) return Status::badIndex;
    return load(name,out);
}

Status Mount::read(const char* name,U start,Byte* dst,U length) {
    U id=0;
    if (info.phase!=Phase::mounted || !main.lookup(name,id)) return Status::badIndex;
    return decoder.read(main,sources[3],id,start,dst,length);
}
Status Mount::checkAll(U& passed) {
    passed=0;
    if (info.phase!=Phase::mounted) return Status::badIndex;
    for (;passed<main.count;++passed) {
        const Status status=decoder.verify(main,sources[3],passed);
        if (status!=Status::ok) return status;
    }
    return Status::ok;
}
// Decoded package cache: R067 replaces the one-entry R065 cache (only <=3 MB) with an LRU
// bounded by bytes; large entries (> budget) are decoded into one scratch buffer and not kept.
namespace { constexpr std::size_t pkgCacheBudget=28u*1024u*1024u; }
Mount::PkgEntry* Mount::packageKnown(U id) {
    if (id>=pkgAt.size() || pkgAt[id]<0) return nullptr;
    PkgEntry& e=pkgCache[std::size_t(pkgAt[id])];
    e.used=++pkgClock;
    return &e;
}
void Mount::packageDrop(std::size_t at) {       // the last entry takes its place
    pkgCacheBytes-=pkgCache[at].data.size();
    pkgAt[pkgCache[at].id]=-1;
    if (at+1!=pkgCache.size()) {
        pkgCache[at]=std::move(pkgCache.back());
        pkgAt[pkgCache[at].id]=int(at);
    }
    pkgCache.pop_back();
}
Mount::PkgEntry* Mount::packageSlot(U id,U length) {
    if (length>pkgCacheBudget) return nullptr;
    while (!pkgCache.empty() && pkgCacheBytes+length>pkgCacheBudget) {
        // R067: prefer evicting small entries; large texture packages (T2DA_Number is
        // 13 MB and its slices are used through the whole match) would otherwise be
        // evicted by the stream of small scene-texture packages between board frames.
        std::size_t victim=pkgCache.size();
        for (std::size_t k=0;k<pkgCache.size();++k) {
            if (pkgCache[k].data.size()>4u*1024u*1024u) continue;
            if (victim==pkgCache.size() || pkgCache[k].used<pkgCache[victim].used) victim=k;
        }
        if (victim==pkgCache.size())
            for (std::size_t k=0;k<pkgCache.size();++k)
                if (victim==pkgCache.size() || pkgCache[k].used<pkgCache[victim].used) victim=k;
        packageDrop(victim);
    }
    if (pkgAt.size()<main.count) pkgAt.assign(main.count,-1);
    pkgAt[id]=int(pkgCache.size());
    pkgCache.push_back({});
    PkgEntry& e=pkgCache.back();
    e.id=id;
    e.used=++pkgClock;
    e.data.resize(length);
    e.pages.assign((length+pageSize-1)/pageSize,0);
    pkgCacheBytes+=length;
    return &e;
}
// Decodes the missing pages of [from,to). A run of missing pages is read in one call.
U Mount::decodePages(PkgEntry& e,U from,U to,Status* status) {
    const U size=U(e.data.size());
    if (e.pages.empty()) return size;
    if (to>size) return 0;
    const U first=from/pageSize, last=to ? (to-1)/pageSize : 0, count=U(e.pages.size());
    for (U k=first;k<=last;) {
        if (e.pages[k]) { ++k; continue; }
        U end=k;
        while (end<=last && !e.pages[end]) ++end;
        const U start=k*pageSize, bytes=std::min(size,end*pageSize)-start;
        pv::watchdog::Scope decodeScope("pkg/decode");
        const Status s=decoder.read(main,sources[3],e.id,start,e.data.data()+start,bytes,false);
        if (s!=Status::ok) { if (status) *status=s; return 0; }
        statPkgBytes+=bytes;
        for (;k<end;++k) e.pages[k]=1;
    }
    U ready=last+1;
    while (ready<count && e.pages[ready]) ++ready;
    return std::min(size,ready*pageSize);
}
const std::vector<Byte>* Mount::packageById(U id,Status* status) {
    if (status) *status=Status::ok;
    PkgEntry* e=packageKnown(id);
    if (!e) {
        Entry entry{};
        if (!main.entry(id,entry)) { if (status) *status=Status::badIndex; return nullptr; }
        e=packageSlot(id,entry.length);
        if (!e) {                               // larger than the whole cache
            pkgScratch.resize(entry.length);
            pv::watchdog::Scope decodeScope("pkg/decode");
            const Status s=decoder.read(main,sources[3],id,0,pkgScratch.data(),entry.length,false);
            if (s!=Status::ok) { if (status) *status=s; return nullptr; }
            statPkgBytes+=entry.length;
            return &pkgScratch;
        }
    }
    if (!e->pages.empty()) {
        if (!e->data.empty() && !decodePages(*e,0,U(e->data.size()),status)) {
            // Incomplete bytes must not be found by the next call.
            packageDrop(std::size_t(e-pkgCache.data()));
            return nullptr;
        }
        e->pages.clear();
    }
    return &e->data;
}
Mount::PkgEntry* Mount::packageLazy(U id,Status* status) {
    if (status) *status=Status::ok;
    PkgEntry* e=packageKnown(id);
    if (!e) {
        Entry entry{};
        if (!main.entry(id,entry)) { if (status) *status=Status::badIndex; return nullptr; }
        e=packageSlot(id,entry.length);
    }
    if (!e || e->pages.empty() || e->data.size()<64) return e;
    const Byte* d=e->data.data();
    if (!decodePages(*e,0,64,status)) return nullptr;
    const U headerSize=U(d[4])|(U(d[5])<<8)|(U(d[6])<<16)|(U(d[7])<<24);
    if (headerSize<=e->data.size() && !decodePages(*e,0,headerSize,status)) return nullptr;
    return e;
}
const std::vector<Byte>* Mount::packageRef(const std::string& path,U* entryId,Status* status) {
    auto it=packageIds.find(path);
    if (it==packageIds.end()) { if (status) *status=Status::badIndex; return nullptr; }
    if (entryId) *entryId=it->second;
    return packageById(it->second,status);
}
// Bytes of a package of which only the header is sure to be decoded: `lazy` is set while pages
// are missing and decodePages() brings them.
const std::vector<Byte>* Mount::packageParts(const std::string& path,PkgEntry*& lazy,U* entryId,Status* status) {
    lazy=nullptr;
    auto it=packageIds.find(path);
    if (it==packageIds.end()) { if (status) *status=Status::badIndex; return nullptr; }
    if (entryId) *entryId=it->second;
    Status s=Status::ok;
    if (PkgEntry* e=packageLazy(it->second,&s)) {
        if (!e->pages.empty()) lazy=e;
        return &e->data;
    }
    if (s!=Status::ok) { if (status) *status=s; return nullptr; }
    return packageById(it->second,status);              // larger than the cache
}
// Package of a loaded object by its path (R022). Returns a copy for callers that keep it
// (VM function bytecode); mount-internal readers use packageRef() to avoid the copy.
Status Mount::packageData(const std::string& path,std::vector<Byte>& out,U* entryId) {
    Status s=Status::ok;
    const std::vector<Byte>* data=packageRef(path,entryId,&s);
    if (!data) return s;
    out=*data;
    pv::memstat::trackVector(out.data(),pv::memstat::Cat::paks,out.capacity(),0,"package");
    return Status::ok;
}
// RGBA8 pixels of a loaded Texture2D object: the largest mip not wider or taller than limit,
// halved on the CPU when the texture has no such mip.
Status Mount::texture(int object,U limit,Texture& t,U& width,U& height,std::vector<Byte>& rgba,U slice,Trim* trim) {
    if (!loader || object<0 || std::size_t(object)>=loader->all.size()) return Status::badIndex;
    // PS Vita screen is 960x544: cap decoded UI textures at 512 px (4x less RGBA for
    // single-mip 1024 textures) unless a smaller limit was requested.
    const bool vitaCache=texCacheDir()!=nullptr;
    if (vitaCache && limit>512 && !trim) limit=512;
    const Object& ob=loader->all[std::size_t(object)];
    const std::string cachePath=vitaCache ? texCachePath(ob,limit,slice,trim!=nullptr) : std::string();
#ifdef __vita__
    const bool perf=perfOnVita();
    const int perfT0=perf?int(perfUsVita()):0;
    int perfT1=perfT0,perfT2=perfT0;
    // R076: serve the decoded RGBA from the memory-card cache before touching the package.
    static std::vector<Byte> cacheFile;             // main thread only
    if (loadTexCache(cachePath,t,width,height,rgba,cacheFile,trim)) {
        pv::memstat::trackVector(rgba.data(),pv::memstat::Cat::textures,rgba.capacity(),1,ob.package.c_str());
        ++statTexHits; statTexBytes+=rgba.size();
        if (perf) {
            const int t3=int(perfUsVita());
            if (std::FILE* f=std::fopen("ux0:data/PukeyVita/tex.log","ab")) {
                std::fprintf(f,"texcache obj=%d cls=%s fmt=%s %ux%u pkg=0 read=0 dec=0 total=%u %s\n",
                             object,ob.cls.c_str(),t.format.c_str(),width,height,unsigned(t3-perfT0),ob.name.c_str());
                std::fclose(f);
            }
        }
        return Status::ok;
    }
#endif
    U id=0;
    Status s=Status::ok;
    // R080: only the pages with the header, the mip table and the chosen mip are decoded.
    PkgEntry* lazy=nullptr;
    const std::vector<Byte>* pkgPtr=packageParts(ob.package,lazy,&id,&s);
    if (!pkgPtr) return s;
    const std::vector<Byte>& pkg=*pkgPtr;
#ifdef __vita__
    if (perf) perfT1=int(perfUsVita());
#endif
    const NeedBytes need=[&](U from,U to) { return lazy ? decodePages(*lazy,from,to,&s) : U(pkg.size()); };
    std::vector<BulkEntry> bulk;
    if (!bulkMap(pkg.data(),U(pkg.size()),bulk) ||
        !parseTexture(pkg.data(),U(pkg.size()),ob.body,ob.size,ob.tail,bulk,t,nullptr,ob.cls=="Texture2DArray",&need) || t.mips.empty() ||
        !decodable(t.format)) return s!=Status::ok ? s : Status::script;
    std::size_t pick=0;
    while (pick+1<t.mips.size() && (t.mips[pick].width>limit || t.mips[pick].height>limit)) ++pick;
    const TextureMip& mip=t.mips[pick];
    const BulkEntry& b=bulk[mip.bulk];
    // A Texture2DArray mip holds its slices one after another (FTexture2DMipMap SizeZ).
    const U bytes=mipBytes(t.format,mip.width,mip.height);
    if (slice>=std::max<U>(1,mip.depth) || b.size<std::uint64_t(bytes)*(slice+1)) return Status::script;
    const U skip=bytes*slice;
    std::vector<Byte> payload;
    const Byte* src=nullptr;
    if (b.inlined()) {
        if (!need(mip.at+skip,mip.at+skip+bytes)) return s;
        src=pkg.data()+mip.at+skip;
    } else {
        U chunk=0;
        Entry e{};
        if (!main.sibling(id,b.chunkType(),chunk) || !main.entry(chunk,e) || b.offset+skip>e.length ||
            bytes>e.length-b.offset-skip) return Status::badIndex;
        payload.resize(bytes);
        pv::memstat::trackVector(payload.data(),pv::memstat::Cat::paks,payload.capacity(),0,"bulk");
        s=decoder.read(main,sources[3],chunk,U(b.offset+skip),payload.data(),bytes);
        if (s!=Status::ok) return s;
        src=payload.data();
    }
#ifdef __vita__
    if (perf) perfT2=int(perfUsVita());
    // R076: the packed UBC path is behind ux0:data/PukeyVita/bcnative.txt (default off).
    // Default: decode BC to RGBA8 here (respecting limit), store it in the memory-card cache
    // and hand plain RGBA rows to the GXM backend.
    const U packFmt = t.format=="PF_DXT1" ? 1u : t.format=="PF_DXT5" ? 3u : 0u;
    const U packedBytes = bcPackedEnabled() && !trim ? packedTextureBytes(packFmt,mip.width,mip.height) : 0u;
    if (packedBytes) {
        U tw=mip.width, th=mip.height;
        while (tw>limit || th>limit) { tw=(tw+1)/2; th=(th+1)/2; }
        const std::uint64_t rgbaBytes=std::uint64_t(tw)*th*4;
        if (mip.width<=4096 && mip.height<=4096 && packedBytes+16ull<=rgbaBytes) {
            width=mip.width; height=mip.height;
            rgba.resize(std::size_t(16)+packedBytes);
            writePackedTextureHeader(rgba.data(),packFmt,width,height);
            std::memcpy(rgba.data()+16,src,packedBytes);
            pv::memstat::trackVector(rgba.data(),pv::memstat::Cat::textures,rgba.capacity(),1,ob.package.c_str());
            if (perf) {
                const int t3=int(perfUsVita());
                if (std::FILE* f=std::fopen("ux0:data/PukeyVita/tex.log","ab")) {
                    std::fprintf(f,"packed obj=%d cls=%s fmt=%s %ux%u pkg=%u read=%u dec=%u total=%u %s\n",
                                 object,ob.cls.c_str(),t.format.c_str(),mip.width,mip.height,
                                 unsigned(perfT1-perfT0),unsigned(perfT2-perfT1),unsigned(t3-perfT2),
                                 unsigned(t3-perfT0),ob.name.c_str());
                    std::fclose(f);
                }
            }
            return Status::ok;
        }
    }
#endif
    if (!reduceMip(t.format,src,bytes,mip.width,mip.height,limit,vitaCache,width,height,rgba)) return Status::script;
    if (trim) trimPicture(rgba,width,height,*trim);
    pv::memstat::trackVector(rgba.data(),pv::memstat::Cat::textures,rgba.capacity(),1,ob.package.c_str());
    ++statTexDecoded;
    statTexBytes+=rgba.size();
    if (vitaCache && saveTexCache(cachePath,texToFile(t,width,height,rgba,trim))) ++statTexWrites;
#ifdef __vita__
    if (perf) {
        const int t3=int(perfUsVita());
        if (std::FILE* f=std::fopen("ux0:data/PukeyVita/tex.log","ab")) {
            std::fprintf(f,"rgba obj=%d cls=%s fmt=%s %ux%u->%ux%u pkg=%u read=%u dec=%u total=%u %s\n",
                         object,ob.cls.c_str(),t.format.c_str(),mip.width,mip.height,unsigned(width),
                         unsigned(height),unsigned(perfT1-perfT0),unsigned(perfT2-perfT1),
                         unsigned(t3-perfT2),unsigned(t3-perfT0),ob.name.c_str());
            std::fclose(f);
        }
    }
#endif
    return Status::ok;
}
U Mount::textureSlices(int object) {
    if (!loader || object<0 || std::size_t(object)>=loader->all.size()) return 0;
    const Object& ob=loader->all[std::size_t(object)];
    PkgEntry* lazy=nullptr;
    const std::vector<Byte>* pkgPtr=packageParts(ob.package,lazy);
    if (!pkgPtr) return 0;
    const std::vector<Byte>& pkg=*pkgPtr;
    const NeedBytes need=[&](U from,U to) { return lazy ? decodePages(*lazy,from,to) : U(pkg.size()); };
    std::vector<BulkEntry> bulk;
    Texture t;
    if (!bulkMap(pkg.data(),U(pkg.size()),bulk) || !parseTexture(pkg.data(),U(pkg.size()),ob.body,ob.size,ob.tail,bulk,t,nullptr,ob.cls=="Texture2DArray",&need) || t.mips.empty()) return 0;
    return std::max<U>(1,std::max(t.slices,t.mips[0].depth));
}
Status Mount::staticMesh(int object,StaticMeshData& out,std::string* why) {
    if (!loader || object<0 || std::size_t(object)>=loader->all.size()) return Status::badIndex;
    const Object& ob=loader->all[std::size_t(object)];
    Status cacheStatus=Status::ok;
    const std::vector<Byte>* pkgPtr=packageRef(ob.package,nullptr,&cacheStatus);
    if (!pkgPtr) return cacheStatus;
    const std::vector<Byte>& pkg=*pkgPtr;
    return parseStaticMesh(pkg.data(),U(pkg.size()),ob.body,ob.size,ob.tail,out,why) ? Status::ok : Status::script;
}
const Pak* Mount::pak() {
    if (info.phase!=Phase::mounted) return nullptr;
    if (!archiveOpen) archiveOpen=archive.open(sources[4]);
    return archiveOpen ? &archive : nullptr;
}
Status Mount::pakFile(const std::string& path,std::vector<Byte>& out) {
    PakFile file;
    const Pak* p=pak();
    if (!p || !p->find(path,file)) return Status::badIndex;
    const Status s=p->read(file,decoder,out);
    if (s==Status::ok) pv::memstat::trackVector(out.data(),pv::memstat::Cat::paks,out.capacity(),0,"pak_file");
    return s;
}

}
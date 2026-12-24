// export_audio <Paks> <out dir>: writes every SoundWave of the owner's copy (Content/Bacchus/Audio) as
// a .ueba file that ffmpeg's binka demuxer reads (R038, DECISIONS 99): the asset's own 28-byte ABEU
// (UEBA) header with the seek table count cleared, then the Bink Audio packets of all SEEK chunks of
// its stream (.ubulk, chunk type 2) without their SEEK headers. manifest.tsv lists
// path, channels, rate and samples. Read only; the output is game data and stays outside Git.
#include "core/iostore.hpp"
#include "core/mount.hpp"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

using namespace pv::io;
namespace {
U le32(const Byte* p) { return p[0]|(U(p[1])<<8)|(U(p[2])<<16)|(U(p[3])<<24); }
U le16(const Byte* p) { return p[0]|(U(p[1])<<8); }
bool fetch(void* f,U start,Byte* out,U n) {
    auto* file=static_cast<std::FILE*>(f);
    return !_fseeki64(file,start,SEEK_SET) && std::fread(out,1,n,file)==n;
}
bool readFile(const std::string& path,std::vector<Byte>& out) {
    std::FILE* f=std::fopen(path.c_str(),"rb");
    if (!f) return false;
    _fseeki64(f,0,SEEK_END);
    const long long n=_ftelli64(f);
    _fseeki64(f,0,SEEK_SET);
    out.resize(n>0 ? std::size_t(n) : 0);
    const bool ok=n>=0 && (out.empty() || std::fread(out.data(),1,out.size(),f)==out.size());
    std::fclose(f);
    return ok;
}
struct Archive {
    std::vector<Byte> toc;
    std::FILE* data=nullptr;
    Source src{};
    Store store{};
    ~Archive() { if (data) std::fclose(data); }
    bool open(const std::string& root) {
        if (!readFile(root+"/"+files[2],toc)) return false;
        data=std::fopen((root+"/"+files[3]).c_str(),"rb");
        if (!data) return false;
        _fseeki64(data,0,SEEK_END);
        src={data,U(_ftelli64(data)),fetch};
        return store.open(toc.data(),U(toc.size()),src.size);
    }
};
// Directory index of the .utoc: path -> entry id (layout as in src/core/iostore.cpp).
struct PathEntry { std::string path; U id; };
bool directory(const std::vector<Byte>& toc,std::vector<PathEntry>& paths) {
    const U count=le32(toc.data()+24), pages=le32(toc.data()+28), methods=le32(toc.data()+36), dsize=le32(toc.data()+48);
    const U table=144+22*count+4*(le32(toc.data()+84)+le32(toc.data()+96));
    const Byte* d=toc.data()+table+12*pages+32*methods;
    U pos=0;
    auto str=[&](std::string& s)->bool {
        if (pos+4>dsize) return false;
        const U raw=le32(d+pos);
        pos+=4;
        s.clear();
        if (raw>=0x80000000u) {
            const U units=0u-raw;
            if (pos+units*2>dsize) return false;
            for (U i=0;i<units;++i) { const U c=le16(d+pos+2*i); if (c) s+=c<128 ? char(c) : '?'; }
            pos+=units*2;
            return true;
        }
        if (pos+raw>dsize) return false;
        s.assign(reinterpret_cast<const char*>(d+pos),raw);
        pos+=raw;
        while (!s.empty() && s.back()=='\0') s.pop_back();
        return true;
    };
    std::string mount;
    if (!str(mount) || pos+4>dsize) return false;
    const U ndirs=le32(d+pos); pos+=4;
    const Byte* dirs=d+pos; pos+=ndirs*16;
    const U nfiles=le32(d+pos); pos+=4;
    const Byte* recs=d+pos; pos+=nfiles*12;
    const U nnames=le32(d+pos); pos+=4;
    std::vector<std::string> names(nnames);
    for (auto& n:names) if (!str(n)) return false;
    auto walk=[&](auto&& self,U di,const std::string& prefix)->void {
        const Byte* r=dirs+di*16;
        const U ni=le32(r), child=le32(r+4), file=le32(r+12);
        std::string cur=prefix;
        if (ni!=0xffffffffu && ni<names.size()) { if (!cur.empty()) cur+="/"; cur+=names[ni]; }
        for (U fi=file;fi!=0xffffffffu && fi<nfiles;fi=le32(recs+fi*12+4)) {
            const U nameIdx=le32(recs+fi*12);
            if (nameIdx<names.size()) paths.push_back({cur+"/"+names[nameIdx],le32(recs+fi*12+8)});
        }
        for (U ci=child;ci!=0xffffffffu && ci<ndirs;ci=le32(dirs+ci*16+8)) self(self,ci,cur);
    };
    walk(walk,0,"");
    return true;
}
// Packets of the SEEK chunks of a stream, appended to out: each chunk is "SEEK", 3 bytes, u32 start
// sample, u32 n, n x u16, then n packets 99 99 <u16 size> (or 99 99 ff ff <u16 size> <u16 samples>).
// Packets stop once they cover the asset's TotalSamples: some streams (SE/Footstep_Outside) hold the
// whole packet sequence twice. A packet decodes to 480/960/1920 samples by rate (ffmpeg binka.c), or
// to the samples of its escape header.
bool packets(const std::vector<Byte>& s,std::vector<Byte>& out,U& count,U rate,U total) {
    const U frame=rate<22050 ? 480 : rate<44100 ? 960 : 1920;
    std::uint64_t covered=0;
    std::size_t p=0;
    while (p<s.size() && covered<total) {
        if (p+15>s.size() || std::memcmp(s.data()+p,"SEEK",4)) return false;
        const U n=le32(s.data()+p+11);
        p+=15+2*std::size_t(n);
        for (U i=0;i<n && covered<total;++i) {
            if (p+4>s.size() || le16(s.data()+p)!=0x9999) return false;
            std::size_t size=le16(s.data()+p+2), head=4;
            U samples=frame;
            if (size==0xffff) {
                if (p+8>s.size()) return false;
                size=le16(s.data()+p+4);
                samples=le16(s.data()+p+6);
                head=8;
            }
            covered+=samples;
            if (p+head+size>s.size()) return false;
            out.insert(out.end(),s.begin()+std::ptrdiff_t(p),s.begin()+std::ptrdiff_t(p+head+size));
            p+=head+size;
            ++count;
        }
    }
    return true;
}
}

int main(int argc,char** argv) {
    if (argc<3) { std::puts("usage: export_audio <Paks> <out dir>"); return 0; }
    Archive main;
    std::vector<PathEntry> paths;
    if (!main.open(argv[1]) || !directory(main.toc,paths)) { std::fprintf(stderr,"cannot open the IoStore in %s\n",argv[1]); return 1; }
    const std::filesystem::path out=std::filesystem::u8path(argv[2]);
    std::filesystem::create_directories(out);
    std::FILE* manifest=std::fopen((out/"manifest.tsv").string().c_str(),"wb");
    if (!manifest) return 1;
    std::fprintf(manifest,"path\tchannels\trate\tsamples\tpackets\n");
    static Decoder codec;
    const std::string prefix="PUKEY_GODDESS_SHOT_TRICK/Content/";
    const std::string audio=prefix+"Bacchus/Audio/";
    U written=0, failed=0;
    for (const auto& pe:paths) {
        if (pe.path.compare(0,audio.size(),audio) || pe.path.size()<7 || pe.path.compare(pe.path.size()-7,7,".uasset")) continue;
        Entry e{};
        if (!main.store.entry(pe.id,e)) continue;
        std::vector<Byte> pkg(e.length);
        if (codec.read(main.store,main.src,pe.id,0,pkg.data(),e.length)!=Status::ok) { ++failed; continue; }
        const Byte* ab=nullptr;
        for (std::size_t i=0;i+28<=pkg.size();++i)
            if (!std::memcmp(pkg.data()+i,"ABEU",4) && pkg[i+4]==1) { ab=pkg.data()+i; break; }
        if (!ab) continue;   // SoundCue, SoundClass and other audio assets
        const std::string rel=pe.path.substr(prefix.size(),pe.path.size()-prefix.size()-7);
        U chunk=0;
        Entry ce{};
        std::vector<Byte> stream;
        if (!main.store.sibling(pe.id,2,chunk) || !main.store.entry(chunk,ce) ||
            (stream.resize(ce.length),codec.read(main.store,main.src,chunk,0,stream.data(),ce.length))!=Status::ok) {
            std::fprintf(stderr,"no stream: %s\n",rel.c_str()); ++failed; continue;
        }
        std::vector<Byte> file(ab,ab+28);
        file[24]=file[25]=0;   // no seek table follows the header
        U count=0;
        if (!packets(stream,file,count,le32(ab+8),le32(ab+12))) { std::fprintf(stderr,"bad stream: %s\n",rel.c_str()); ++failed; continue; }
        const std::filesystem::path dst=out/std::filesystem::u8path(rel+".ueba");
        std::filesystem::create_directories(dst.parent_path());
        std::FILE* f=std::fopen(dst.string().c_str(),"wb");
        if (!f || std::fwrite(file.data(),1,file.size(),f)!=file.size()) { if (f) std::fclose(f); ++failed; continue; }
        std::fclose(f);
        std::fprintf(manifest,"%s\t%u\t%u\t%u\t%u\n",rel.c_str(),U(ab[5]),le32(ab+8),le32(ab+12),count);
        ++written;
    }
    std::fclose(manifest);
    std::printf("exported %u SoundWave streams, %u failed -> %s\n",written,failed,argv[2]);
    return failed ? 1 : 0;
}

#include "core/pak.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cstring>

namespace pv::io {
namespace {
U le32(const Byte* p) { return p[0]|(U(p[1])<<8)|(U(p[2])<<16)|(U(p[3])<<24); }
std::uint64_t le64(const Byte* p) { return le32(p)|(std::uint64_t(le32(p+4))<<32); }
struct Cursor {
    const Byte* d;
    U n, p=0;
    bool ok=true;
    const Byte* take(U k) {
        if (!ok || k>n-p) { ok=false; return nullptr; }
        p+=k;
        return d+p-k;
    }
    U u32() { const Byte* r=take(4); return r ? le32(r) : 0; }
    std::uint64_t u64() { const Byte* r=take(8); return r ? le64(r) : 0; }
    // terminated: folder names end with NUL; file names in the directory index do not.
    std::string fstring(bool terminated=true) {
        const auto len=std::int32_t(u32());
        if (len<0) {                            // UTF-16: kept as '?' for non-ASCII
            const U chars=U(-std::int64_t(len));
            const Byte* r=take(2*chars);
            std::string s;
            if (r) for (U k=0;k+1<chars;++k) s+=r[2*k+1] ? '?' : char(r[2*k]);
            return s;
        }
        if (!len) return {};
        const Byte* r=take(U(len));
        return r ? std::string(reinterpret_cast<const char*>(r),U(len)-(terminated && !r[len-1] ? 1 : 0)) : std::string();
    }
};
bool load(const Source& src,std::uint64_t at,std::uint64_t n,std::vector<Byte>& out) {
    if (at>src.size || n>src.size-at || n>64u*1024*1024) return false;
    out.resize(std::size_t(n));
    return src.read(U(at),out.data(),U(n));
}
}

bool Pak::open(const Source& pak) {
    *this={};
    src=pak;
    Byte footer[205];
    if (pak.size<205 || !pak.read(pak.size-205,footer,205) || footer[0] ||
        le32(footer+1)!=0x5a6f12e1 || le32(footer+5)!=12) return false;
    std::vector<Byte> index;
    if (!load(pak,le64(footer+9),le64(footer+17),index)) return false;
    Cursor c{index.data(),U(index.size())};
    const std::string mount=c.fstring();
    count=c.u32();
    c.u64();                                     // path hash seed
    if (c.u32()) c.take(8+8+20);                 // path hash index (not used)
    if (c.u32()!=1) return false;
    const std::uint64_t dirAt=c.u64(), dirBytes=c.u64();
    c.take(20);
    const U encodedBytes=c.u32();
    const Byte* e=c.take(encodedBytes);
    if (!c.ok || !e || mount!="../../../") return false;
    encoded.assign(e,e+encodedBytes);
    if (!load(pak,dirAt,dirBytes,directory)) return false;
    Cursor d{directory.data(),U(directory.size())};
    const U dirs=d.u32();
    for (U i=0;i<dirs && d.ok;++i) {
        const std::string folder=d.fstring();
        const U files=d.u32();
        for (U j=0;j<files && d.ok;++j) {
            std::string name=d.fstring(false);
            const U locator=d.u32();
            names.push_back({folder=="/" ? name : folder+name,locator});
        }
    }
    std::sort(names.begin(),names.end(),[](const Name& a,const Name& b) { return a.path<b.path; });
    return d.ok && names.size()==count;
}
// FPakEntry encoding (UE 4.25+): flags word, optional block size, offset, sizes, block sizes.
bool Pak::decode(U at,PakFile& f) const {
    f={};
    if (at>=encoded.size()) return false;
    Cursor c{encoded.data(),U(encoded.size()),at};
    const U v=c.u32();
    f.blockSize=(v&0x3f)==0x3f ? c.u32() : (v&0x3f)<<11;
    f.offset=(v>>31) ? c.u32() : c.u64();
    f.size=(v>>30)&1 ? c.u32() : c.u64();
    f.method=(v>>23)&0x3f;
    f.stored=f.size;
    if (f.method) f.stored=(v>>29)&1 ? c.u32() : c.u64();
    f.encrypted=(v>>22)&1;
    const U blocks=(v>>6)&0xffff;
    if (f.method && blocks) {
        if (blocks==1 && !f.encrypted) f.blocks.push_back(U(f.stored));
        else for (U k=0;k<blocks;++k) f.blocks.push_back(c.u32());
    }
    if (!f.blockSize && blocks==1) f.blockSize=U(f.size);
    return c.ok;
}
bool Pak::find(const std::string& path,PakFile& file) const {
    auto it=std::lower_bound(names.begin(),names.end(),path,[](const Name& a,const std::string& b) { return a.path<b; });
    return it!=names.end() && it->path==path && decode(it->locator,file);
}
void Pak::list(std::vector<std::string>& out) const {
    out.clear();
    for (auto& n:names) out.push_back(n.path);
}
// Data follows the FPakEntry header: offset, sizes, method, hash, blocks, flags, block size.
Status Pak::read(const PakFile& f,Decoder& codec,std::vector<Byte>& out) const {
    if (f.encrypted || f.size>256u*1024*1024) return Status::badIndex;
    const U header=8+8+8+4+20+(f.method ? 4+16*U(f.blocks.size()) : 0)+1+4;
    out.resize(std::size_t(f.size));
    if (!f.method) return src.read(U(f.offset+header),out.data(),U(f.size)) ? Status::ok : Status::readError;
    if (f.method!=1 || !f.blockSize || f.blockSize>pageSize) return Status::codec;
    std::uint64_t at=f.offset+header, done=0;
    for (U b:f.blocks) {
        const U raw=U(std::min<std::uint64_t>(f.blockSize,f.size-done));
        const Block block{U(at),b,raw,Byte(b==raw ? 0 : 1)};
        const Status s=codec.load(src,block);
        if (s!=Status::ok) return s;
        std::memcpy(out.data()+done,codec.raw,raw);
        at+=b; done+=raw;
    }
    return done==f.size ? Status::ok : Status::codec;
}
std::unique_ptr<PakFileReader> Pak::reader(const PakFile& f) const {
    if (f.encrypted || f.size>256u*1024*1024) return nullptr;
    auto r=std::make_unique<PakFileReader>();
    r->pak=this;
    r->file=f;
    if (!f.method) {
        r->stored=true;
        r->file.blockSize=pageSize;
        r->blockCount=U((f.size+pageSize-1)/pageSize);
        r->header=U(f.offset)+8+8+8+4+20+1+4;
        return r;
    }
    if (f.method!=1 || !f.blockSize || f.blockSize>pageSize) return nullptr;
    r->header=U(f.offset)+8+8+8+4+20+4+16*U(f.blocks.size())+1+4;
    r->blockCount=U(f.blocks.size());
    r->blockOffsets.resize(f.blocks.size());
    U off=0;
    for (std::size_t i=0;i<f.blocks.size();++i) {
        r->blockOffsets[i]=off;
        off+=f.blocks[i];
    }
    return r;
}
const Byte* PakFileReader::blockData(U block) const {
    auto it=cache.find(block);
    if (it!=cache.end()) return it->second.data();
    if (!pak || block>=blockCount) return nullptr;
    const U rawSize=U(std::min<std::uint64_t>(file.blockSize,file.size-std::uint64_t(block)*file.blockSize));
    if (cache.size()>=24) {
        const U old=cacheOrder.front();
        cacheOrder.erase(cacheOrder.begin());
        cache.erase(old);
    }
    std::vector<Byte> raw(rawSize);
    {
        pv::watchdog::Scope ioScope("font/io");
        if (stored) {
            if (!pak->src.read(header+block*file.blockSize,raw.data(),rawSize)) return nullptr;
        } else {
            const U packed=file.blocks[block];
            const Block b{header+blockOffsets[block],packed,rawSize,Byte(packed==rawSize ? 0 : 1)};
            if (decoder.load(pak->src,b)!=Status::ok) return nullptr;
            std::memcpy(raw.data(),decoder.raw,rawSize);
        }
    }
    cacheOrder.push_back(block);
    return cache.emplace(block,std::move(raw)).first->second.data();
}
bool PakFileReader::read(U offset,Byte* dst,U len) const {
    if (!pak || (!dst && len)) return false;
    if (offset>file.size || len>file.size-offset) return false;
    while (len) {
        const U block=offset/file.blockSize;
        const U within=offset-block*file.blockSize;
        const U rawSize=U(std::min<std::uint64_t>(file.blockSize,file.size-std::uint64_t(block)*file.blockSize));
        if (within>=rawSize) return false;
        const Byte* raw=blockData(block);
        if (!raw) return false;
        const U n=std::min(len,rawSize-within);
        std::memcpy(dst,raw+within,n);
        dst+=n; offset+=n; len-=n;
    }
    return true;
}
Status Pak::readRange(const PakFile& f,std::uint64_t start,Byte* dst,U n) const {
    if (f.method || f.encrypted || start>f.size || n>f.size-start) return Status::badIndex;
    const U header=8+8+8+4+20+1+4;
    return src.read(U(f.offset+header+start),dst,n) ? Status::ok : Status::readError;
}
}

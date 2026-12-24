#include "core/iostore.hpp"
#include "core/namehash.hpp"
#include "core/watchdog.hpp"
#include "blake3.h"
#include "ooz.h"
#include <algorithm>
#include <cstring>

namespace pv::io {
namespace {
U le(const Byte* p) {
    return p[0] | (U(p[1])<<8) | (U(p[2])<<16) | (U(p[3])<<24);
}
U be(const Byte* p) {
    return (U(p[0])<<24) | (U(p[1])<<16) | (U(p[2])<<8) | p[3];
}
bool skip(U& pos,U n,U len) {
    if (pos>len || n>len-pos) return false;
    pos+=n;
    return true;
}
bool stringField(const Byte* data,U len,U& pos,U& begin,U& bytes) {
    if (!skip(pos,4,len)) return false;
    bytes=le(data+pos-4);
    begin=pos;
    // These indexes use narrow strings. Skip wide fields without interpreting them.
    const bool wide = bytes>0x7fffffffu;
    if (wide) {
        const U units=0u-bytes;
        if (units>len/2) return false;
        bytes=units*2;
    }
    if (!skip(pos,bytes,len) || (bytes && data[pos-1]!=0)) return false;
    if (wide) bytes=0;
    return true;
}
}
bool Store::block(U i,Block& b) const {
    if (!index || i>=pages) return false;
    const Byte* rec=index+table+12*i;
    if (rec[4]) return false; // Current backend uses 32-bit physical addresses.
    b={le(rec),le(rec+5)&0xffffffu,le(rec+8)&0xffffffu,rec[11]};
    return b.stored && b.raw && b.stored<=pageSize && b.raw<=pageSize &&
           (b.method==0 ? b.stored==b.raw : b.method==1 && b.stored>=5);
}
bool Store::entry(U i,Entry& e) const {
    if (!index || i>=count) return false;
    const Byte* rec=index+144+12*count+10*i;
    const U len=be(rec+6), start=be(rec+1);
    if (rec[0] || rec[5] || !len || (start%pageSize)) return false;
    e={start/pageSize,len,1+(len-1)/pageSize,index[144+12*i+11],index+metadata+24*i};
    return e.first<pages && e.blocks<=pages-e.first;
}
bool Store::open(const Byte* toc,U len,U fileSize) {
    *this={};
    if (!toc || len<144 || std::memcmp(toc,"-==--==--==--==-",16) || toc[16]!=8 ||
        le(toc+20)!=144 || le(toc+32)!=12 || le(toc+40)!=32 || le(toc+44)!=pageSize ||
        le(toc+52)!=1 || (toc[80]&~9u)) return false;
    Store s{};
    s.index=toc;
    s.count=le(toc+24);
    s.pages=le(toc+28);
    s.directorySize=le(toc+48);
    const U methods=le(toc+36);
    if (!s.count || s.count>65536 || !s.pages || s.pages>65536 || methods>1 ||
        le(toc+84)>s.count || le(toc+96)>s.count) return false;
    s.table=144+22*s.count+4*(le(toc+84)+le(toc+96));
    const U codec=s.table+12*s.pages;
    s.directoryStart=codec+32*methods;
    if (s.directoryStart>len || s.directorySize>len-s.directoryStart ||
        (methods && std::memcmp(toc+codec,"Oodle",6))) return false;
    s.metadata=s.directoryStart+s.directorySize;
    if (len-s.metadata!=24*s.count) return false;
    U end=0;
    for (U j=0;j<s.pages;++j) {
        Block b{};
        if (!s.block(j,b) || b.method>methods || b.offset<end || b.offset>fileSize ||
            b.stored>fileSize-b.offset) return false;
        end=b.offset+b.stored;
        s.compressed+=b.method!=0;
    }
    U total=0;
    for (U i=0;i<s.count;++i) {
        Entry e{};
        if (!s.entry(i,e) || e.blocks>s.pages-total) return false;
        total+=e.blocks;
        for (U j=0;j<e.blocks;++j) {
            Block b{};
            if (!s.block(e.first+j,b) || b.raw!=std::min(pageSize,e.length-j*pageSize)) return false;
        }
    }
    if (total!=s.pages) return false;
    *this=s;
    return true;
}

bool Store::lookup(const char* leaf,U& id) const {
    U found=0;
    return candidates(leaf,&id,1,found,false) && found==1;
}
// Table of the file names of the directory; stays empty when a record is not valid.
void Store::indexNames(const Byte* data,U len,U pos,U records,U files,U names) const {
    struct Text { U at=0, bytes=0; };
    std::vector<Text> texts(names);
    for (U i=0;i<names;++i) if (!stringField(data,len,pos,texts[i].at,texts[i].bytes)) return;
    std::vector<NameRef> sorted;
    sorted.reserve(files);
    for (U j=0;j<files;++j) {
        const Byte* p=data+records+j*12;
        const U name=le(p), id=le(p+8);
        if (name>=names) continue;
        if (id>=count) return;
        const Text& t=texts[name];
        if (!t.bytes) continue;
        sorted.push_back({nameHash({reinterpret_cast<const char*>(data+t.at),t.bytes-1}),t.at,t.bytes,id});
    }
    std::stable_sort(sorted.begin(),sorted.end(),[](const NameRef& a,const NameRef& b) { return a.hash<b.hash; });
    byName.swap(sorted);
}
// Every entry whose file name is leaf (the same name can exist in several folders).
// prefix: file names that start with leaf (a package renamed after its file was named).
bool Store::candidates(const char* leaf,U* ids,U cap,U& found,bool prefix) const {
    found=0;
    if (!index || !leaf || !*leaf || !directorySize || !ids || !cap) return false;
    const auto* data=index+directoryStart;
    const U len=directorySize;
    U pos=0,begin=0,bytes=0;
    if (!stringField(data,len,pos,begin,bytes) || !skip(pos,4,len)) return false;
    const U dirs=le(data+pos-4);
    if (dirs>len/16 || !skip(pos,dirs*16,len) || !skip(pos,4,len)) return false;
    const U files=le(data+pos-4), records=pos;
    if (files>count || !skip(pos,files*12,len) || !skip(pos,4,len)) return false;
    const U names=le(data+pos-4);
    if (names>len/4) return false;
    if (!prefix && byName.empty() && files) indexNames(data,len,pos,records,files,names);
    if (!prefix && !byName.empty()) {
        // Sorted by hash, equal names in the order of their records (R078): a search through the
        // whole directory for every imported package was a noticeable part of loading a level.
        const U hash=nameHash(leaf), leafBytes=U(std::strlen(leaf))+1;
        auto it=std::lower_bound(byName.begin(),byName.end(),hash,[](const NameRef& a,U h) { return a.hash<h; });
        for (;it!=byName.end() && it->hash==hash;++it) {
            if (it->bytes!=leafBytes || std::memcmp(data+it->at,leaf,leafBytes)) continue;
            if (found<cap) ids[found]=it->id;
            ++found;
        }
        return found && found<=cap;
    }
    const auto wanted=std::strlen(leaf)+(prefix ? 0 : 1);
    U matches=0;
    for (U i=0;i<names;++i) {
        if (!stringField(data,len,pos,begin,bytes)) return false;
        if (prefix ? bytes<wanted || std::memcmp(data+begin,leaf,wanted) :
                     bytes!=wanted || std::memcmp(data+begin,leaf,bytes)) continue;
        for (U j=0;j<files;++j) {
            auto* p=data+records+j*12;
            if (le(p)!=i) continue;
            const U id=le(p+8);
            if (id>=count) return false;
            if (matches<cap) ids[matches]=id;
            ++matches;
        }
    }
    found=matches;
    return matches && matches<=cap;
}

// Only feed this codec data from a trusted copy, after checking the whole-file fingerprint.
bool Decoder::stored(const Source& src,const Block& b,U end,Byte* dst) {
    const bool there=aheadSource==&src && b.offset>=aheadStart && b.offset+b.stored<=aheadStart+aheadSize;
    if (!there) {
        const U size=end>b.offset ? std::min(end-b.offset,kAhead) : 0;
        if (size<=b.stored) return src.read(b.offset,dst,b.stored);
        ahead.resize(kAhead);
        aheadSource=nullptr;
        if (!src.read(b.offset,ahead.data(),size)) return false;
        aheadSource=&src; aheadStart=b.offset; aheadSize=size;
    }
    std::memcpy(dst,ahead.data()+(b.offset-aheadStart),b.stored);
    return true;
}
Status Decoder::load(const Source& src,const Block& b,U end) {
    rawStore=nullptr; rawEntry=~0u; rawPage=~0u;
    if (!b.raw || b.raw>pageSize || !b.stored || b.stored>pageSize) return Status::badIndex;
    if (b.method==0) {
        if (b.raw!=b.stored) return Status::badIndex;
        if (!stored(src,b,end,raw)) return Status::readError;
        ++pagesDecoded; ++pagesRaw; bytesStored+=b.stored; bytesRaw+=b.raw;
        return Status::ok;
    }
    if (b.method!=1 || b.stored<5) return Status::codec;
    if (!stored(src,b,end,packed)) return Status::readError;
    // ooz requires tail padding, including when a block fills a whole page.
    static_assert(OOZ_SAFE_SPACE<=128);
    std::memset(packed+b.stored,0,128);
    std::memset(raw+b.raw,0,128);
    {
        pv::watchdog::Scope codecScope("pak/decompress");
        if ((own ? Kraken_DecompressWith(&kraken,packed,b.stored,raw,b.raw)
                 : Kraken_Decompress(packed,b.stored,raw,b.raw))!=int(b.raw)) return Status::codec;
    }
    ++pagesDecoded; ++pagesKraken; bytesStored+=b.stored; bytesRaw+=b.raw;
    return Status::ok;
}
void Decoder::clear() {
    rawStore=nullptr; rawEntry=~0u; rawPage=~0u;
    for (auto& s:pageCache) s={};
    std::vector<Byte>().swap(pageCacheData);
    std::vector<Byte>().swap(ahead);
    aheadSource=nullptr;
    pageClock=0;
    resetStats();
}
void Decoder::resetStats() {
    pagesDecoded=pagesKraken=pagesRaw=0;
    bytesStored=bytesRaw=pagesCached=cachedBytes=0;
}
const Byte* Decoder::cachedPage(const Store& store,U entry,U page,U& bytes) {
    if (pageCacheData.size()!=std::size_t(kPageCacheSlots)*pageSize) return nullptr;
    for (int i=0;i<kPageCacheSlots;++i) {
        PageSlot& s=pageCache[i];
        if (s.store!=&store || s.entry!=entry || s.page!=page) continue;
        s.used=++pageClock;
        bytes=s.bytes;
        ++pagesCached; cachedBytes+=s.bytes;
        return pageCacheData.data()+std::size_t(i)*pageSize;
    }
    return nullptr;
}
void Decoder::keepPage(const Store& store,U entry,U page,const Byte* data,U bytes) {
    if (!data || !bytes || bytes>pageSize) return;
    if (pageCacheData.size()!=std::size_t(kPageCacheSlots)*pageSize)
        pageCacheData.assign(std::size_t(kPageCacheSlots)*pageSize,0);
    int victim=0;
    for (int i=0;i<kPageCacheSlots;++i) {
        if (!pageCache[i].store) { victim=i; break; }
        if (pageCache[i].used<pageCache[victim].used) victim=i;
    }
    PageSlot& s=pageCache[victim];
    s.store=&store; s.entry=entry; s.page=page; s.bytes=bytes; s.used=++pageClock;
    std::memcpy(pageCacheData.data()+std::size_t(victim)*pageSize,data,bytes);
}

Status Decoder::verify(const Store& s,const Source& src,U i) {
    Entry e{};
    if (!s.entry(i,e)) return Status::badIndex;
    blake3_hasher h;
    blake3_hasher_init(&h);
    for (U j=0;j<e.blocks;++j) {
        Block b{};
        if (!s.block(e.first+j,b)) return Status::badIndex;
        const Status result=load(src,b);
        if (result!=Status::ok) return result;
        blake3_hasher_update(&h,raw,b.raw);
    }
    Byte hash[20];
    blake3_hasher_finalize(&h,hash,sizeof(hash));
    return std::memcmp(hash,e.digest,sizeof(hash)) ? Status::mismatch : Status::ok;
}

Status Decoder::read(const Store& s,const Source& src,U i,U start,Byte* dst,U len,bool cachePages) {
    Entry e{};
    if (!s.entry(i,e) || start>e.length || len>e.length-start || (!dst && len)) return Status::badIndex;
    U end=0;
    if (len && (start+len-1)/pageSize>start/pageSize) {
        Block z{};
        if (s.block(e.first+(start+len-1)/pageSize,z)) end=z.offset+z.stored;
    }
    while (len) {
        const U page=start/pageSize;
        Block b{};
        if (!s.block(e.first+page,b)) return Status::badIndex;
        if (rawStore!=&s || rawEntry!=i || rawPage!=page) {
            U cached=0;
            const Byte* hit=cachedPage(s,i,page,cached);
            const auto ready=!hit && given ? given->find({i,page}) : Pages::const_iterator{};
            if (hit) {
                std::memcpy(raw,hit,cached);
                rawStore=&s; rawEntry=i; rawPage=page;
            } else if (given && ready!=given->end() && ready->second.size()==b.raw) {
                std::memcpy(raw,ready->second.data(),b.raw);
                rawStore=&s; rawEntry=i; rawPage=page;
            } else {
                const Status result=load(src,b,end);
                if (result!=Status::ok) return result;
                rawStore=&s; rawEntry=i; rawPage=page;
                if (cachePages && !own) keepPage(s,i,page,raw,b.raw);
            }
            if (record) (*record)[{i,page}].assign(raw,raw+b.raw);
        }
        const U pos=start%pageSize;
        if (pos>=b.raw) return Status::badIndex;
        const U n=std::min(len,b.raw-pos);
        std::memcpy(dst,raw+pos,n);
        dst+=n; start+=n; len-=n;
    }
    return Status::ok;
}

bool pakCount(const Source& src,U& files) {
    Byte b[205];
    if (src.size<sizeof(b) || !src.read(src.size-205,b,205) || b[0] ||
        le(b+1)!=0x5a6f12e1 || le(b+5)!=12 || le(b+13) || le(b+21)) return false;
    const U start=le(b+9),len=le(b+17);
    if (start>src.size-205 || len<8 || len>src.size-205-start || !src.read(start,b,4)) return false;
    const U n=le(b);
    if (n>len-8 || !src.read(start+4+n,b,4)) return false;
    files=le(b);
    return files>0;
}
bool Store::chunk(U i,std::uint64_t& id,Byte& type,std::uint16_t& part) const {
    if (!index || i>=count) return false;
    const Byte* c=index+144+12*i;
    id=0;
    for (int k=7;k>=0;--k) id=(id<<8)|c[k];
    part=std::uint16_t(c[8]|(c[9]<<8));
    type=c[11];
    return true;
}
bool Store::sibling(U i,Byte type,U& found) const {
    std::uint64_t id=0,other=0;
    std::uint16_t part=0,otherPart=0;
    Byte kind=0,otherKind=0;
    if (!chunk(i,id,kind,part)) return false;
    for (U k=0;k<count;++k)
        if (chunk(k,other,otherKind,otherPart) && other==id && otherKind==type && otherPart==part) {
            found=k;
            return true;
        }
    return false;
}
}
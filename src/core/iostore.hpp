#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace pv::io {
using U = std::uint32_t;
using Byte = unsigned char;
constexpr U pageSize = 65536;
struct Source {
    void* opaque;
    U size;
    bool (*fetch)(void*,U,Byte*,U);
    bool read(U offset,Byte* dest,U n) const {
        return fetch && dest && offset<=size && n<=size-offset && fetch(opaque,offset,dest,n);
    }
};
struct Entry {
    U first, length, blocks;
    Byte kind;
    const Byte* digest;
};
struct Block {
    U offset, stored, raw;
    Byte method;
};
struct Store {
    const Byte* index = nullptr;
    U count = 0, pages = 0, compressed = 0, directoryStart = 0, directorySize = 0;
    U table = 0, metadata = 0;
    bool open(const Byte* toc,U len,U archiveSize);
    bool entry(U i,Entry& result) const;
    bool block(U i,Block& result) const;
    // Lookup by leaf name. Duplicate leaf names are ambiguous.
    bool lookup(const char* leaf,U& id) const;
    bool candidates(const char* leaf,U* ids,U cap,U& found,bool prefix=false) const;
    // Chunk id of an entry (package id and chunk type) and the entry of another chunk of the
    // same package, e.g. its bulk data (type 2), optional (type 3) or memory-mapped data (4).
    bool chunk(U i,std::uint64_t& id,Byte& type,std::uint16_t& index) const;
    bool sibling(U i,Byte type,U& found) const;
private:
    struct NameRef { U hash, at, bytes, id; };
    mutable std::vector<NameRef> byName;        // file names of the directory by hash, built once
    void indexNames(const Byte* data,U len,U pos,U records,U files,U names) const;
};
enum class Status { ok, badIndex, readError, codec, mismatch, pakDirectory, ini, project, script };
struct Decoder {
    alignas(16) Byte packed[pageSize+128]{};
    alignas(16) Byte raw[pageSize+128]{};
    bool own=false;                                 // R081: used by a thread other than the main one
    void* kraken=nullptr;                           // its codec, kept until the end of the program
    // R067: the raw page currently held in raw (used for repeated reads of the same page,
    // e.g. a package header read in two parts or the two passes of Mount::require).
    const Store* rawStore=nullptr;
    U rawEntry=~0u, rawPage=~0u;
    // R092: pages another thread has read and unpacked, by entry and page. `given` is looked into
    // before the file; what is read while `record` is set is copied there.
    using Pages=std::map<std::pair<U,U>,std::vector<Byte>>;
    const Pages* given=nullptr;
    Pages* record=nullptr;
    // R076: decoded-page cache across reads (closure header, pass 1 header, pass 2 objects
    // re-read the first blocks of a package). Fixed 32 pages = 2 MiB, allocated lazily and
    // kept in a single buffer so no per-page allocation happens while loading.
    static constexpr int kPageCacheSlots=32;
    struct PageSlot { const Store* store=nullptr; U entry=~0u, page=~0u, bytes=0; unsigned long long used=0; };
    PageSlot pageCache[kPageCacheSlots]{};
    std::vector<Byte> pageCacheData;
    unsigned long long pageClock=0;
    // R076 diagnostics: every decompressed page is counted here.
    unsigned long long pagesDecoded=0, pagesKraken=0, pagesRaw=0;
    unsigned long long bytesStored=0, bytesRaw=0, pagesCached=0, cachedBytes=0;
    void clear();
    void resetStats();
    const Byte* cachedPage(const Store& store,U entry,U page,U& bytes);
    void keepPage(const Store& store,U entry,U page,const Byte* data,U bytes);
    // R080: a read of several pages takes their packed bytes from the card in requests of up to
    // 256 KB. `end` is the archive offset where the current read ends, 0: only this block.
    static constexpr U kAhead=256*1024;
    std::vector<Byte> ahead;
    const Source* aheadSource=nullptr;
    U aheadStart=0, aheadSize=0;
    bool stored(const Source& src,const Block& b,U end,Byte* dst);
    Status load(const Source& src, const Block& b, U end=0);
    Status verify(const Store& store, const Source& src, U entryId);
    // cachePages=false: a whole-package read (the decoded package is cached by Mount instead),
    // so its pages do not displace partial-range pages kept in the block cache.
    Status read(const Store& store,const Source& src,U entryId,U start,Byte* dst,U len,bool cachePages=true);
};
bool pakCount(const Source& file,U& count);
}

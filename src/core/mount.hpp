#pragma once
#include "core/iostore.hpp"
#include "blake3.h"
#include "core/script.hpp"
#include "core/objects.hpp"
#include "core/texture.hpp"
#include "core/mesh.hpp"
#include "core/pak.hpp"
#include <cstdio>
#include <memory>

namespace pv::io {
constexpr const char* files[]={"global.utoc","global.ucas","PUKEY_GODDESS_SHOT_TRICK-Windows.utoc",
                                "PUKEY_GODDESS_SHOT_TRICK-Windows.ucas","PUKEY_GODDESS_SHOT_TRICK-Windows.pak"};
constexpr unsigned fileCount=5;
constexpr unsigned probeCount=14;
extern const char* const sampleNames[probeCount];
// Package closure of roots (package paths), as entry ids of the store.
Status closure(const Store& store,const Source& src,Decoder& codec,std::vector<std::string> roots,
               std::vector<U>& ids,U& missing,const std::function<bool(const std::string&)>* known=nullptr,
               std::unordered_map<U,std::vector<Byte>>* headers=nullptr,
               const std::function<void(U,const std::string&)>* onFound=nullptr);

enum class Phase { absent, wrong, hashing, metadata, decoding, objects, mounted, error };
enum class State { absent, wrongSize, pending, verified, changed };
enum class Verify { full, marker };
struct Report {
    Phase phase{};
    Verify verify{Verify::full};
    State state[fileCount]{};
    U amount=0, total=0, current=0, checked=0;
    U pakEntries=0, mainCount=0, mainBlocks=0, compressed=0;
    Status error=Status::ok;
    Summary summary{};
    Startup startup{};
    Trace trace{};
    U objects=0;
    U moduleImports[probeCount]{};
    // Objects of the start map closure and the text tables, loaded with the owner's schema
    // (R019-R021). schema is false
    // when the schema file is absent; that is not an error.
    bool schema=false;
    U loadStep=0, closure=0, missingPackages=0;
    ObjectCounts loaded{};
};
class Mount {
public:
    Mount()=default;
    Mount(const Mount&)=delete;
    Mount& operator=(const Mount&)=delete;
    ~Mount();
    // schema: optional path of schema.txt written by tools/reflect.py from the owner's EXE.
    // marker: optional path of the trusted-check marker (R049); nullptr always hashes all files.
    void begin(const char* root,const char* schema=nullptr,const char* marker=nullptr);
    bool step();
    const Report& report() const { return info; }
    Status checkAll(U& passed);
    Status read(const char* leaf,U start,Byte* dst,U size);
    // Whole package by file name (Boot.umap, WB_Boot.uasset) after mounting.
    Status package(const char* leaf,std::vector<Byte>& out);
    const Objects* objects() const { return loader.get(); }
    Status packageData(const std::string& path,std::vector<Byte>& out,U* entryId=nullptr);
    // R085: a picture cut to its visible part: where that lies in the whole one of w x h.
    struct Trim { U x=0, y=0, w=0, h=0; };
    Status texture(int object,U limit,Texture& t,U& width,U& height,std::vector<Byte>& rgba,U slice=0,Trim* trim=nullptr);
    // R081: frames of animations (Texture2DArray) are read and decoded by a thread below the main
    // one; the main thread only looks up where they lie. On the PC only with PV_TEXAHEAD=1, there
    // every picture is ready at once otherwise. textureAhead: false if it cannot be prepared.
    bool textureAhead(int object,U limit,U slice,bool urgent=false,bool trimmed=false);
    // 1: the picture is moved out, 0: still being prepared, -1: not asked for, or failed.
    // wanted: it is missing on the screen now and goes before the others.
    int textureTake(int object,U limit,U slice,Texture& t,U& width,U& height,std::vector<Byte>& rgba,
                    Trim* trim=nullptr,bool wanted=true);
    void textureForget(int object,U limit);         // asked for ahead, loaded by the caller after all

    static bool aheadPossible();
    // Work for the thread of the pictures, after them (R091); where there is no such thread, at once.
    // It is dropped when the heap is short.
    void later(std::function<void()> job);
    // Number of slices of a texture (Texture2DArray), 0 if it cannot be parsed.
    U textureSlices(int object);
    // StaticMesh object: LOD 0 geometry (mesh.hpp). why receives the reason of a failure.
    Status staticMesh(int object,StaticMeshData& out,std::string* why=nullptr);
    // File of the PAK archive by path below its mount point (fonts, movies).
    Status pakFile(const std::string& path,std::vector<Byte>& out);
    const Pak* pak();
    // Loads the packages of the closure of a package path (/Game/...) that are not loaded yet,
    // in both passes, at once (R022: widgets and maps outside the start map closure). Objects
    // are appended to objects(): references to its elements are invalidated.
    Status require(const std::string& package,U* added=nullptr);
    bool loaded(const std::string& package) const { return packageIds.count(package)!=0; }
    // R092: the thread of the pictures reads and unpacks a package with everything it needs, one
    // package at a time. 0: not there yet, ask again; 1: require() of the names, the last one first,
    // no longer waits for the card, until bringDone(); -1: there is no such thread, or it failed.
    // whole: the bytes of a loaded package, for packageData().
    int bring(const std::string& package,std::vector<std::string>& names,bool whole=false);
    void bringDone();
    // R076 load breakdown (diagnostics): packages and decoded pages since the last reset, and
    // textures decoded or served from the ux0:data/PukeyVita/cache file cache.
    struct Stats {
        unsigned long long packages=0, pkgDecodedBytes=0;
        unsigned long long pages=0, krakenPages=0, rawPages=0, pageCacheHits=0, headerCacheHits=0;
        unsigned long long bytesStored=0, bytesRaw=0, cachedBytes=0;
        unsigned long long texturesDecoded=0, textureCacheHits=0, textureCacheWrites=0, textureBytes=0;
    };
    Stats stats() const;
    void resetCounters();
    // Vita: when ux0:data/PukeyVita/perf.txt exists, appends one summary line to tex.log.
    void logStats(const char* tag) const;
private:
    Report info{};
    std::FILE* handles[fileCount]{};
    Source sources[fileCount]{};
    U position=0;
    blake3_hasher hash{};
    Byte globalTable[1024]{}, mainTable[1024*1024]{};
    Store main{},global{};
    Decoder decoder{};
    Classes classes{};
    Byte header[pageSize]{};
    std::unique_ptr<Byte[]> scriptObjects;
    U scriptBytes=0;
    std::unique_ptr<Objects> loader;
    std::string schemaPath;
    std::string markerPath;
    unsigned long long mtimes[fileCount]{};
    std::vector<Byte> work;
    std::vector<U> packages;
    std::unordered_map<std::string,U> packageIds;
    Pak archive;
    bool archiveOpen=false;
    // R065/R067: decoded package cache (LRU, byte budget): Texture2DArray slices, repeated
    // packageData/texture calls and the two passes of require() skip decompressing a package
    // again (T2DA_Number is 13 MB and 55 ms per decode on Vita3K).
    // pages: one flag per decoded page, empty when the whole package is there.
    struct PkgEntry { U id=0; std::vector<Byte> data; unsigned long long used=0; std::vector<char> pages; };
    std::vector<PkgEntry> pkgCache;
    std::vector<int> pkgAt;                         // entry id -> place in pkgCache, -1: not there
    std::size_t pkgCacheBytes=0;
    unsigned long long pkgClock=0;
    std::vector<Byte> pkgScratch;
    unsigned long long statPackages=0, statPkgBytes=0, statHeaderHits=0;
    unsigned long long statTexDecoded=0, statTexHits=0, statTexWrites=0, statTexBytes=0;
    const std::vector<Byte>* packageById(U id,Status* status=nullptr);
    PkgEntry* packageKnown(U id);                   // in the cache (complete or not), else null
    void packageDrop(std::size_t at);
    PkgEntry* packageSlot(U id,U length);           // place in the cache, nothing decoded yet; null: too large
    PkgEntry* packageLazy(U id,Status* status);     // header decoded, the rest by decodePages()
    U decodePages(PkgEntry& e,U from,U to,Status* status=nullptr);  // end of the readable bytes, 0: error
    const std::vector<Byte>* packageRef(const std::string& path,U* entryId=nullptr,Status* status=nullptr);
    const std::vector<Byte>* packageParts(const std::string& path,PkgEntry*& lazy,U* entryId=nullptr,Status* status=nullptr);
    struct Ahead;
    Ahead* ahead=nullptr;
    bool aheadReady();                              // starts the thread when it is not there yet
    Decoder::Pages given;                           // what bring() read
    std::string mainPath;                           // of sources[3], for the second reader
    Status load(const char* leaf,std::vector<Byte>& out);
    bool loadObjects();
    void close();
    bool fail(Status error);
};
}

#pragma once
#include "core/iostore.hpp"
#include <map>
#include <memory>
#include <string>
#include <vector>

// Files of the PAK v12 archive by path (R022): fonts (.ufont), movies (.mp4), configuration.
// Index: mount point, file count, path hash and full directory indexes, encoded entries.
namespace pv::io {
class Pak;
struct PakFile {
    std::uint64_t offset=0, size=0, stored=0;  // header offset, uncompressed and stored size
    U method=0, blockSize=0;
    std::vector<U> blocks;                     // stored size of each compression block
    bool encrypted=false;
};
// Lazy random-access reader over one compressed PAK file: only blocks touched by the
// caller are decompressed and kept in a small LRU cache (used for large font files).
struct PakFileReader {
    const Pak* pak = nullptr;
    PakFile file;
    U header = 0;
    U blockCount = 0;
    bool stored = false;
    std::vector<U> blockOffsets;
    mutable Decoder decoder;
    mutable std::map<U,std::vector<Byte>> cache;
    mutable std::vector<U> cacheOrder;
    bool read(U offset,Byte* dst,U len) const;
    const Byte* blockData(U block) const;
};
class Pak {
    friend struct PakFileReader;
public:
    bool open(const Source& pak);
    // Path below the mount point, e.g. "PUKEY_GODDESS_SHOT_TRICK/Content/Bacchus/Movie/a.mp4".
    bool find(const std::string& path,PakFile& file) const;
    Status read(const PakFile& file,Decoder& codec,std::vector<Byte>& out) const;
    // Lazy random-access reader (compressed, unencrypted files); null when not available.
    std::unique_ptr<PakFileReader> reader(const PakFile& file) const;
    // Range of an uncompressed file (movies are stored, so they can be streamed).
    Status readRange(const PakFile& file,std::uint64_t start,Byte* dst,U n) const;
    U files() const { return count; }
    // Every path, for diagnostics.
    void list(std::vector<std::string>& out) const;
private:
    Source src{};
    U count=0;
    std::vector<Byte> directory, encoded;
    struct Name { std::string path; U locator; };
    std::vector<Name> names;
    bool decode(U locator,PakFile& file) const;
};
}

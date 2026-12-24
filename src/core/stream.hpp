#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace pv {
// Non-owning cache for read-only binary files. The FILE and storage must outlive
// the cache. Limit this backend to files representable by std::fseek on Vita.
class BlockReader {
public:
    static constexpr unsigned block = 64*1024;
    BlockReader(std::FILE* file, unsigned char* pool, std::size_t capacity);
    bool read(std::size_t offset, void* dst, std::size_t count);
    unsigned misses() const { return loads; }
    unsigned hits() const { return reused; }
    bool ready() const { return slots != 0; }
    BlockReader(const BlockReader&) = delete;
    BlockReader& operator=(const BlockReader&) = delete;
private:
    struct Page { unsigned id = 0; std::uint64_t used = 0; };
    Page pages[8]{};
    unsigned slots = 0, loads = 0, reused = 0;
    std::uint64_t tick = 0;
    std::size_t size = 0;
    std::FILE* file;
    unsigned char* pool;
    const unsigned char* page(unsigned index);
};
}

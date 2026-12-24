#include "core/stream.hpp"
#include <algorithm>
#include <cstring>

namespace pv {
BlockReader::BlockReader(std::FILE* f, unsigned char* p, std::size_t capacity)
    : file(f), pool(p) {
    if (!f || !p || capacity < block || std::fseek(f,0,SEEK_END)) return;
    const long end = std::ftell(f);
    if (end < 0) return;
    size = static_cast<std::size_t>(end);
    slots = static_cast<unsigned>(std::min<std::size_t>(capacity/block,8));
}

const unsigned char* BlockReader::page(unsigned index) {
    unsigned slot = 0;
    for (unsigned i=0; i<slots; ++i) {
        if (pages[i].used && pages[i].id == index) {
            pages[i].used = ++tick;
            ++reused;
            return pool+i*block;
        }
        if (pages[i].used < pages[slot].used) slot = i;
    }
    const auto at = static_cast<std::size_t>(index)*block;
    const auto want = std::min<std::size_t>(block,size-at);
    auto* out = pool+slot*block;
    pages[slot].used = 0;
    if (std::fseek(file,static_cast<long>(at),SEEK_SET) ||
        std::fread(out,1,want,file) != want) return nullptr;
    pages[slot] = {index,++tick};
    ++loads;
    return out;
}

bool BlockReader::read(std::size_t offset, void* dst, std::size_t count) {
    if (!ready() || offset > size || count > size-offset || (!dst && count)) return false;
    auto* output = static_cast<unsigned char*>(dst);
    while (count) {
        const auto* src = page(static_cast<unsigned>(offset/block));
        if (!src) return false;
        const auto within = offset%block;
        const auto n = std::min<std::size_t>(count,block-within);
        std::memcpy(output,src+within,n);
        count -= n;
        offset += n;
        output += n;
    }
    return true;
}
}

#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Hashes and caches of the per-frame lookups by name (R078). The Cortex-A9 of the console has
// no integer division (std::unordered_map divides on every lookup) and multiplies 64-bit
// numbers in several steps, so names get two 32-bit hashes and tables have power-of-two sizes.
namespace pv {
struct NameHash {
    std::uint32_t a=2166136261u, b=0x9747b28cu;
    constexpr void add(char ch) {
        const std::uint32_t c=static_cast<unsigned char>(ch);
        a=(a^c)*16777619u;
        b=(b+c)*0x5bd1e995u;
        b^=b>>15;
    }
    constexpr NameHash() = default;
    constexpr explicit NameHash(std::string_view s) { for (char c:s) add(c); }
    // Key of the name together with a number (object index, class).
    std::uint64_t key(std::uint32_t n=0) const {
        const std::uint32_t x=a^(n*0x9e3779b1u), y=b+n*0x85ebca77u;
        return (std::uint64_t(x)<<32)|y;
    }
};
inline std::uint32_t nameHash(std::string_view s) {
    std::uint32_t a=2166136261u;
    for (char ch:s) a=(a^static_cast<unsigned char>(ch))*16777619u;
    return a;
}
// Open addressing from a 64-bit key (itself a hash) to a small value. Entries are never
// removed one by one; put() may move the others.
template<class T> class HashCache {
    struct Slot { std::uint64_t key=0; T value{}; };
    std::vector<Slot> slots;
    std::size_t used=0;
    static std::uint64_t valid(std::uint64_t k) { return k ? k : 1; }
    static std::size_t home(std::uint64_t k) { const std::uint32_t h=std::uint32_t(k)^std::uint32_t(k>>32); return h^(h>>15); }
    void place(std::uint64_t k,const T& v) {
        std::size_t i=home(k)&(slots.size()-1);
        while (slots[i].key && slots[i].key!=k) i=(i+1)&(slots.size()-1);
        used+=!slots[i].key;
        slots[i].key=k;
        slots[i].value=v;
    }
public:
    const T* find(std::uint64_t k) const {
        if (slots.empty()) return nullptr;
        k=valid(k);
        for (std::size_t i=home(k)&(slots.size()-1);slots[i].key;i=(i+1)&(slots.size()-1))
            if (slots[i].key==k) return &slots[i].value;
        return nullptr;
    }
    void put(std::uint64_t k,const T& v) {
        if ((used+1)*2>slots.size()) {
            std::vector<Slot> old(slots.empty() ? 64 : slots.size()*2);
            old.swap(slots);
            used=0;
            for (const Slot& s:old) if (s.key) place(s.key,s.value);
        }
        place(valid(k),v);
    }
    void clear() {
        if (!used) return;
        slots.assign(slots.size(),Slot{});
        used=0;
    }
    std::size_t size() const { return used; }
};
}

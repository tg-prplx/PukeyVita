#pragma once
#include "objects.hpp"
#include <cstdint>
#include <memory>
#include <vector>

// Objects nothing refers to any more: closed windows, ended tasks and abilities, glasses that are gone.
// The engine of the original collects them, here they stayed until the exit and took the last megabytes
// of the console in a long game (R087). Every owner of plain pointers to objects says what it holds in
// its mark(), all of them stand in collect.cpp: a new pointer member has to be added there.
namespace pv::vm {
class Marker {
public:
    explicit Marker(std::uint32_t round) : epoch(round) {}
    void add(pv::io::Instance* i) {
        if (!i || i->mark==epoch) return;
        i->mark=epoch;
        todo.push_back(i);
    }
    void value(pv::io::Value& v);
    void run();                                 // follows the references of everything added
    void unbind();                              // delegates forget what was not reached
    bool kept(const pv::io::Instance* i) const { return i && i->mark==epoch; }
    // Moves the objects that were not reached to `dead`.
    template<class T> void sweep(std::vector<std::unique_ptr<T>>& list,std::vector<std::unique_ptr<pv::io::Instance>>& dead) {
        std::size_t to=0;
        for (std::size_t k=0;k<list.size();++k) {
            if (list[k] && !kept(list[k].get())) { dead.push_back(std::move(list[k])); continue; }
            if (to!=k) list[to]=std::move(list[k]);
            ++to;
        }
        list.resize(to);
    }
    std::size_t reached=0;
private:
    std::uint32_t epoch;
    std::vector<pv::io::Instance*> todo;
    std::vector<pv::io::Value*> lists;          // multicast delegates
};
}

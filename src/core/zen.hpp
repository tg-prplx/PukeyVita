#pragma once
#include "core/iostore.hpp"

namespace pv::io {
struct Summary {
    U scriptBytes=0, scriptCount=0, nativeFlags=0;
    U packages=0, exports=0, imports=0, functions=0, blueprints=0, widgets=0;
    U scriptRefs=0, linkedRefs=0, appRefs=0, appPackages=0, uiRefs=0, engineRefs=0;
};
struct Classes {
    std::uint64_t id[6]{};
    struct Symbol { std::uint64_t key, parent; };
    static constexpr U capacity=65536;
    Symbol symbols[capacity]{};
    U slots[capacity*2]{};
    const Symbol* find(std::uint64_t key) const;
    std::uint64_t module(std::uint64_t key) const;
    U objects=0;
    bool resolve(const Byte* data,U length);
    bool inspect(const Byte* data,U available,U fileSize,Summary& total) const;
};
}

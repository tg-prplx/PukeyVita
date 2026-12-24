#pragma once
#include "core/mount.hpp"
#include "core/engine.hpp"

namespace pv::io {
void display(const Report& r,std::uint32_t* pixels, Layout layout);
unsigned version(const Report& r);
}

// ARM core integration test. The host supplies the packaged script, RAM and three surfaces.
#include "core/player.hpp"

// Test-only substitutes for the memory primitives normally provided by the OS.
// This file never links into the distributed application.
extern "C" void* __wrap_memset(void* d, int c, unsigned n) {
    auto* out = static_cast<volatile unsigned char*>(d);
    for (unsigned i=0;i<n;++i) out[i] = static_cast<unsigned char>(c);
    return d;
}
extern "C" void* __wrap_memcpy(void* d, const void* s, unsigned n) {
    auto* out = static_cast<volatile unsigned char*>(d);
    auto* in = static_cast<const unsigned char*>(s);
    for (unsigned i=0;i<n;++i) out[i] = in[i];
    return d;
}
extern "C" void* __wrap_memmove(void* d, const void* s, unsigned n) {
    if (reinterpret_cast<std::uintptr_t>(d) <= reinterpret_cast<std::uintptr_t>(s))
        return __wrap_memcpy(d,s,n);
    auto* out = static_cast<volatile unsigned char*>(d);
    auto* in = static_cast<const unsigned char*>(s);
    while (n) { --n; out[n] = in[n]; }
    return d;
}

int main() { return 0; }

extern "C" int arm_frames(const char* body, unsigned length, std::uint32_t* frames) {
    using namespace pv;
    Player app{};
    if (!app.script.parse(body,length)) return 1;
    const auto tap = [&](Input in) {
        app.advance(16667,in);
        app.advance(16667,{});
    };
    constexpr int area = width*height;
    Surface buffer{};
    const Input accept{0,0,true};
    if (!render(app,frames,width,Layout::abgr,buffer)) return 2;
    tap(accept);
    if (app.screen!=Screen::scene || app.node!=0) return 3;
    if (!render(app,frames+area,width,Layout::abgr,buffer)) return 4;
    tap(accept);
    if (app.node!=1) return 5;
    tap(accept);
    if (app.node!=3) return 6;
    if (!render(app,frames+area*2,width,Layout::abgr,buffer)) return 7;
    tap(accept);
    return app.screen==Screen::menu ? 0 : 8;
}

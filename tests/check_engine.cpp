#include "core/engine.hpp"
#include <cstdio>
#include <vector>

#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #test); return 1; } } while (0)

int main() {
    using namespace pv;
    Engine timing{};
    CHECK(timing.timing().peak == 0);
    timing.advance(2000,{});
    timing.advance(4000,{0,0,true});
    CHECK(timing.paused && timing.timing().median == 3000 && timing.timing().p95 == 4000);
    timing.advance(250001,{});
    CHECK(timing.filled == 2 && timing.timing().peak == 4000);
    for (unsigned i=1;i<=120;++i) timing.advance(100*i,{});
    CHECK(timing.filled == 120 && timing.timing().median == 6050);
    CHECK(timing.timing().p95 == 11400 && timing.timing().peak == 12000);
    timing.advance(500,{0,0,false,true});
    CHECK(timing.filled == 0 && timing.timing().median == 0);
    Engine a{}, b{};
    for (int i=0; i<1000; ++i) a.advance(1000,{1,-1});
    for (int i=0; i<20; ++i) b.advance(50000,{1,-1});
    CHECK(a.ticks == 60 && a.phase == 0 && b.ticks == a.ticks);
    CHECK(a.x == 580 && b.x == a.x && a.y == 138 && b.y == a.y);
    a.advance(100000,{1,0});
    CHECK(a.ticks == 64 && a.dropped == 2);
    a.advance(9000000000ULL,{});
    CHECK(a.gaps == 1 && a.ticks == 64 && a.phase == 0);
    a.advance(1000,{0,0,true});
    a.advance(50000,{0,0,true});
    CHECK(a.paused && a.ticks == 64);
    a.advance(17000,{});
    a.advance(17000,{0,0,true});
    CHECK(!a.paused && a.ticks == 65);
    a.advance(17000,{0,0,false,true});
    CHECK(a.ticks == 0 && !a.dropped && !a.gaps && !a.cursor);
    a.advance(17000,{0,0,false,true});
    CHECK(a.ticks == 1);
    // One simulated hour at exactly 60 Hz with fractional steps.
    Engine soak{};
    for (unsigned i=0; i<216000; ++i)
        soak.advance(i%3 == 0 ? 16666 : 16667, {-1,1});
    CHECK(soak.ticks == 216000 && !soak.phase && !soak.dropped && !soak.gaps);
    CHECK(soak.x == 62 && soak.y == 426 && soak.cursor == 0);
    constexpr int stride = width+16;
    constexpr unsigned guard = 0x12345678;
    std::vector<std::uint32_t> image(stride*(height+2), guard);
    auto* data = image.data()+stride;
    CHECK(!draw(a,nullptr,width,Layout::argb));
    CHECK(!draw(a,data,width-1,Layout::argb));
    CHECK(draw(soak,data,stride,Layout::argb));
    CHECK(data[0] == 0xff0b111c && data[34*stride+36] == 0xff51e6c6);
    CHECK(draw(soak,data,stride,Layout::abgr));
    CHECK(data[0] == 0xff1c110b && data[34*stride+36] == 0xffc6e651);
    for (int i=0; i<stride; ++i)
        CHECK(image[i] == guard && data[height*stride+i] == guard);
    for (int y=0; y<height; ++y)
        for (int x=width; x<stride; ++x) CHECK(data[y*stride+x] == guard);
    std::puts("Timing, pause, reset, simulated hour and frame guards passed.");
}

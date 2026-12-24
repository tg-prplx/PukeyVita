#include "core/player.hpp"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>
#include <string>

using namespace pv;
#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #test); return 1; } } while (0)

int main(int argc, char** argv) {
    CHECK(argc >= 2);
    Player app{};
    const Input accept{0,0,true}, down{0,1}, up{0,-1}, back{0,0,false,false,true};
    auto tap = [&](Input in) {
        app.advance(16667,in);
        app.advance(16667,{});
    };
    CHECK(!app.script.load(nullptr));
    for (auto bad : {"", "PV03\n", "WRONG\n1|TEST|A|0|B|M", "PV03\n1|AB||0|B|0",
                     "PV03\nA|TEST|GO|1|STOP|M", "PV03\n1|TEST|GO|9|STOP|M",
                     "PV03\n1|TEST|GO|0|STOP|ZZ", "PV03\n1|!|OK|M|NEXT|0"}) {
        CHECK(!app.script.parse(bad,std::strlen(bad)));
        CHECK(!app.script.count);
    }
    tap(accept);
    CHECK(app.screen==Screen::error);
    tap(back);
    CHECK(app.screen==Screen::menu);
    CHECK(app.script.load(argv[1]) && app.script.count==4);
    constexpr int stride = width+8;
    const unsigned guard = 0xff008877;
    std::vector<std::uint32_t> frames[2] = {std::vector<std::uint32_t>(stride*height,guard),
                                            std::vector<std::uint32_t>(stride*height,guard)};
    Surface surfaces[2]{};
    auto compare = [&](const char* snapshot) {
        for (int i=0;i<2;++i) {
            for (int pass=0;pass<2;++pass)
                if (!render(app,frames[i].data(),stride,i ? Layout::abgr : Layout::argb,surfaces[i])) return false;
        }
        for (int y=0;y<height;++y) for (int x=0;x<stride;++x) {
            const auto idx = y*stride+x;
            const auto a=frames[0][idx], b=frames[1][idx];
            if (x>=width) { if (a!=guard || b!=guard) return false; }
            else if (x<450 && y<520 && (app.screen==Screen::scene || y<400)) {
                if ((a&0xff00ff00)!=(b&0xff00ff00) || (a&255)!=((b>>16)&255) ||
                    ((a>>16)&255)!=(b&255)) return false;
            }
        }
        if (argc>2 && snapshot) {
            std::ofstream out(snapshot,std::ios::binary);
            for (int y=0;y<height;++y)
                out.write(reinterpret_cast<const char*>(frames[0].data()+y*stride),width*4);
            if (!out) return false;
            std::string path(snapshot);
            path.replace(path.size()-4,4,"rgba");
            std::ofstream vita(path,std::ios::binary);
            for (int y=0;y<height;++y)
                vita.write(reinterpret_cast<const char*>(frames[1].data()+y*stride),width*4);
            if (!vita) return false;
        }
        return true;
    };
    CHECK(compare("menu.bgra"));
    for (int i=0;i<60;++i) app.advance(16667,accept);
    CHECK(app.screen==Screen::scene && app.node==0);
    CHECK(compare("scene.bgra"));
    app.advance(16667,{});
    tap(down);
    tap(accept);
    CHECK(app.node==2);
    tap(down);
    tap(accept);
    CHECK(app.node==1);
    tap(accept);
    CHECK(app.node==3);
    CHECK(compare("end.bgra"));
    tap(accept);
    CHECK(app.screen==Screen::menu && compare(nullptr));
    for (int i=0;i<100;++i) {
        tap(accept);
        CHECK(app.screen==Screen::scene);
        tap(back);
        tap(down);
        tap(accept);
        CHECK(app.screen==Screen::probe && !app.engine.paused);
        if (!i) CHECK(compare(nullptr));
        tap(back);
        CHECK(app.screen==Screen::menu);
    }
    CHECK(compare(nullptr));
    app.advance(999999,accept);
    app.advance(16667,accept);
    CHECK(app.screen==Screen::menu);
    tap(up);
    CHECK(app.selected==2);
    tap(accept);
    CHECK(app.screen==Screen::quit);
    std::puts("Scene graph, validation, input, 100 returns and surface guards passed.");
}

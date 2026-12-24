#pragma once
#include "core/engine.hpp"
#include "core/gfx.hpp"
#include <algorithm>
#include <cstdlib>
#include <memory>

namespace pv {
namespace graphics {
using Pixel = std::uint32_t;
constexpr Pixel ink=0x0b111c, panel=0x121e2e, grid=0x233349, white=0xeaf3fc;
constexpr Pixel cyan=0x51e6c6, muted=0x92aac5, orange=0xffac62;

// Five columns per glyph, low bit on top. Only the diagnostic alphabet.
inline constexpr unsigned char font[][5] = {
    {62,81,73,69,62},{0,66,127,64,0},{98,81,73,73,70},{34,65,73,73,54},
    {24,20,18,127,16},{39,69,69,69,57},{62,73,73,73,50},{1,113,9,5,3},
    {54,73,73,73,54},{38,73,73,73,62},
    {126,9,9,9,126},{127,73,73,73,54},{62,65,65,65,34},{127,65,65,34,28},
    {127,73,73,73,65},{127,9,9,9,1},{62,65,73,73,122},{127,8,8,8,127},
    {0,65,127,65,0},{32,64,65,63,1},{127,8,20,34,65},{127,64,64,64,64},
    {127,2,12,2,127},{127,4,8,16,127},{62,65,65,65,62},{127,9,9,9,6},
    {62,65,81,33,94},{127,9,25,41,70},{38,73,73,73,50},{1,1,127,1,1},
    {63,64,64,64,63},{31,32,64,32,31},{127,32,24,32,127},{99,20,8,20,99},
    {3,4,120,4,3},{97,81,73,69,67}
};

struct Canvas {
    Pixel* base;
    int pitch;
    Layout layout;
    // Diagnostic 2D drawing is recorded into a command list and filled by the CPU backend
    // (the same rectangles as the former direct writes; flushed at the end of the Canvas scope).
    std::unique_ptr<gfx::Frame> frame;
    Canvas(Pixel* b, int p, Layout l) : base(b), pitch(p), layout(l), frame(new gfx::Frame()) {}
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;
    ~Canvas() {
        if (frame && base) gfx::cpu::fillCanvas(*frame, base, pitch);
    }
    void box(int x, int y, int w, int h, Pixel rgb) {
        if (!frame) return;
        const Pixel color = 0xff000000u | (layout == Layout::argb ? rgb :
            ((rgb & 255) << 16) | (rgb & 0xff00) | (rgb >> 16));
        const int right = std::min(x+w, width), end = std::min(y+h, height);
        x = std::max(x, 0);
        if (x >= right) return;
        const int y0 = std::max(0, y);
        if (end <= y0) return;
        gfx::Quad2D q;
        q.kind = gfx::QuadKind::CanvasBox;
        q.pixel = color;
        q.clipX0 = x; q.clipX1 = right;
        q.clipY0 = y0; q.clipY1 = end;
        frame->addQuad(std::move(q));
    }
    void text(int x, int y, const char* s, int size, Pixel color) {
        for (; *s; ++s, x += 6*size) {
            if (*s == ' ') continue;
            auto ch = static_cast<unsigned char>(*s);
            if (ch>='a' && ch<='z') ch=static_cast<unsigned char>(ch-'a'+'A');
            if (ch=='_') { box(x,y+size*6,5*size,size,color); continue; }
            const unsigned char* glyph = nullptr;
            if (ch >= '0' && ch <= '9') glyph = font[ch-'0'];
            else if (ch >= 'A' && ch <= 'Z') glyph = font[ch-'A'+10];
            else if (ch=='.' || ch=='/' || ch==':') {
                static constexpr unsigned char marks[][5]={{0,96,96,0,0},{64,48,8,6,1},{0,54,54,0,0}};
                glyph=marks[ch=='.' ? 0 : ch=='/' ? 1 : 2];
            }
            else continue;
            for (int i=0; i<5; ++i)
                for (int j=0; j<7; ++j)
                    if ((glyph[i] >> j) & 1) box(x+i*size,y+j*size,size,size,color);
        }
    }
    void number(int x, int y, unsigned value, int size, Pixel color) {
        char buf[11]{};
        int pos = 10;
        do {
            buf[--pos] = static_cast<char>('0' + value%10);
            value /= 10;
        } while (value);
        text(x, y, buf+pos, size, color);
    }
};
}
}

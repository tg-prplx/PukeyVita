#include "core/canvas.hpp"
namespace pv {
using namespace graphics;
bool draw(const Engine& e, Pixel* pixels, int pitch, Layout layout, VideoBuffer* cache) {
    if (!pixels || pitch < width || pitch > 4096) return false;
    Canvas c{pixels,pitch,layout};
    const bool abgr = layout == Layout::abgr;
    if (cache && cache->base == pixels && cache->pitch == pitch && cache->abgr == abgr) {
        // This surface still contains its previous frame, possibly two flips ago.
        c.box(52,cache->y,576,1,panel);
        c.box(cache->x,136,1,294,panel);
        c.box(cache->x-17,cache->y-17,35,35,panel);
        c.box(808,42,108,21,ink);
        c.box(674,144,240,136,panel);
        c.box(776,308,120,110,panel);
        c.box(36,478,888,55,ink);
    } else {
        c.box(0,0,width,height,ink);
        c.box(36,34,6,30,cyan);
        c.text(60,35,"PUKEYVITA",4,white);
        c.text(306,43,"ENGINE PROBE   03",2,muted);
        c.box(36,93,608,367,panel);
        c.box(664,93,260,367,panel);
    }
    if (cache) *cache = {pixels,pitch,e.x,e.y,abgr};
    c.text(808,42,e.paused ? "PAUSED" : "ACTIVE",3,e.paused ? orange : cyan);
    c.text(58,113,"INPUT",2,muted);
    for (int x=68; x<=612; x+=32)
        for (int y=154; y<=410; y+=32) c.box(x,y,3,3,grid);
    c.box(52,e.y,576,1,grid);
    c.box(e.x,136,1,294,grid);
    const int radius = 11 + std::abs(static_cast<int>(e.ticks%60)-30)/5;
    for (int i=-radius; i<=radius; ++i) {
        const int span = radius-std::abs(i);
        c.box(e.x-span,e.y+i,2*span+1,1,e.paused ? orange : cyan);
    }
    c.box(e.x-4,e.y-4,9,9,ink);
    c.text(686,113,"FRAME MS",2,muted);
    const unsigned last = e.frame_us[(e.cursor+samples-1)%samples];
    c.number(686,144,(last+500)/1000,5,white);
    for (int i=0; i<samples; ++i) {
        const unsigned us = e.frame_us[(e.cursor+i)%samples];
        const int h = static_cast<int>(std::min(us/500,80u));
        c.box(674+2*i,280-h,1,h,us>20000 ? orange : cyan);
    }
    c.box(674,281,240,1,grid);
    c.text(686,308,"TICKS",2,muted);
    c.number(776,308,e.ticks,2,white);
    c.text(686,356,"DROPS",2,muted);
    c.number(776,356,e.dropped,2,e.dropped ? orange : white);
    c.text(686,404,"GAPS",2,muted);
    c.number(776,404,e.gaps,2,e.gaps ? orange : white);
    const Timing t = e.timing();
    c.text(36,495,"MED",2,muted);
    c.number(88,495,(t.median+500)/1000,2,white);
    c.text(160,495,"P95",2,muted);
    c.number(212,495,(t.p95+500)/1000,2,white);
    c.text(284,495,"MAX",2,muted);
    c.number(336,495,(t.peak+500)/1000,2,white);
    c.text(390,495,"MS",2,muted);
    if (e.ram_mib >= 0 && e.cdram_mib >= 0) {
        c.text(482,495,"FREE MIB   RAM",2,muted);
        c.number(666,495,static_cast<unsigned>(e.ram_mib),2,cyan);
        c.text(744,495,"CDRAM",2,muted);
        c.number(834,495,static_cast<unsigned>(e.cdram_mib),2,cyan);
    } else c.text(692,495,"FIXED STEP   60 HZ",2,cyan);
    return true;
}
}

#include "core/player.hpp"
#include "core/canvas.hpp"

namespace pv {
namespace {
using namespace graphics;

Pixel mix(Pixel a, Pixel b, int n, int d) {
    Pixel out = 0;
    for (unsigned shift : {0u,8u,16u}) {
        int f = (a>>shift)&255, t = (b>>shift)&255;
        out |= static_cast<Pixel>(f+(t-f)*n/d) << shift;
    }
    return out;
}

void landscape(Canvas& c, unsigned art) {
    const bool dusk = !art;
    const bool lit = art >= 2;
    const Pixel sky = dusk ? 0x343568 : 0x0d152f;
    const Pixel low = dusk ? 0xffae70 : 0x6988ac;
    const Pixel far = dusk ? 0x934d68 : 0x334674;
    const Pixel base = 0x0b1629, rock = 0x15233c;
    const Pixel glow = dusk ? 0xffe6a1 : 0xcef5ef;
    unsigned seed = 316;
    auto random = [&] (int n) {
        seed = 1664525u*seed + 1013904223u;
        return static_cast<int>((seed>>9)%n);
    };
    for (int y=0;y<312;y+=4)
        c.box(0,y,width,4,y<184 ? mix(sky,far,y,184) : mix(far,low,y-184,128));
    for (int i=0;i<116;++i) {
        int x=random(width), y=random(192);
        c.box(x,y,2,2,mix(sky,glow,random(7)+2,10));
        if (i%24==0) { c.box(x-3,y,8,2,glow); c.box(x,y-3,2,8,glow); }
    }
    const int sun = dusk ? 633 : 568, top = dusk ? 180 : 113;
    const int r = dusk ? 72 : 40;
    for (int y=-r;y<=r;y+=2) {
        int x=r;
        while (x*x+y*y>r*r) --x;
        if (dusk && y>25 && y%14==0) continue;
        c.box(sun-x,top+y,x*2,2,glow);
    }
    for (int i=0;i<22;++i) {
        int x=random(width), y=random(122)+140;
        // Keep generator calls sequenced across ARM GCC and MSVC.
        const int length = random(124)+14;
        const int thickness = random(3)+1;
        c.box(x,y,length,thickness,mix(far,low,(y-110),180));
    }
    for (int layer=0;layer<3;++layer) {
        const Pixel color = mix(far,rock,layer+1,4);
        int y1=244+layer*20;
        for (int x=0;x<width;x+=80) {
            const int y2=214+layer*24+random(43);
            for (int j=0;j<80;j+=4) {
                int y=y1+(y2-y1)*j/80+random(6);
                c.box(x+j,y,4,314-y,color);
            }
            y1=y2;
        }
    }
    for (int y=312;y<height;y+=4) {
        c.box(0,y,width,4,mix(mix(far,low,1,3),base,std::min(170,y-312),170));
        for (int i=0;i<6;++i) {
            const int x=random(960);
            const int length = random(80)+8;
            const int intensity = random(4)+1;
            c.box(x,y,length,2,mix(rock,low,intensity,10));
        }
        if (y<430) {
            const int dx=random(40)+10;
            c.box(sun-dx+random(24),y,dx*2,2,mix(glow,far,(y-312),146));
        }
    }
    // A coastal headland and a striped lighthouse, drawn in screen coordinates.
    for (int x=656;x<960;x+=4) {
        const int edge=std::max(0,746-x);
        const int y=285+edge*edge/76+random(8)+std::max(0,x-806)/3;
        c.box(x,y,4,544-y,rock);
        c.box(x,y,4,4,far);
        c.box(x,y+random(85)+22,4,264,base);
    }
    if (lit) for (int i=0;i<280;i+=4)
        c.box(775-i,153-i/8,4,4+i/4,mix(0xffdf82,far,i,280));
    for (int y=174;y<296;++y) {
        int w=14+(y-174)/12;
        Pixel wall = ((y-174)/26)%2 ? 0xb44a45 : 0xffd69a;
        c.box(783-w,y,w*2,1,wall);
        c.box(786,y,w-3,1,mix(wall,rock,2,3));
    }
    c.box(760,166,46,9,base);
    c.box(769,141,28,25,base);
    c.box(773,145,20,17,lit ? 0xfff8b1 : dusk ? orange : far);
    c.box(782,144,2,19,base);
    for (int j=0;j<10;++j) c.box(783-2*j,123+2*j,4*j+2,2,base);
    c.box(782,107,3,22,base);
    c.box(773,268,10,26,base);
    c.box(776,211,6,12,base);
    for (int x=850;x<960;x+=20) {
        int y=178+random(65);
        for (int j=0;j<150;j+=4) {
            int w=2+j/7+(j%36)/3;
            c.box(x-w,y+j,2*w,4,base);
        }
    }
    if (art==3) {
        c.box(485,329,72,8,base);
        c.box(508,318,30,11,rock);
        c.box(515,301,3,18,base);
        c.box(514,299,5,4,glow);
        c.box(531,320,5,4,glow);
    }
    for (int x=0;x<width;x+=4) {
        int y=482-random(9)-std::max(0,395-x)/4-std::max(0,x-555)/3;
        c.box(x,y,4,height-y,base);
    }
}

void option(Canvas& c,int x,int y,int w,const char* label,bool active) {
    c.box(x,y,w,42,active ? cyan : 0x192a40);
    c.box(x+14,y+18,6,6,active ? ink : muted);
    c.text(x+34,y+14,label,2,active ? ink : white);
}

void compose(const Player& app, Canvas& c, bool vita) {
    const bool scene = app.screen == Screen::scene;
    landscape(c,scene ? app.script.nodes[app.node].art : 0);
    if (scene) {
        const auto& node = app.script.nodes[app.node];
        c.box(36,30,247,36,ink);
        c.text(50,41,"TEST SCENE",2,cyan);
        c.number(247,41,app.node+1,2,white);
        c.box(36,362,888,144,ink);
        c.box(36,362,6,144,cyan);
        c.text(62,382,node.line,3,white);
        for (int i=0;i<2;++i)
            option(c,62,414+i*44,422,node.labels[i],i==app.selected);
        c.text(551,430,vita ? "CROSS   SELECT" : "ENTER   SELECT",2,muted);
        c.text(551,474,vita ? "CIRCLE  MENU" : "ESC     MENU",2,muted);
    } else {
        c.box(44,58,397,393,ink);
        c.box(44,58,6,393,cyan);
        c.text(78,99,"PUKEYVITA",6,white);
        c.text(79,165,"STANDALONE TEST   03",2,cyan);
        if (app.screen==Screen::error) {
            c.text(78,255,"SCENE DATA ERROR",2,orange);
            c.text(78,316,vita ? "CIRCLE   MENU" : "ESC   MENU",2,white);
            return;
        }
        const char* labels[]{"TEST SCENE","DIAGNOSTICS","EXIT"};
        for (int i=0;i<3;++i) option(c,78,225+i*55,324,labels[i],app.selected==i);
        c.text(78,411,vita ? "CROSS   SELECT" : "ENTER   SELECT",2,muted);
    }
}
}

bool render(const Player& app, std::uint32_t* dst, int pitch, Layout layout, Surface& surface) {
    if (!dst || pitch<width || pitch>4096) return false;
    if (app.screen==Screen::probe) {
        if (surface.revision!=app.revision) surface.probe = {};
        surface.revision = app.revision;
        surface.pointer = nullptr;
        return draw(app.engine,dst,pitch,layout,&surface.probe);
    }
    if (surface.revision==app.revision && surface.pointer==dst &&
        surface.layout==layout && surface.stride==pitch) return true;
    Canvas c{dst,pitch,layout};
    compose(app,c,layout==Layout::abgr);
    surface = {{},app.revision,dst,layout,pitch};
    return true;
}
}

#include "core/engine.hpp"
#include "core/gfx.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

using namespace pv;
using Image = std::vector<std::uint32_t>;

static void step(Engine& e, unsigned i) {
    const int dx = (i/145)%2 ? 1 : -1;
    const int dy = (i/85)%2 ? 1 : -1;
    e.advance(i%101==0 ? 240000 : 16667, {dx,dy,i%151==47,i==412});
    if (i%37==0) e.ram_mib = e.cdram_mib = 31;
    if (i%37==20) e.ram_mib = -1;
}

static double bench(bool reuse) {
    Engine e{};
    Image image(width*height);
    VideoBuffer cache{};
    constexpr unsigned frames = 800;
    const auto start = std::chrono::steady_clock::now();
    for (unsigned i=0; i<frames; ++i) {
        step(e,i);
        draw(e,image.data(),width,Layout::abgr,reuse ? &cache : nullptr);
    }
    const auto elapsed = std::chrono::steady_clock::now()-start;
    return std::chrono::duration<double,std::micro>(elapsed).count()/frames;
}

// A shaken camera moves the cached 3D background (gfx::moveBackdrop, R080). Points at the mean
// depth, seen by the shaken camera, must land where the base camera has drawn them.
static bool shakenBackground() {
    constexpr int w = 960, h = 540;
    constexpr double depth = 400;
    auto place = [](const gfx::Camera3D& c, const double p[3], double& x, double& y) {
        double r = 0, u = 0, f = 0;
        const double d[3] = {p[0]-c.x, p[1]-c.y, p[2]-c.z};
        for (int k=0;k<3;++k) { r += d[k]*c.r[k]; u += d[k]*c.u[k]; f += d[k]*c.f[k]; }
        x = 0.5 + c.focal*r/f/w;
        y = 0.5 - c.focal*u/f/h;
    };
    const auto base = gfx::makeCamera3D(10,-20,150,30,-8,0,60,w,h);
    gfx::Backdrop b;
    gfx::moveBackdrop(b,base,base,depth);
    if (b.moved) return false;
    const double shakes[][6] = {{0,0,0,0,0.8,0.3},{0,0,0,0,-0.8,-0.3},{0,0,0,1,0,0},{0,0,0,0,0,1.5},{3,-2,4,0,0,0},{1,2,-3,0.5,-0.5,0.7}};
    double worst = 0, largest = 0;
    for (const auto& s : shakes) {
        const auto cam = gfx::makeCamera3D(10+s[0],-20+s[1],150+s[2],30+s[3],-8+s[4],s[5],60,w,h);
        gfx::moveBackdrop(b,base,cam,depth);
        if (!b.moved) return false;
        for (int j=0;j<=8;++j) for (int i=0;i<=8;++i) {
            const double tx = i/8.0, ty = j/8.0;
            const double right = (tx-0.5)*w/cam.focal*depth, up = (0.5-ty)*h/cam.focal*depth;
            double p[3];
            const double at[3] = {cam.x,cam.y,cam.z};
            for (int k=0;k<3;++k) p[k] = at[k] + cam.f[k]*depth + cam.r[k]*right + cam.u[k]*up;
            double sx, sy, bx, by;
            place(cam,p,sx,sy);
            place(base,p,bx,by);
            if (std::fabs(sx-tx)>1e-9 || std::fabs(sy-ty)>1e-9) return false;
            float u, v;
            gfx::backdropPlace(b,tx,ty,u,v);
            worst = std::max({worst,std::fabs(u-bx)*w,std::fabs(v-by)*h});
            largest = std::max({largest,std::fabs(tx-bx)*w,std::fabs(ty-by)*h});
        }
    }
    std::printf("Shaken background: moved up to %.1f px, error %.2f px\n",largest,worst);
    return largest>5 && worst<0.01;
}

// The shader takes the curve of the backdrop from a polynomial, the CPU takes the curve (R083).
static bool toneOfBackdrop() {
    double worst = 0;
    for (const float haze : {0.0f, 0.003f, 0.019f, 0.033f}) for (const float contrast : {1.0f, 1.1f}) {
        gfx::SceneTone tone;
        tone.exposure = 0.86f; tone.contrast = contrast;
        tone.haze[0] = haze;
        float p[6];
        gfx::toneCurve(tone,0,p);
        double last = -1;
        for (int i=0;i<256;++i) {
            const double c = i/255.0, exact = gfx::toneOf(tone,0,c);
            const double fast = std::max(0.0,std::min(1.0,p[0]+c*(p[1]+c*(p[2]+c*(p[3]+c*(p[4]+c*double(p[5])))))));
            worst = std::max(worst,std::fabs(fast-exact)*255);
            if (exact<last) return false;
            last = exact;
        }
    }
    double edge = 0;                                    // the lifted backdrop under the fade
    for (const double y : {0.1, 0.5, 0.9}) {
        const double q = 1.3, k = std::pow(q,2.4);
        edge = std::max(edge,std::fabs(gfx::vignetteLift(y,q)*gfx::vignetteFade(q)-y/(y+(1-y)*k)));
    }
    std::printf("Backdrop tone: polynomial within %.1f of 255, edges within %.4f\n",worst,edge);
    return worst<4 && edge<1e-6 && gfx::darkFade(0.5,1)==1 && gfx::darkFade(1.4,0)==1 && gfx::darkFade(1.4,1)<0.14;
}

int main(int argc, char**) {
    if (argc>1) {
        double full[7], cached[7];
        for (int i=0;i<7;++i) {
            if (i%2) { cached[i]=bench(true); full[i]=bench(false); }
            else { full[i]=bench(false); cached[i]=bench(true); }
        }
        std::sort(full,full+7);
        std::sort(cached,cached+7);
        std::printf("Median CPU us/frame over 7 x 800: full %.2f cached %.2f ratio %.2fx\n",
                    full[3],cached[3],full[3]/cached[3]);
        return 0;
    }
    constexpr int stride = width+16;
    Image ref(stride*height);
    Image buf[2] = {ref,ref};
    VideoBuffer cache[2]{};
    Engine e{};
    for (unsigned i=0; i<640; ++i) {
        step(e,i);
        const unsigned k = i%2;
        const Layout layout = (i/173)%2 ? Layout::abgr : Layout::argb;
        if (i==32) { e.x=62; e.y=138; e.ticks=0; }
        if (i==33) { e.x=618; e.y=426; e.ticks=0; }
        if (i==104) { e.dropped=12345678; e.gaps=9876543; }
        if (i==105) { e.dropped=1; e.gaps=3; }
        if (!draw(e,ref.data(),stride,layout) ||
            !draw(e,buf[k].data(),stride,layout,&cache[k]) || ref!=buf[k]) {
            std::fprintf(stderr,"render mismatch at frame %u\n",i);
            return 1;
        }
    }
    std::puts("640 alternating frames matched pixel for pixel.");
    if (!shakenBackground()) { std::fputs("shaken background is wrong\n",stderr); return 1; }
    if (!toneOfBackdrop()) { std::fputs("tone of the backdrop is wrong\n",stderr); return 1; }
}

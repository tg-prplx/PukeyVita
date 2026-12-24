#include "core/canvas.hpp"
#include "core/data_view.hpp"
#include "core/game.hpp"
#include "core/watchdog.hpp"
#include "core/gfx.hpp"
#include "platform/vita_gxm.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/rng.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/touch.h>

// newlib heap of the application (default 32 MiB): decoded textures, fonts and objects. Seven minutes
// of play filled 108 MB of it while nothing was left outside for the GPU, movies and sound (R085).
extern "C" { unsigned int _newlib_heap_size_user = 160u*1024u*1024u; }

namespace {
int watchdogThread(SceSize, void*) { pv::watchdog::runLoop(); return 0; }
constexpr unsigned bufferBytes = 2*1024*1024;
static_assert(pv::width*pv::height*sizeof(std::uint32_t)<=bufferBytes);
constexpr auto root="ux0:data/PukeyVita/Paks";
// Optional: schema.txt made by tools/reflect.py from the owner's Win64 EXE on a PC.
constexpr auto schema="ux0:data/PukeyVita/schema.txt";
constexpr auto verified="ux0:data/PukeyVita/verified.txt";  // full check marker (R049)
constexpr auto save="ux0:data/PukeyVita/save.bin";          // save data (MainGame::savePath)
// Scripted controller input for tests/emulator (R053/R061): lines "<seconds> <button>"
// relative to the start of the game session. buttons: cross circle square triangle
// up down left right l r start select; "<button>:<seconds>" holds it.
constexpr auto inputScript="ux0:data/PukeyVita/input.txt";
// Optional diagnostics: trace.txt enables the VM/media trace written to trace.log.
constexpr auto traceFlag="ux0:data/PukeyVita/trace.txt";
constexpr auto traceLog="ux0:data/PukeyVita/trace.log";
constexpr unsigned quit=SCE_CTRL_START|SCE_CTRL_SELECT;
struct ScriptKey { double t; unsigned buttons; double hold; };
unsigned buttonMask(const char* name) {
    char word[32];
    std::size_t n=0;
    for (; name[n] && n+1<sizeof(word); ++n) word[n]=char(std::tolower(static_cast<unsigned char>(name[n])));
    word[n]='\0';
    if (!std::strcmp(word,"cross")) return SCE_CTRL_CROSS;
    if (!std::strcmp(word,"circle")) return SCE_CTRL_CIRCLE;
    if (!std::strcmp(word,"square")) return SCE_CTRL_SQUARE;
    if (!std::strcmp(word,"triangle")) return SCE_CTRL_TRIANGLE;
    if (!std::strcmp(word,"up")) return SCE_CTRL_UP;
    if (!std::strcmp(word,"down")) return SCE_CTRL_DOWN;
    if (!std::strcmp(word,"left")) return SCE_CTRL_LEFT;
    if (!std::strcmp(word,"right")) return SCE_CTRL_RIGHT;
    if (!std::strcmp(word,"start")) return SCE_CTRL_START;
    if (!std::strcmp(word,"select")) return SCE_CTRL_SELECT;
    if (!std::strcmp(word,"l")) return SCE_CTRL_LTRIGGER;
    if (!std::strcmp(word,"r")) return SCE_CTRL_RTRIGGER;
    return 0;
}
int loadScript(ScriptKey* keys,int max) {
    int count=0;
    std::FILE* f=std::fopen(inputScript,"rb");
    if (!f) return 0;
    char line[256];
    while (count<max && std::fgets(line,sizeof(line),f)) {
        double t=0;
        char word[64]={};
        if (std::sscanf(line,"%lf %63s",&t,word)!=2 || t<0) continue;
        double keep=0;
        if (char* colon=std::strchr(word,':')) { *colon='\0'; keep=std::atof(colon+1); }
        const unsigned mask=buttonMask(word);
        if (!mask) continue;
        int at=count++;
        while (at>0 && keys[at-1].t>t) { keys[at]=keys[at-1]; --at; }
        keys[at]={t,mask,keep};
    }
    std::fclose(f);
    return count;
}
// Small on-screen note (diagnostic font) drawn by the CPU loader/fallback path.
void notice(std::uint32_t* pixels,const char* text) {
    pv::graphics::Canvas c{pixels,pv::width,pv::Layout::abgr};
    c.text(8,6,text,2,pv::graphics::orange);
}
int run() {
    using namespace pv;
    static io::Mount mount;
    const auto block = sceKernelAllocMemBlock("pv_display", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                             2*bufferBytes,nullptr);
    if (block<0) return 2;
    void* memory=nullptr;
    if (sceKernelGetMemBlockBase(block,&memory)<0 || !memory) return 3;
    unsigned back=0, lastButtons=0, drawn=~0u;
    // The default mode is digital: the sticks are always in the middle (R084).
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG_WIDE);
    // SELECT at startup ignores the verification marker and forces a full check (R049).
    SceCtrlData bootPad{};
    if (sceCtrlPeekBufferPositive(0,&bootPad,1)>0 && (bootPad.buttons&SCE_CTRL_SELECT))
        std::remove(verified);
    mount.begin(root,schema,verified);
    // Rendering backend selection (R035): GXM (runtime Cg via ur0:data/libshacccg.suprx or
    // cached .gxp files) with automatic fallback to the CPU reference rasterizer.
    // Diagnostics (R050): cpu.txt forces the CPU rasterizer; gxmtest.txt draws GXM test frames.
    bool forceCpu = false, gxmTest = false;
    if (std::FILE* f = std::fopen("ux0:data/PukeyVita/cpu.txt", "rb")) { std::fclose(f); forceCpu = true; }
    if (std::FILE* f = std::fopen("ux0:data/PukeyVita/gxmtest.txt", "rb")) { std::fclose(f); gxmTest = true; }
    // Safe mode (R052): space-separated flags nopost / no3d / notex.
    unsigned gxmSafe = 0;
    if (std::FILE* f = std::fopen("ux0:data/PukeyVita/gxmsafe.txt", "rb")) {
        char word[64];
        while (std::fscanf(f, "%63s", word) == 1) {
            if (std::strcmp(word, "nopost") == 0) gxmSafe |= platform::GxmSafeNoPost;
            else if (std::strcmp(word, "no3d") == 0) gxmSafe |= platform::GxmSafeNo3d;
            else if (std::strcmp(word, "notex") == 0) gxmSafe |= platform::GxmSafeNoTex;
        }
        std::fclose(f);
    }
    platform::gxmSetSafeMode(gxmSafe);
    std::string gxmError;
    gfx::Backend* gxm = nullptr;
    if (forceCpu && !gxmTest) gxmError = "forced by cpu.txt";
    else gxm = platform::startGxm(&gxmError);
    if (gxm) gfx::setBackend(gxm);
    // FPS / build / render timing overlay: fps.txt, or L + R + SELECT in the game.
    if (std::FILE* f = std::fopen("ux0:data/PukeyVita/fps.txt", "rb")) { std::fclose(f); gfx::setOverlayEnabled(true); }
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    if (!gxm) {
        if (std::FILE* f = std::fopen("ux0:data/PukeyVita/gxm.log", "ab")) {
            std::fprintf(f, "GXM unavailable, CPU fallback: %s\n", gxmError.c_str());
            std::fclose(f);
        }
    }
    if (gxm && gxmTest) {
        // GXM test mode (R050): 2 seconds per step, background colour names the step
        // (A red, B green, C blue, D yellow). START+SELECT exits.
        const auto testStart = sceKernelGetProcessTimeWide();
        for (;;) {
            SceCtrlData pad{};
            const int read = sceCtrlPeekBufferPositive(0, &pad, 1);
            if (read > 0 && (pad.buttons & quit) == quit) break;
            const unsigned step = unsigned((sceKernelGetProcessTimeWide() - testStart) / 2000000) % 4u;
            platform::gxmTestFrame(gxm, int(step));
            gxm->present();
            if (sceDisplayWaitVblankStart() < 0) return 8;
        }
        return 0;
    }
    bool busy=true, started=false;
    // The game (R022): after mounting, the start map's level script runs on the Blueprint VM;
    // its widgets are drawn on the CPU at 960x540 (scale 0.5) in the middle of the screen.
    std::unique_ptr<game::Game> session;
    ScriptKey script[256]={};
    const int scriptCount=loadScript(script,256);
    int scriptNext=0;
    long long scriptStart=0;
    std::FILE* traceFile=nullptr;
    unsigned frame=0;
    // Front touch: a tap is a click, a drag turns the view while walking.
    bool touched=false, dragged=false;
    double touchX=0, touchY=0, touchFromX=0, touchFromY=0;
    unsigned fpsFrames=0;
    auto fpsStart=sceKernelGetProcessTimeWide();
    auto last=sceKernelGetProcessTimeWide();
    for (;;) {
        SceCtrlData pad{};
        int read=sceCtrlPeekBufferPositive(0,&pad,1);
        if (read<0) return 4;
        const auto now=sceKernelGetProcessTimeWide();
        // Scripted input (input.txt): release each synthetic press on the following frame.
        if (session && scriptStart && scriptNext<scriptCount) {
            const double elapsed=double(now-scriptStart)/1e6;
            unsigned mask=0;
            while (scriptNext<scriptCount && elapsed>=script[scriptNext].t) {
                mask|=script[scriptNext].buttons;
                if (traceFile) {
                    std::fprintf(traceFile,"input %.2f btn 0x%x\n",elapsed,mask);
                    std::fflush(traceFile);
                }
                ++scriptNext;
            }
            if (mask) { pad.buttons|=mask; if (!read) read=1; }
        }
        for (int k=0;session && scriptStart && k<scriptNext;++k)
            if (script[k].hold>0 && double(now-scriptStart)/1e6<script[k].t+script[k].hold) pad.buttons|=script[k].buttons;
        double dt=double(now-last)/1e6;
        if (now-last>1000000) { drawn=~0u; dt=1.0/30; }   // resume after sleep: no long jump
        last=now;
        unsigned pressed=0;
        if (read) {
            pressed=pad.buttons & ~lastButtons;
            lastButtons=pad.buttons;
            if ((pad.buttons&quit)==quit) break;
            if (!session && (pressed&SCE_CTRL_CIRCLE)) break;
            if (!busy && !session && (pressed&SCE_CTRL_CROSS)) {
                mount.begin(root,schema,verified);
                started=false;
                drawn=~0u;
                busy=true;
            }
        }
        // Analog sticks (R035): 0..255 with 128 centre, radial dead zone 0.2, Y up = +1, same
        // [-1..1] axes as check_ui --stick (lx right, ly forward, rx right, ry up).
        double lx=0,ly=0,rx=0,ry=0;
        if (read && traceFile) {
            // Raw sticks in the trace (R084): a dead stick is told from a script that does not walk.
            static int shownX=-1, shownY=-1;
            if (std::abs(int(pad.lx)-shownX)>40 || std::abs(int(pad.ly)-shownY)>40) {
                shownX=pad.lx; shownY=pad.ly;
                SceCtrlPadInputMode mode=SCE_CTRL_MODE_DIGITAL;
                const int got=sceCtrlGetSamplingMode(&mode);
                std::fprintf(traceFile,"pad left %d %d right %d %d mode %d (%d) walk %d\n",int(pad.lx),int(pad.ly),
                             int(pad.rx),int(pad.ry),int(mode),got,int(session && session->canWalk()));
                std::fflush(traceFile);
            }
        }
        if (read) {
            auto axis=[](unsigned char raw) { return std::max(-1.0,std::min(1.0,(double(raw)-128.0)/127.0)); };
            lx=axis(pad.lx); ly=-axis(pad.ly); rx=axis(pad.rx); ry=-axis(pad.ry);
            auto dead=[](double& x,double& y) {
                const double m=std::hypot(x,y);
                if (m<0.2) { x=0; y=0; return; }
                const double k=std::min(1.0,(m-0.2)/0.8)/m;
                x*=k; y*=k;
            };
            dead(lx,ly); dead(rx,ry);
        }
        // While walking the cross walks too, for sticks that are worn out.
        const bool walk=session && session->canWalk();
        if (walk && !lx && !ly) {
            lx=double((lastButtons&SCE_CTRL_RIGHT)!=0)-double((lastButtons&SCE_CTRL_LEFT)!=0);
            ly=double((lastButtons&SCE_CTRL_UP)!=0)-double((lastButtons&SCE_CTRL_DOWN)!=0);
        }
        bool tapped=false, pointed=false;
        SceTouchData touch{};
        if (session && sceTouchPeek(SCE_TOUCH_PORT_FRONT,&touch,1)>0) {
            if (touch.reportNum>0) {
                // Panel 1920x1088; the game picture is 960x540 under two black lines.
                const double x=touch.report[0].x*0.5, y=touch.report[0].y*0.5-2;
                if (!touched) { touchFromX=touchX=x; touchFromY=touchY=y; dragged=false; pointed=true; }
                if (std::hypot(x-touchFromX,y-touchFromY)>14) dragged=true;
                if (session->walking() && dragged) {
                    rx=std::max(-1.0,std::min(1.0,rx+(x-touchX)*0.12));
                    ry=std::max(-1.0,std::min(1.0,ry-(y-touchY)*0.12));
                }
                touchX=x; touchY=y;
                touched=true;
            } else if (touched) {
                touched=false;
                tapped=!dragged;
            }
        }
        if (session) session->stick(lx,ly,rx,ry);
        if (!busy && !started && mount.report().phase==io::Phase::mounted && mount.objects()) {
            started=true;
            session=std::make_unique<game::Game>(mount,"en",save);
            // A new order of cards and glasses at every start; scripted runs stay repeatable.
            if (!scriptCount) {
                std::uint64_t entropy=0;
                if (sceKernelGetRandomNumber(&entropy,sizeof entropy)<0) entropy=0;
                entropy^=std::uint64_t(std::chrono::system_clock::now().time_since_epoch().count());
                session->reseed(entropy+sceKernelGetProcessTimeWide());
            }
            if (!pv::watchdog::running()) {
                pv::watchdog::start("ux0:data/PukeyVita/hang.log","ux0:data/PukeyVita/slow.log",
                                    "ux0:data/PukeyVita/perf.log");
                const SceUID th=sceKernelCreateThread("pv_watchdog",watchdogThread,0x40,0x4000,0,0,nullptr);
                if (th>=0) sceKernelStartThread(th,0,nullptr);
            }
            if (!session->start()) session.reset();
            scriptNext=0;
            scriptStart=session ? now : 0;
            if (session && !traceFile) {
                if (std::FILE* tf=std::fopen(traceFlag,"rb")) {
                    std::fclose(tf);
                    traceFile=std::fopen(traceLog,"ab");
                }
            }
            if (session && traceFile) session->machine.trace=[traceFile](const std::string& s) {
                std::fprintf(traceFile,"%s\n",s.c_str());
                std::fflush(traceFile);
            };
            if (session && traceFile) std::fprintf(traceFile,"random state %08x\n",unsigned(session->machine.seed>>32));
            drawn=~0u;
        }
        bool changed=false;
        if (session) {
            // Pad buttons mapped to the actions of the original input contexts (R061):
            // IMC_Common/Menu/MainGame/SettingMenu. Cross=Confirm, Circle=Back, D-pad 2D
            // navigation, L/R=MenuPrevious/MenuNext (settings tabs), START=OpenSettingMenu
            // (pause), SELECT=Skip, Square/Triangle=board buttons (View Status / View Hand).
            using Act=pv::game::Game::Action;
            const unsigned shoulders=SCE_CTRL_LTRIGGER|SCE_CTRL_RTRIGGER;
            if ((pressed&SCE_CTRL_SELECT) && (pad.buttons&shoulders)==shoulders) {
                gfx::setOverlayEnabled(!gfx::overlayEnabled());
                pressed&=~unsigned(SCE_CTRL_SELECT);
                changed=true;
            }
            if (pointed && !session->walking()) { session->pointer(touchX,touchY,false); changed=true; }
            if (tapped) { session->pointer(touchX,touchY,true); changed=true; }
            if (session->quit) break;
            if (!walk) {
                if (pressed&SCE_CTRL_UP) session->action(Act::Up);
                if (pressed&SCE_CTRL_DOWN) session->action(Act::Down);
                if (pressed&SCE_CTRL_LEFT) session->action(Act::Left);
                if (pressed&SCE_CTRL_RIGHT) session->action(Act::Right);
            }
            if (pressed&SCE_CTRL_CROSS) session->action(Act::Confirm);
            if (pressed&SCE_CTRL_CIRCLE) session->action(Act::Back);
            if (pressed&SCE_CTRL_TRIANGLE) session->action(Act::ViewHand);
            if (pressed&SCE_CTRL_SQUARE) session->action(Act::ViewStatus);
            if (pressed&SCE_CTRL_LTRIGGER) session->action(Act::PrevTab);
            if (pressed&SCE_CTRL_RTRIGGER) session->action(Act::NextTab);
            if (pressed&SCE_CTRL_START) session->action(Act::Pause);
            if (pressed&SCE_CTRL_SELECT) session->action(Act::Skip);
            const Act directions[]={Act::Up,Act::Down,Act::Left,Act::Right};
            const unsigned cross[]={SCE_CTRL_UP,SCE_CTRL_DOWN,SCE_CTRL_LEFT,SCE_CTRL_RIGHT};
            const Act* held=nullptr;
            for (int i=0;i<4;++i) if (lastButtons&cross[i]) held=&directions[i];
            session->hold(held,dt>0.1 ? 0.1 : dt);
            changed|=session->update(dt>0.1 ? 0.1 : dt);
            // Menu/tab actions mutate widgets directly (settings tabs, focus look) without a
            // VM call-count change; always redraw the frame that consumed a button press.
            if (pressed) changed=true;
        }
        const unsigned key=session ? (changed || drawn==~0u ? ++frame|0x80000000u : drawn) : io::version(mount.report());
        if (drawn!=key) {
            auto* pixels=static_cast<std::uint32_t*>(memory)+back*(bufferBytes/4);
            if (session) {
                if (gxm) {
                    // GXM draws into its own display-queue buffers; pixels is only the API pointer.
                    session->render(reinterpret_cast<io::Byte*>(pixels+std::size_t(width)*2),width,540,0.5f);
                    gxm->present();
                } else {
                    std::memset(pixels,0,std::size_t(width)*2*4);
                    std::memset(pixels+std::size_t(width)*542,0,std::size_t(width)*2*4);
                    session->render(reinterpret_cast<io::Byte*>(pixels+std::size_t(width)*2),width,540,0.5f);
                    if (!gxmError.empty()) notice(pixels,"GXM OFF CPU");
                    SceDisplayFrameBuf fb{sizeof(SceDisplayFrameBuf),pixels,width,
                                         SCE_DISPLAY_PIXELFORMAT_A8B8G8R8,width,height};
                    if (sceDisplaySetFrameBuf(&fb,SCE_DISPLAY_SETBUF_NEXTFRAME)<0) return 6;
                    if (sceDisplayWaitSetFrameBuf()<0) return 7;
                    back^=1;
                }
            } else {
                io::display(mount.report(),pixels,Layout::abgr);
                if (mount.report().verify==io::Verify::marker) {
                    pv::graphics::Canvas c{pixels,width,Layout::abgr};
                    c.text(404,41,"QUICK CHECK",2,pv::graphics::cyan);
                }
                if (!gxmError.empty()) notice(pixels,"GXM OFF CPU");
                SceDisplayFrameBuf fb{sizeof(SceDisplayFrameBuf),pixels,width,
                                     SCE_DISPLAY_PIXELFORMAT_A8B8G8R8,width,height};
                if (sceDisplaySetFrameBuf(&fb,SCE_DISPLAY_SETBUF_NEXTFRAME)<0) return 6;
                if (sceDisplayWaitSetFrameBuf()<0) return 7;
                back^=1;
            }
            drawn=key;
            if (session) {
                const auto now=sceKernelGetProcessTimeWide();
                ++fpsFrames;
                if (now-fpsStart>=500000) {
                    gfx::stats().fps=double(fpsFrames)*1e6/double(now-fpsStart);
                    fpsFrames=0;
                    fpsStart=now;
                }
            }
        } else if (!busy) {
            const auto now=sceKernelGetProcessTimeWide();
            if (now-fpsStart>1500000 && gfx::stats().fps>0) { gfx::stats().fps=0; fpsFrames=0; fpsStart=now; }
            if (sceDisplayWaitVblankStart()<0) return 8;
        }
        if (busy) busy=mount.step();
    }
    return 0;
}
}
int main() {
    // R071: homebrew starts at 333 MHz CPU; raise to the stock maximum, but never lower a
    // clock the user already overclocked with a plugin (e.g. 500 MHz).
    if (scePowerGetArmClockFrequency() < 444) scePowerSetArmClockFrequency(444);
    if (scePowerGetBusClockFrequency() < 222) scePowerSetBusClockFrequency(222);
    if (scePowerGetGpuClockFrequency() < 222) scePowerSetGpuClockFrequency(222);
    if (scePowerGetGpuXbarClockFrequency() < 166) scePowerSetGpuXbarClockFrequency(166);
    const int result=run();
    pv::vlog::flush();
    sceKernelExitProcess(result);
    return result;
}

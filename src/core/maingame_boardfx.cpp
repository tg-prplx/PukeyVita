// The liquid in the two tubes of the scoreboard (R087): how much of the limit Fam (left) and the player
// (right) have drunk. BCS_Board works it out itself: step 0x144E46BA0, spring 0x144E46620, material
// parameters 0x144E47360, SloshLiquids 0x144E44440, target 0x144E448C0. The settings are those of the
// constructor (0x144CC9720), BP_Board leaves them alone.
#include "core/audio.hpp"
#include "core/maingame.hpp"
#include <algorithm>
#include <cmath>
#include <string>
namespace pv::game {
using namespace pv::vm;
using pv::io::Value;
namespace {
constexpr double kTurn=6.283185307179586;
constexpr double kHeight=39.47;                 // cm of a full tube
struct Settings {
    double fillFrequency=2.5, fillDamping=0.7, overshoot=0.3;
    double inertia=1.0, tiltFrequency=1.6, tiltDamping=0.25, maxSlope=0.35, smoothing=0.07;
    double slosh=1.9, sloshWindow=0.5, sloshRepeat=0.8;
    double agitationTilt=1, agitationFill=1, agitationDecay=0.8;
    double agitationSpin=1, spinMax=0.35, spinDecay=0.25;
    double waveRest=0.04, waveMost=0.14;
    double teleport=20, teleportAngle=30, longest=0.05;
} const kSet;
// A damped spring, exact for the step.
void spring(double& x,double& v,double target,double frequency,double damping,double dt) {
    const double w=std::max(0.0,frequency)*kTurn, z=std::max(0.0,damping);
    if (w<1e-4 || dt<=0) return;
    const double off=x-target;
    if (z<0.999) {
        const double wd=w*std::sqrt(1-z*z), e=std::exp(-z*w*dt), c=std::cos(wd*dt), s=std::sin(wd*dt);
        const double b=(v+z*w*off)/wd;
        x=target+e*(off*c+b*s);
        v=e*(v*c-(off*wd+b*z*w)*s);
    } else {
        const double e=std::exp(-w*dt), b=v+w*off;
        x=target+(off+b*dt)*e;
        v=(v-b*w*dt)*e;
    }
}
}
double MainGame::BoardLiquid::wave() const {
    const double h=std::max(0.0,std::min(1.0,fill*kHeight*0.5));
    return (kSet.waveRest+(kSet.waveMost-kSet.waveRest)*std::max(agitation,spin))*h;
}
// The two emitters of NS_BoardLiquidBubbles, numbers of their scripts; the rates are those of 0x144E4721A.
void MainGame::BoardLiquid::bubble(double dt) {
    // Not the numbers of the game: how a bubble looks must not change what is dealt.
    static std::uint32_t seed=0x9E3779B9u;
    const auto any=[](double most) {
        seed^=seed<<13; seed^=seed>>17; seed^=seed<<5;
        return most*(seed>>8)/16777216.0;
    };
    const double full=fill*kHeight;
    for (Bubble& b:bubbles) b.age+=dt;
    bubbles.erase(std::remove_if(bubbles.begin(),bubbles.end(),[&](const Bubble& b) {
        return b.age>20 || b.low+b.speed*b.age>full-0.45; }),bubbles.end());
    if (fill>0.001) due+=dt*(1+4*std::min(1.0,fill));
    for (;due>=1;due-=1) {
        const double room=std::max(full-0.4,0.2)-0.2;
        bubbles.push_back({0,0.2+any(room),3+any(3),any(kTurn),12.566+any(6.284),-0.6+any(1.2),0.36+any(0.08)});
    }
    const double out=burstLeft>dt ? burst*dt/burstLeft : burst;
    const int before=int(std::ceil(burst));
    burst-=out;
    burstLeft=std::max(0.0,burstLeft-dt);
    if (burst<0.001) burst=0;
    for (int n=before-int(std::ceil(burst));n>0;--n) {
        const double room=std::min(2.5,std::max(full-0.6,0.3))-0.3;
        bubbles.push_back({0,0.3+any(room),7+any(4),any(kTurn),12.566+any(6.284),-0.5+any(1),0.46+any(0.1)});
    }
}
// ShakeBoard: both liquids swing, the next push the other way and weaker when it comes at once.
void MainGame::sloshLiquids(double strength) {
    const double again=liquidTime-sloshAt<kSet.sloshWindow ? kSet.sloshRepeat : 1;
    sloshScale=again<1 ? sloshScale*again : 1;
    sloshAt=liquidTime;
    sloshWay=-sloshWay;
    for (BoardLiquid& l:boardLiquids) l.slopeSpeed[0]+=kSet.slosh*strength*sloshScale*sloshWay;
}
void MainGame::tickLiquids(double dt) {
    if (!vm || dt<=0) return;
    liquidTime+=dt;
    tickBoardGlow();
    static const char* const who[2]={"Bartender","Player"};
    const bool seen=liquidTime-boardSeen<0.2;
    for (int side=0;side<2;++side) {
        BoardLiquid& l=boardLiquids[side];
        double target=0;
        if (Instance* s=drinkerStatus(who[side])) {
            const Value *drunk=vm->get(s,"AlcoholCurrent"), *most=vm->get(s,"AlcoholMax");
            const double m=most ? number(*most) : 0;
            if (drunk && m>0) target=std::max(0.0,std::min(1.0,number(*drunk)/m));
        }
        if (target!=l.target) {
            l.way=l.fill>target ? 1 : l.fill<target ? -1 : 0;
            if (target>l.target) {                          // OnAlcoholByDrink
                l.speed+=0.02;
                l.burst=std::min(30.0,l.burst+12);
                l.burstLeft=0.3;
            }
            l.target=target;
        }
        if (!seen) {                                        // nobody looks at the board
            const double t=l.target;
            l=BoardLiquid{};
            l.fill=l.target=t;
            continue;
        }
        // The tube moves with the board: the surface leans against its acceleration.
        double lean[2]={0,0}, turned=0;
        const double step=std::min(dt,kSet.longest);
        if (l.placed) {
            double moved=0, cosine=0;
            for (int k=0;k<3;++k) moved+=(l.at[9+k]-l.from[9+k])*(l.at[9+k]-l.from[9+k]);
            double size[2]={0,0};
            for (int k=0;k<3;++k) { cosine+=l.at[k]*l.from[k]; size[0]+=l.at[k]*l.at[k]; size[1]+=l.from[k]*l.from[k]; }
            const double angle=size[0]>0 && size[1]>0 ? std::acos(std::max(-1.0,std::min(1.0,cosine/std::sqrt(size[0]*size[1])))) : 0;
            if (l.known && dt<=4*kSet.longest && std::sqrt(moved)<=kSet.teleport && angle*360/kTurn<=kSet.teleportAngle) {
                const double share=1-std::exp(-dt/kSet.smoothing);
                double push[3];
                for (int k=0;k<3;++k) {
                    const double before=l.flow[k];
                    l.flow[k]+=((l.at[9+k]-l.from[9+k])/dt-before)*share;
                    push[k]=(l.flow[k]-before)/dt*kSet.inertia/980;
                }
                turned=angle/dt;
                // Into the tube: its own X is the row of the transform.
                double x=0, y=0, sx=0, sy=0;
                for (int k=0;k<3;++k) { x+=push[k]*l.at[k]; sx+=l.at[k]*l.at[k]; y+=push[k]*l.at[3+k]; sy+=l.at[3+k]*l.at[3+k]; }
                lean[0]=sx>0 ? -x/std::sqrt(sx) : 0;
                lean[1]=sy>0 ? -y/std::sqrt(sy) : 0;
                const double slope=std::hypot(lean[0],lean[1]);
                if (slope>kSet.maxSlope) for (double& v:lean) v*=kSet.maxSlope/slope;
            } else for (double& v:l.flow) v=0;
            std::copy(l.at,l.at+12,l.from);
            l.known=true;
        }
        const int parts=std::max(1,std::min(4,int(std::ceil(step*120))));
        const double h=step/parts;
        for (int n=0;n<parts;++n) {
            const double fill=l.fill, slope[2]={l.slope[0],l.slope[1]};
            spring(l.fill,l.speed,l.target,kSet.fillFrequency,kSet.fillDamping,h);
            const double over=l.fill-l.target, most=kSet.overshoot/kHeight;
            if (std::fabs(over)>most && (l.way ? over*l.way<0 : over*l.speed>0)) {
                l.fill=l.target+(over>0 ? most : -most);
                l.speed=0;
            }
            for (int k=0;k<2;++k) spring(l.slope[k],l.slopeSpeed[k],lean[k],kSet.tiltFrequency,kSet.tiltDamping,h);
            const double size=std::hypot(l.slope[0],l.slope[1]);
            if (size>kSet.maxSlope) for (int k=0;k<2;++k) { l.slope[k]*=kSet.maxSlope/size; l.slopeSpeed[k]=0; }
            const double stirred=std::hypot(l.slope[0]-slope[0],l.slope[1]-slope[1])/h*kSet.agitationTilt
                +std::fabs(l.fill-fill)/h*kSet.agitationFill;
            l.agitation=std::max(0.0,std::min(1.0,l.agitation*std::exp(-h/kSet.agitationDecay)+stirred*h));
        }
        l.spin=std::max(0.0,std::min(kSet.spinMax,l.spin*std::exp(-dt/kSet.spinDecay)+turned*kSet.agitationSpin*dt));
        if (std::fabs(l.fill-l.target)<0.0005 && std::fabs(l.speed)<0.002) { l.fill=l.target; l.speed=0; l.way=0; }
        l.bubble(dt);
    }
}
// ---- the glow of the skull (R087) ----
// Fam offers a rule: Begin 0x144E3FE70, End 0x144E408D0, Activate 0x144E42830, tick 0x144E454C0, flash
// 0x144E41300, pulse 0x144E42990. The numbers are those of the constructor 0x144E3EEF0.
namespace {
struct GlowSettings {
    double delay=0.35, uiDelay=0.1, dimIn=0.2, dimHold=1.2, dimOut=0.3;
    double suggest=33, activate=20, t1=0.05, t2=0.35, t3=1.15, boost=2.3;
    double pulseDelay=1.2, pulsePeriod=1.4, pulse=4, pulseT1=0.5, pulseT2=0.6, pulseBoost=0.6;
    double usual=12;                                        // HaloStrength of MI_BoardEyeHalo
} const kGlow;
double smooth(double x) { x=std::max(0.0,std::min(1.0,x)); return x*x*(3-2*x); }
double flare(double age,double rise,double hold,double end) {
    return age<0 || age>=end ? 0 : age<rise ? age/rise : age<hold ? 1 : std::pow(1-(age-hold)/(end-hold),2);
}
}
void MainGame::beginBoardGlow() {
    boardGlow=BoardGlow{};
    if (std::all_of(eyeShownAt,eyeShownAt+3,[](double at) { return at<0; })) return;      // no eye is lit
    boardGlow.on=true;
    boardGlow.start=liquidTime;
}
void MainGame::flashBoard(double strength) {
    boardGlow.flashed=true;
    boardGlow.flashAt=liquidTime;
    boardGlow.flashStrength=strength/kGlow.usual;
    boardGlow.pulseAt=-1;
    if (vm->trace) vm->trace("board glow: flash "+std::to_string(int(strength)));
    // Only the first flash is heard (0x144E41659).
    if (!boardGlow.activated) for (Instance* a:actors)
        if (a && !a->destroyed && a->cls=="BP_Board_C") { pv::audio::uiSound(*vm,vm->get(a,"FamTrickGlowSound"),1); break; }
}
void MainGame::activateBoardGlow() {
    BoardGlow& g=boardGlow;
    if (!g.on) return;
    g.activated=true;
    g.nextPulse=-1;
    flashBoard(kGlow.activate);
    if (!g.dimDone && g.dimOutAt<0) { g.dimOutAt=liquidTime; g.dimFrom=g.dim; }
}
void MainGame::endBoardGlow() {
    BoardGlow& g=boardGlow;
    if (!g.on) return;
    g.on=false;
    g.pulseAt=g.nextPulse=-1;
    if (!g.activated) g.flashAt=-1;
    if (!g.dimDone && g.dimOutAt<0) { g.dimOutAt=liquidTime; g.dimFrom=g.dim; }
}
void MainGame::tickBoardGlow() {
    BoardGlow& g=boardGlow;
    const double clock=liquidTime, since=clock-g.start;
    if (g.on && !g.flashed && since>=kGlow.delay) { flashBoard(kGlow.suggest); g.nextPulse=clock+kGlow.pulseDelay; }
    if (g.on && !g.activated && g.nextPulse>=0 && clock>=g.nextPulse) { g.pulseAt=clock; g.nextPulse=clock+kGlow.pulsePeriod; }
    if (g.on && !g.dimDone && g.dimOutAt<0) {
        g.dim=smooth(since/kGlow.dimIn);
        if (since>=kGlow.dimHold) { g.dimOutAt=clock; g.dimFrom=g.dim; }
    } else if (g.dimOutAt>=0) {
        const double x=(clock-g.dimOutAt)/kGlow.dimOut;
        g.dim=g.dimFrom*(1-smooth(x));
        if (x>=1) { g.dim=0; g.dimDone=true; g.dimOutAt=-1; }
    }
    if (g.on || g.dim>0 || boardHalo()>0) eyesMoveUntil=std::max(eyesMoveUntil,clock+0.1);
}
double MainGame::boardGlowDelay() const { return boardGlow.on && !boardGlow.changed && !boardGlow.activated ? kGlow.uiDelay : 0; }
double MainGame::boardHalo() const {
    const BoardGlow& g=boardGlow;
    double v=0;
    if (g.flashAt>=0) v=g.flashStrength*flare(liquidTime-g.flashAt,kGlow.t1,kGlow.t2,kGlow.t3);
    if (g.pulseAt>=0) v=std::max(v,kGlow.pulse/kGlow.usual*flare(liquidTime-g.pulseAt,kGlow.pulseT1,kGlow.pulseT2,kGlow.pulsePeriod-0.05));
    return v;
}
double MainGame::eyeBoost() const {
    const BoardGlow& g=boardGlow;
    double v=1;
    if (g.flashAt>=0) { const double x=std::max(0.0,1-(liquidTime-g.flashAt)/kGlow.t3); v+=(kGlow.boost-1)*x*std::sqrt(x); }
    if (g.pulseAt>=0) v*=1+kGlow.pulseBoost*0.5*(1-std::cos(kTurn*std::min(1.0,(liquidTime-g.pulseAt)/kGlow.pulsePeriod)));
    return v;
}
// Height of the surface over the bottom of the tube at a place of it (cm).
double MainGame::BoardLiquid::surface(double x,double y,double time) const {
    const double full=std::max(0.0,std::min(40.97,fill*kHeight));
    if (full<=0.01) return 0;
    const double near=std::min(1.0,full*0.5);               // calm close to the bottom
    return std::max(0.02,std::min(40.97,full+(slope[0]*x+slope[1]*y)*near+wave()*std::sin(kTurn*(x/3+1.5*time))));
}
bool MainGame::liquidsMoving() const {
    if (liquidTime-boardSeen>=0.2) return false;
    for (const BoardLiquid& l:boardLiquids)
        if (l.fill!=l.target || l.agitation>0.01 || std::fabs(l.slope[0])>0.004 || !l.bubbles.empty()) return true;
    return liquidTime<eyesMoveUntil;
}
}
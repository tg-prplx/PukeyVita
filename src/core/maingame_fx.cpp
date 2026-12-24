// ChobiScript commands of the game module that the script plugin skips (R035): Fam and
// player animations, screen post effects (vignette, drunk wobble, depth of field, radial blur,
// camera shake), sublevel visibility, board show/hide, spawned actors/effects and glasses
// removal. Executes and natives from the x64 dump (build/code/agent_fx/dis_execs.txt):
//   SetVignette 0x144D68DB0 -> 0x144DB63A0(Intensity, Duration); ResetVignette 0x144D681C0 ->
//   0x144DB6160(Duration); EnableDrunkEffect 0x144D661C0 -> ChobiSetDrunkEnabled + 0x144CF4F70;
//   SetDrunkEffectLevel 0x144D68900 -> ChobiSetDrunkLevel + 0x144CF4FB0;
//   SetDepthOfField 0x144D684B0 / ResetDepthOfField 0x144D67F00; RadialBlur 0x144D679F0 /
//   SetRadialBlur 0x144D68A00 / ResetRadialBlur 0x144D67FE0;
//   CameraShake 0x144D65E90 (Rig, Duration, Wait);
//   PlayFamAnim 0x144D6A740, PlaySearchFamAnim 0x144D6C8D0 (only in search mode),
//   PreloadFamAnim 0x144D6CAB0; PlayPlayerAnim 0x144D71040 -> WB_PlayerAnimation,
//   HidePlayerAnim 0x144D70DC0; ShowSearchFam/HideSearchFam 0x144D6CEB0/0x144D6A460;
//   ShowSubLevel/HideSubLevel 0x144D6FC30/0x144D6FA40; ShowBoard/HideBoard 0x144D74B20/0x144D73320;
//   SpawnActor 0x144D63330; DestroyActor 0x144D62640; SpawnEffect 0x144D69390;
//   RemoveAllGlasses 0x144D6D760; PreloadClass 0x144D73570 (preload only).
// Rendering: the screen effects are recorded by Game::render (gfx::ScreenEffects); the player
// animation is the real WB_PlayerAnimation widget with a MaterialInstanceDynamic over the
// T2DArray asset (the engine's Screen::paint draws Texture2DArray slices with chroma key).
#include "core/maingame.hpp"
#include "core/umg.hpp"
#include "core/audio.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace pv::game {
using namespace pv::vm;
using pv::io::Kind;
using pv::io::Value;

namespace {
constexpr double kPi=3.14159265358979323846;

std::string leafOf(const std::string& path) {
    std::string s=path;
    if (const auto dot=s.find_last_of('.'); dot!=std::string::npos) s=s.substr(dot+1);
    if (const auto slash=s.find_last_of('/'); slash!=std::string::npos) s=s.substr(slash+1);
    return s;
}
std::string fmtNum(double v) {
    char b[40];
    std::snprintf(b,sizeof(b),"%.3g",v);
    return b;
}
std::string tagString(const Value* v) {
    if (!v) return {};
    if (const Value* f=v->field("TagName")) { if (!f->s.empty()) return f->s; }
    if (const Value* inner=v->field("Tag")) { std::string s=tagString(inner); if (!s.empty()) return s; }
    if ((v->kind==Kind::name || v->kind==Kind::str) && !v->s.empty()) return v->s;
    if (!v->s.empty()) return v->s;
    const auto names=tagNames(*v);
    return names.empty() ? std::string() : names.front();
}
std::string pathString(const Value* v) {
    if (!v) return {};
    if (const Value* p=v->field("Path")) return p->s;
    if (!v->s.empty() && v->s!="None") return v->s;
    return {};
}
std::string packageOf(const std::string& path) {
    if (path.empty()) return {};
    const auto slash=path.find_last_of('/');
    const auto dot=path.find('.', slash==std::string::npos ? 0 : slash);
    return dot==std::string::npos ? path : path.substr(0,dot);
}
int resolvePath(Machine& vm,const std::string& path) {
    if (path.empty()) return -1;
    Value ref; ref.s=path;
    return vm.resolve(ref);
}
Value objectValue(int obj) {
    Value v; v.kind=Kind::object; v.object=obj; return v;
}
double fieldNum(const Value* v,const char* n,double other) {
    const Value* f=v ? v->field(n) : nullptr;
    if (!f) return other;
    return f->kind==Kind::float32 || f->kind==Kind::float64 ? f->f : double(f->i);
}

Value makeTransform(const Value* loc,const Value* rot,const Value* scl) {
    Value tf; tf.kind=Kind::structure; tf.type="Transform"; tf.name="@transform";
    Value tr; tr.kind=Kind::structure; tr.type="Vector"; tr.name="Translation";
    Value ro; ro.kind=Kind::structure; ro.type="Rotator"; ro.name="Rotation";
    Value sc; sc.kind=Kind::structure; sc.type="Vector"; sc.name="Scale3D";
    auto put=[&](Value& out,const char* name,double val){ Value x=makeFloat(val); x.name=name; out.items.push_back(std::move(x)); };
    put(tr,"X",fieldNum(loc,"X",0)); put(tr,"Y",fieldNum(loc,"Y",0)); put(tr,"Z",fieldNum(loc,"Z",0));
    put(ro,"Pitch",fieldNum(rot,"Pitch",0)); put(ro,"Yaw",fieldNum(rot,"Yaw",0)); put(ro,"Roll",fieldNum(rot,"Roll",0));
    put(sc,"X",fieldNum(scl,"X",1)); put(sc,"Y",fieldNum(scl,"Y",1)); put(sc,"Z",fieldNum(scl,"Z",1));
    tf.items.push_back(std::move(tr));
    tf.items.push_back(std::move(ro));
    tf.items.push_back(std::move(sc));
    return tf;
}
}

void MainGame::playPlayerAnim(const std::string& path,int maxFrame,bool loop,bool autoRemove) {
    playerAnimActive=true;
    playerAnimAsset=path;
    playerAnimTex=resolvePath(*vm,path);
    playerAnimMax=std::max(0,maxFrame);
    playerAnimFrame=0;
    playerAnimLoop=loop;
    playerAnimAutoRemove=autoRemove;
    playerAnimMirror=false;
    playerAnimTime=0;
    updatePlayerAnimMid();
    if (screen) screen->prepareSlices(playerAnimTex);
    // The toast is followed by the drink two seconds later: its frames go into the queue now (R081).
    if (screen && pv::io::Mount::aheadPossible() && path.find("T2DArray_Player_Cheer")!=std::string::npos) {
        const auto& all=vm->objects.all;
        for (std::size_t k=0;k<all.size();++k)
            if (all[k].cls=="Texture2DArray" && all[k].name=="T2DArray_Player_Drink") { screen->prepareSlices(int(k)); break; }
    }
}

// EEasingFunc of a track (FMath::Interp*), 0..1.
static double easeOf(int kind,double t,double e) {
    t=std::max(0.0,std::min(1.0,t));
    auto two=[t](auto in) { return t<0.5 ? in(2*t)*0.5 : 1-in(2-2*t)*0.5; };
    auto power=[e](double x) { return std::pow(x,e); };
    auto expo=[](double x) { return x<=0 ? 0.0 : std::pow(2.0,10*(x-1)); };
    auto round=[](double x) { return 1-std::sqrt(std::max(0.0,1-x*x)); };
    switch (kind) {
    case 1: return t<1 ? 0 : 1;
    case 2: return 1-std::cos(t*kPi/2);
    case 3: return std::sin(t*kPi/2);
    case 4: return 0.5-0.5*std::cos(t*kPi);
    case 5: return power(t);
    case 6: return 1-power(1-t);
    case 7: return two(power);
    case 8: return expo(t);
    case 9: return 1-expo(1-t);
    case 10: return two(expo);
    case 11: return round(t);
    case 12: return 1-round(1-t);
    case 13: return two(round);
    default: return t;
    }
}
double MainGame::NegaTrack::at(double t) const {
    if (!on || t<0 || t>=length()) return 0;
    if (t<in) return peak*easeOf(inEase,t/in,inExp);
    if (t<in+hold) return peak;
    return peak*(1-easeOf(outEase,(t-in-hold)/out,outExp));
}
// BCS_NegaPulseSubsystem (0x144DFBF00..0x144DFCD42): armed when the player starts to drink at least
// MinAlcohol, starts StartTimeFromPlayerDrink after that (or at the end of the drink animation),
// and the abilities wait for its end (BCS_AbilityTask_WaitNegaPulse).
void MainGame::negaPlay(const char* why) {
    nega.armed=false;
    nega.playing=true;
    nega.time=0;
    nega.gapLeft=0;
    if (nega.sound.object>=0) {
        const Value* v=nega.sound.items.empty() ? nullptr : &nega.sound.items[0];
        pv::audio::uiSound(*vm,&nega.sound,v ? float(std::max(0.0,number(*v))) : 1.0f);
    }
    if (vm->trace) vm->trace(std::string("nega pulse ")+why+" scale "+fmtNum(nega.scale)+(nega.bust ? " (bust)" : ""));
}
void MainGame::negaTick(double dt) {
    if (nega.gapLeft>0) nega.gapLeft-=dt;
    if (nega.armed) {
        nega.since+=dt;
        if (nega.anchor==1 ? nega.since>=nega.start : nega.since>=10) {
            if (nega.anchor==1) negaPlay("PlayerDrink");
            else nega.armed=false;
        }
    } else if (nega.playing) {
        nega.time+=dt;
        if (nega.time>=std::max(nega.picture.length(),nega.zoom.length())) {
            nega.playing=false;
            nega.gapLeft=nega.gap;
        }
    }
}
void MainGame::attachFx() {
    Machine& m=*vm;
    m.natives["BCS_NegaPulseSubsystem.ArmForDrinkAnimation"]=[this](Call& c) {
        nega=NegaPulse{};
        c.result=makeBool(false);
        const std::string pkg="/Game/Bacchus/Gameplay/MainGame/Other/DA_NegaPulse";
        if (!vm->require(pkg)) return;
        const int data=vm->objects.find(pkg,"DA_NegaPulse");
        if (data<0) return;
        auto n=[&](const std::string& path) { const Value* v=vm->objects.propertyPath(data,path.c_str(),pv::NameHash(path)); return v ? number(*v) : 0.0; };
        const double alcohol=c.args.empty() || !c.args[0] ? 0 : number(*c.args[0]);
        const bool bust=c.args.size()>1 && c.args[1] && truth(*c.args[1]);
        if (n("bEnabled")==0 || alcohol<n("MinAlcohol")) return;
        // The option "special screen effects" of the settings switches it off (0x144E01BE0).
        auto option=vm->natives.find("BCS_GameUserSettings.IsSpecialScreenEffectEnabled");
        if (option!=vm->natives.end()) {
            std::vector<Value*> none;
            Value on=makeBool(true);
            const std::string key=option->first;
            Call ask{*vm,nullptr,none,on,"IsSpecialScreenEffectEnabled",&key};
            option->second(ask);
            if (!truth(on)) return;
        }
        auto track=[&](const std::string& name) {
            NegaTrack t;
            t.on=n(name+".bEnabled")!=0;
            t.in=n(name+".InTime"); t.hold=n(name+".HoldTime"); t.out=n(name+".OutTime"); t.peak=n(name+".Peak");
            t.inEase=int(n(name+".InEase")); t.outEase=int(n(name+".OutEase"));
            t.inExp=n(name+".InExponent"); t.outExp=n(name+".OutExponent");
            return t;
        };
        nega.picture=track("Nega");
        nega.zoom=track("Zoom");
        const char* const channel[3]={".R",".G",".B"};
        for (int k=0;k<3;++k) {
            nega.light[k]=float(n(std::string("LightColor")+channel[k]));
            nega.dark[k]=float(n(std::string("DarkColor")+channel[k]));
        }
        nega.contrast=n("Contrast");
        nega.anchor=int(n("TriggerAnchor"));
        nega.start=n("StartTimeFromPlayerDrink");
        nega.gap=n("ResultGapAfterPulse");
        nega.bust=bust;
        nega.scale=std::max(0.0,std::min(1.0,n(bust ? "BustNegaScale" : "NormalNegaScale")));
        nega.sound.kind=Kind::object;
        nega.sound.object=-1;
        if (const Value* s=vm->objects.property(data,"BeatSound")) nega.sound.object=resolvePath(*vm,pathString(s));
        nega.sound.items.push_back(makeFloat(n(bust ? "BustBeatSoundVolume" : "BeatSoundVolume")));
        nega.armed=true;
        c.result=makeBool(true);
    };
    m.natives["BCS_NegaPulseSubsystem.NotifyDrinkAnimationFinished"]=[this](Call&) { if (nega.armed) negaPlay("EndFallback"); };
    m.natives["BCS_NegaPulseSubsystem.IsPlaying"]=[this](Call& c) { c.result=makeBool(nega.playing); };
    m.natives["BCS_NegaPulseSubsystem.IsPendingForResult"]=[this](Call& c) { c.result=makeBool(negaPending()); };
    m.natives["BCS_NegaPulseSubsystem.Stop"]=[this](Call&) { nega=NegaPulse{}; };
    // Natives the Blueprint graphs of the player animation and glasses call but the engine did
    // not register: world time for the widget's animation, and component brightness (the glass
    // highlight sets Brightness on its material; the drawing path does not use the scalar yet).
    m.natives["GameplayStatics.GetTimeSeconds"]=[this](Call& c) { c.result=makeFloat(vm->now); };
    m.natives["MeshComponent.SetScalarParameterValueOnMaterials"]=[this](Call& c) {
        if (!c.self || c.args.size()<2 || !c.args[0] || !c.args[1]) return;
        const std::string name=pv::vm::string(vm->objects,*c.args[0]);
        Value v=*c.args[1];
        v.name="@scalar:"+name;
        c.self->values["@scalar:"+name]=std::move(v);
    };
    auto trace=[this](const std::string& s) { if (vm && vm->trace) vm->trace(s+" (t="+fmtNum(vm->now)+")"); };

    auto numProp=[this](int object,const char* name,double def) {
        const Value* v=object>=0 ? vm->objects.property(object,name) : nullptr;
        return v ? number(*v) : def;
    };
    auto boolProp=[this](int object,const char* name,bool def) {
        const Value* v=object>=0 ? vm->objects.property(object,name) : nullptr;
        return v ? truth(*v) : def;
    };
    auto copyProp=[this](int object,const char* name)->Value {
        const Value* v=object>=0 ? vm->objects.property(object,name) : nullptr;
        return v ? *v : Value{};
    };

    // ---- Screen post effects ----------------------------------------------------------------
    // The camera mixes its own VignetteIntensity over the one of the scene (0x144DB6010, tick
    // 0x144DB54A8): the value and the weight run together; with no weight yet the value jumps.
    auto blendVignette=[this](double to,double weight,double duration) {
        vignetteFrom=vignetteWeight>0 ? vignette : to; vignetteTo=to;
        vignetteWeightFrom=vignetteWeight; vignetteWeightTo=weight;
        vignetteTime=0; vignetteDuration=std::max(0.0,duration);
        vignette=vignetteFrom;
        if (vignetteDuration<=0) { vignette=to; vignetteWeight=weight; }
    };
    auto blendDof=[this](double to,double duration) {
        dofFrom=dof; dofTo=to; dofTime=0; dofDuration=std::max(0.0,duration);
        if (dofDuration<=0) dof=to;
    };
    auto blendRadial=[this](double to,double cx,double cy,double duration) {
        radialFrom=radial; radialTo=to; radialCenterX=cx; radialCenterY=cy;
        radialTime=0; radialDuration=std::max(0.0,duration);
        if (radialDuration<=0) radial=to;
    };
    chobiCommands["BCS_ChobiCommand_SetVignette"]=[=](int object) {
        const double intensity=numProp(object,"Intensity",1.0);
        const double duration=numProp(object,"Duration",0.5);
        blendVignette(intensity,1,duration);
        trace("fx SetVignette "+fmtNum(intensity)+" in "+fmtNum(duration)+" s");
    };
    chobiCommands["BCS_ChobiCommand_ResetVignette"]=[=](int object) {
        const double duration=numProp(object,"Duration",0.5);
        blendVignette(vignette,0,duration);
        trace("fx ResetVignette in "+fmtNum(duration)+" s");
    };
    chobiCommands["BCS_ChobiCommand_EnableDrunkEffect"]=[=](int object) {
        drunkEnabled=boolProp(object,"Enabled",false);
        if (drunkEnabled && drunkLevel<=0) drunkLevel=1;
        trace(std::string("fx EnableDrunkEffect ")+(drunkEnabled ? "on" : "off")+" level "+std::to_string(drunkLevel));
    };
    chobiCommands["BCS_ChobiCommand_SetDrunkEffectLevel"]=[=](int object) {
        drunkLevel=std::max(0,int(numProp(object,"Level",0)));
        trace("fx SetDrunkEffectLevel "+std::to_string(drunkLevel)+(drunkEnabled ? " (enabled)" : " (disabled)"));
    };
    chobiCommands["BCS_ChobiCommand_SetDepthOfField"]=[=](int object) {
        const Value target=copyProp(object,"Target");
        const double fstop=numProp(object,"Fstop",1.4);
        const double duration=numProp(object,"Duration",0.5);
        const bool foreground=boolProp(object,"Foreground",false);
        // Fstop 1.4 is the class default (no blur); smaller Fstop = shallower focus.
        const double strength=std::max(0.0,std::min(1.0,(1.4-fstop)/1.2));
        blendDof(strength,duration);
        trace("fx SetDepthOfField target="+(target.s.empty() ? std::string("None") : target.s)+
              " fstop="+fmtNum(fstop)+" blur="+fmtNum(strength)+(foreground ? " foreground" : "")+
              " in "+fmtNum(duration)+" s");
    };
    chobiCommands["BCS_ChobiCommand_ResetDepthOfField"]=[=](int object) {
        const double duration=numProp(object,"Duration",0.5);
        blendDof(0.0,duration);
        trace("fx ResetDepthOfField in "+fmtNum(duration)+" s");
    };
    // SetScreenDark / ResetScreenDark (0x144D68940 / 0x144D67D50): DarkAdd of the dark blendable of
    // the match, blended over Duration. It is added to the mask that darkens the edges: 1 nearly
    // takes them away, as the comments of CS_EVENT_110_01 say (Game::render, gfx::darkFade; R083).
    auto blendScreenDark=[this](double to,double duration) {
        screenDarkFrom=screenDark; screenDarkTo=to; screenDarkTime=0;
        screenDarkDuration=std::max(0.0,duration);
        if (screenDarkDuration<=0) screenDark=to;
    };
    chobiCommands["BCS_ChobiCommand_SetScreenDark"]=[=](int object) {
        const double add=numProp(object,"DarkAdd",1.0);
        const double duration=numProp(object,"Duration",0.0);
        blendScreenDark(add,duration);
        trace("fx SetScreenDark add="+fmtNum(add)+" in "+fmtNum(duration)+" s");
    };
    chobiCommands["BCS_ChobiCommand_ResetScreenDark"]=[=](int object) {
        const double duration=numProp(object,"Duration",0.5);
        blendScreenDark(0.0,duration);
        trace("fx ResetScreenDark in "+fmtNum(duration)+" s");
    };
    auto radialCmd=[=](int object,bool reset,const char* label,bool pulse) {
        if (reset) {
            const double duration=numProp(object,"Duration",0.5);
            radialPulse=false; radialHoldLeft=0;
            blendRadial(0.0,radialCenterX,radialCenterY,duration);
            trace(std::string("fx ")+label+" in "+fmtNum(duration)+" s");
            return;
        }
        const double strength=numProp(object,"Strength",0.8);
        const double cx=numProp(object,"CenterX",0.5), cy=numProp(object,"CenterY",0.5);
        const double duration=numProp(object,"Duration",0.4);
        const double in=numProp(object,"In",0.05);
        const std::string target=copyProp(object,"Target").s;
        // The class constructor defaults: Strength 0.8, Center 0.5/0.5, In 0.05, Duration 0.4.
        // RadialBlur (0x144DB5F60) is a one-shot pulse: fade in over In, hold Duration, fade out;
        // SetRadialBlur (0x144DB6270) keeps the blur until ResetRadialBlur.
        if (pulse) {
            radialPulse=true;
            radialHoldLeft=std::max(0.0,duration);
            radialCenterX=cx; radialCenterY=cy;
            radialFrom=radial; radialTo=strength; radialTime=0;
            radialDuration=std::max(0.0,in);
            if (radialDuration<=0) radial=strength;
        } else {
            radialPulse=false; radialHoldLeft=0;
            blendRadial(strength,cx,cy,duration);
        }
        trace(std::string("fx ")+label+" strength="+fmtNum(strength)+" center="+fmtNum(cx)+","+fmtNum(cy)+
              " in="+fmtNum(in)+" hold="+fmtNum(duration)+(target.empty() ? std::string() : " target="+target));
    };
    chobiCommands["BCS_ChobiCommand_RadialBlur"]=[=](int object) { radialCmd(object,false,"RadialBlur",true); };
    chobiCommands["BCS_ChobiCommand_SetRadialBlur"]=[=](int object) { radialCmd(object,false,"SetRadialBlur",false); };
    chobiCommands["BCS_ChobiCommand_ResetRadialBlur"]=[=](int object) { radialCmd(object,true,"ResetRadialBlur",false); };
    chobiCommands["BCS_ChobiCommand_CameraShake"]=[=](int object) {
        const Value rig=copyProp(object,"Rig");
        const std::string path=pathString(&rig);
        const std::string name=leafOf(path);
        double duration=numProp(object,"Duration",1.0);
        if (duration<=0) duration=1.0;
        shakeDuration=duration;
        shakeTime=duration;
        const bool slow=name.find("Slow")!=std::string::npos;
        shakeAmp=slow ? 1.8 : 4.0;
        shakeKind=name.find("OnlyAxisY")!=std::string::npos ? 1 :
                  name.find("OnlyAxisX")!=std::string::npos ? 2 :
                  name.find("OnlyAxisZ")!=std::string::npos ? 3 : 0;
        trace("fx CameraShake rig="+(name.empty() ? std::string("None") : name)+" duration="+fmtNum(duration)+
              " amp="+fmtNum(shakeAmp));
    };

    // ---- Fam / player animations ------------------------------------------------------------
    auto playFam=[this](const Value& anim,std::string& what) -> Instance* {
        std::string path=pathString(&anim);
        std::string tag;
        if (const Value* tg=anim.field("Tag")) tag=tagString(tg);
        what=!path.empty() ? leafOf(path) : tag;
        Instance* action=make(-1,-1,"BCS_AsyncAction_PlayFamAnimation");
        if (!action) { what="none"; return nullptr; }
        action->values["@delayFrames"]=makeInt(0);
        if (!path.empty()) {
            const int asset=resolvePath(*vm,path);
            Value ov=objectValue(asset);
            ov.name="@overrideDataAsset";
            action->values["@overrideDataAsset"]=ov;
        } else if (!tag.empty()) {
            Value tv=makeString(tag); tv.name="@animTag";
            action->values["@animTag"]=tv;
        }
        auto it=vm->natives.find("BCS_AsyncAction_PlayFamAnimation.Activate");
        if (it!=vm->natives.end()) {
            std::vector<Value*> none;
            Value result;
            Call c{*vm,action,none,result,"Activate",&it->first};
            it->second(c);
        }
        return action;
    };
    chobiCommands["BCS_ChobiCommand_PlayFamAnim"]=[=](int object) {
        const Value anim=copyProp(object,"Anim");
        std::string what;
        playFam(anim,what);
        trace("fx PlayFamAnim "+what);
    };
    chobiCommands["BCS_ChobiCommand_PlaySearchFamAnim"]=[=](int object) {
        const Value anim=copyProp(object,"Anim");
        if (!fxInSearch()) { trace("fx PlaySearchFamAnim inactive search mode"); return; }
        std::string what;
        playFam(anim,what);
        trace("fx PlaySearchFamAnim "+what);
    };
    // PlayFamAnimNoVoice / KeepCamera (x64 Execute 0x144D6A3B0, hooks +2E8/+2F0):
    // - NoVoice (and KeepCamera, derived from it) leaves out the DataAsset's own Script (voice).
    //   The command has its own Script object, started as a separate flow with the first frame.
    // - Optional PlayerAnim starts the WB_PlayerAnimation overlay with the first frame;
    //   CameraOffsetOnPlay sets the camera offset to CameraOffset at that same frame.
    // - KeepCamera leaves out the AnimationObjects that move the camera, NoAnimationObjects all.
    auto playFamVariant=[=](int object,const char* label,bool keepCamera) {
        const Value anim=copyProp(object,"Anim");
        std::string what;
        Instance* action=playFam(anim,what);
        if (action) {
            for (auto it=famPlaybacks.rbegin();it!=famPlaybacks.rend();++it) {
                if (it->action!=action) continue;
                FamPlayback& p=*it;
                const Value scriptV=copyProp(object,"Script");
                const std::string scriptPath=pathString(&scriptV);
                p.script=scriptPath.empty() ? -1 : resolvePath(*vm,scriptPath);
                p.scriptArgs=Value{};
                p.keepCamera=keepCamera;
                p.noObjects=boolProp(object,"NoAnimationObjects",false);
                const Value playerV=copyProp(object,"PlayerAnim");
                p.playerAnimPath=pathString(&playerV);
                p.playerAnimMaxFrame=int(numProp(object,"PlayerAnimMaxFrame",0));
                p.playerAnimAutoRemove=boolProp(object,"PlayerAnimAutoRemove",true);
                p.cameraOffsetOnPlay=boolProp(object,"CameraOffsetOnPlay",false);
                if (p.cameraOffsetOnPlay) {
                    const Value cam=copyProp(object,"CameraOffset");
                    p.cameraOffset[0]=fieldNum(&cam,"X",0);
                    p.cameraOffset[1]=fieldNum(&cam,"Y",0);
                    p.cameraOffset[2]=fieldNum(&cam,"Z",0);
                }
                break;
            }
        }
        trace(std::string("fx ")+label+" "+what);
    };
    chobiCommands["BCS_ChobiCommand_PlayFamAnimNoVoice"]=[=](int object) {
        playFamVariant(object,"PlayFamAnimNoVoice",false);
    };
    chobiCommands["BCS_ChobiCommand_PlayFamAnimKeepCamera"]=[=](int object) {
        playFamVariant(object,"PlayFamAnimKeepCamera",true);
    };
    chobiCommands["BCS_ChobiCommand_PreloadFamAnim"]=[=](int object) {
        const Value anim=copyProp(object,"Anim");
        trace("fx PreloadFamAnim "+tagString(&anim));
    };
    // x64 0x144D6CB20 / 0x144D6A0D0: in the search only, the bartender (she hides herself when it
    // starts) is shown or hidden by SetActorHiddenInGame (R083).
    auto showBartender=[=](bool on) {
        Instance* fam=famBartender();
        auto native=vm->natives.find("Actor.SetActorHiddenInGame");
        if (!fam || !fxInSearch() || native==vm->natives.end()) return;
        Value hide=makeBool(!on), result;
        std::vector<Value*> args{&hide};
        Call c{*vm,fam,args,result,"SetActorHiddenInGame",&native->first};
        native->second(c);
    };
    chobiCommands["BCS_ChobiCommand_ShowSearchFam"]=[=](int) { showBartender(true); trace("fx ShowSearchFam"); };
    chobiCommands["BCS_ChobiCommand_HideSearchFam"]=[=](int) { showBartender(false); trace("fx HideSearchFam"); };
    chobiCommands["BCS_ChobiCommand_ShowFam"]=[=](int) { famVisible=true; trace("fx ShowFam"); };
    chobiCommands["BCS_ChobiCommand_HideFam"]=[=](int) { famVisible=false; trace("fx HideFam"); };
    chobiCommands["BCS_ChobiCommand_PlayPlayerAnim"]=[=](int object) {
        const Value anim=copyProp(object,"Anim");
        const std::string path=pathString(&anim);
        const int maxFrame=int(numProp(object,"MaxFrame",0));
        const bool loop=boolProp(object,"Loop",false);
        const bool autoRemove=boolProp(object,"AutoRemove",false);
        playPlayerAnim(path,maxFrame,loop,autoRemove);
        trace("fx PlayPlayerAnim "+leafOf(path)+" max="+std::to_string(playerAnimMax)+
              (loop ? " loop" : "")+(autoRemove ? " auto-remove" : "")+
              (playerAnimTex>=0 ? "" : " (asset not loaded)"));
    };
    chobiCommands["BCS_ChobiCommand_HidePlayerAnim"]=[=](int) {
        playerAnimActive=false;
        trace("fx HidePlayerAnim");
    };

    // ---- Sublevels and board ----------------------------------------------------------------
    chobiCommands["BCS_ChobiCommand_ShowSubLevel"]=[=](int object) {
        const Value level=copyProp(object,"Level");
        const std::string pkg=packageOf(pathString(&level));
        if (pkg.empty()) { trace("fx ShowSubLevel (no level)"); return; }
        subLevels[pkg]=true; ++subLevelVersion;
        trace("fx ShowSubLevel "+leafOf(pkg));
    };
    chobiCommands["BCS_ChobiCommand_HideSubLevel"]=[=](int object) {
        const Value level=copyProp(object,"Level");
        const std::string pkg=packageOf(pathString(&level));
        if (pkg.empty()) { trace("fx HideSubLevel (no level)"); return; }
        subLevels[pkg]=false; ++subLevelVersion;
        trace("fx HideSubLevel "+leafOf(pkg));
    };
    // ---- Spawned actors and effects ---------------------------------------------------------
    auto spawnAt=[this](const std::string& path,const Value* loc,const Value* rot,const Value* scl,
                        const std::string& name,const char* label) -> Instance* {
        const int cls=resolvePath(*vm,path);
        Instance* a=nullptr;
        if (cls>=0) {
            // spawnActor needs the class package loaded (resolvePath already required it).
            const std::string& pkg=vm->objects.all[std::size_t(cls)].package;
            const std::string& cname=vm->objects.all[std::size_t(cls)].name;
            if (vm->objects.find(pkg,"Default__"+cname)>=0) a=spawnActor(cls,false);
            if (a) {
                Value tf=makeTransform(loc,rot,scl);
                a->values["@transform"]=std::move(tf);
                if (!name.empty()) {
                    Value nv=makeString(name); nv.name="@scriptName";
                    a->values["@scriptName"]=std::move(nv);
                }
                finishSpawning(a);
                if (!name.empty()) namedActors[name]=a;
            }
        }
        if (vm->trace) vm->trace(std::string("fx ")+label+" "+name+" "+(cls>=0 ? leafOf(path) : std::string("(class not found)")));
        return a;
    };
    chobiCommands["BCS_ChobiCommand_SpawnActor"]=[=](int object) {
        const Value actorClass=copyProp(object,"ActorClass");
        const Value loc=copyProp(object,"Location"), rot=copyProp(object,"Rotation"), scl=copyProp(object,"Scale");
        const std::string name=copyProp(object,"Name").s;
        spawnAt(pathString(&actorClass),&loc,&rot,&scl,name,"SpawnActor");
    };
    chobiCommands["BCS_ChobiCommand_DestroyActor"]=[=](int object) {
        const std::string name=copyProp(object,"Name").s;
        Instance* target=nullptr;
        auto it=namedActors.find(name);
        if (it!=namedActors.end()) { target=it->second; namedActors.erase(it); }
        if (!target && !name.empty()) {
            for (Instance* a:std::vector<Instance*>(actors)) if (a && !a->destroyed) {
                if (a->object>=0) {
                    const std::string& on=vm->objects.all[std::size_t(a->object)].name;
                    if (on==name || on.rfind(name+"_",0)==0) { target=a; break; }
                }
                if (const Value* label=vm->get(a,"@ActorLabel"); label && label->s==name) { target=a; break; }
            }
        }
        if (target) destroy(target);
        trace("fx DestroyActor "+name+(target ? "" : " (not found)"));
    };
    chobiCommands["BCS_ChobiCommand_SpawnEffect"]=[=](int object) {
        const Value effect=copyProp(object,"Effect");
        const Value loc=copyProp(object,"Location"), rot=copyProp(object,"Rotation");
        const std::string name=copyProp(object,"Name").s;
        if (!name.empty()) activeEffects.insert(name);
        spawnAt(pathString(&effect),&loc,&rot,nullptr,name,"SpawnEffect");
    };
    // StopEffect / StopEffectImmediate (x64 0x144D694F0; StopEffectImmediate sets +0xA0 in its
    // constructor): stops the spawned effect named Name (destroy immediate or fade). Effects that
    // have no actor (Niagara systems such as NS_Firefly_Fam) are only tracked by name.
    auto stopEffect=[=](int object,const char* label,bool immediate) {
        const std::string name=copyProp(object,"Name").s;
        bool found=false;
        auto it=namedActors.find(name);
        if (it!=namedActors.end()) {
            if (it->second && !it->second->destroyed) { destroy(it->second); found=true; }
            namedActors.erase(it);
        }
        if (!name.empty()) {
            found|=activeEffects.erase(name)>0;
            for (Instance* a:std::vector<Instance*>(actors)) if (a && !a->destroyed) {
                bool match=false;
                if (const Value* sn=vm->get(a,"@scriptName")) match|=sn->s==name;
                if (const Value* en=vm->get(a,"@effectName")) match|=en->s==name;
                if (!match && a->object>=0) {
                    const std::string& on=vm->objects.all[std::size_t(a->object)].name;
                    match|=on==name || on.rfind(name+"_",0)==0 || on.rfind("BP_"+name,0)==0;
                }
                if (match) { destroy(a); found=true; }
            }
        }
        trace(std::string("fx ")+label+" "+(name.empty() ? std::string("None") : name)+
              (immediate ? " immediate" : "")+(found ? "" : " (none)"));
    };
    chobiCommands["BCS_ChobiCommand_StopEffect"]=[=](int object) { stopEffect(object,"StopEffect",false); };
    chobiCommands["BCS_ChobiCommand_StopEffectImmediate"]=[=](int object) { stopEffect(object,"StopEffectImmediate",true); };
    chobiCommands["BCS_ChobiCommand_RemoveAllGlasses"]=[=](int) {
        int count=0;
        Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
        Instance* handler=nullptr;
        if (sub) if (Value* hv=vm->get(sub,"GlassPlacementHandler")) handler=vm->instance(*hv);
        if (handler) if (Value* list=vm->get(handler,"GlassesOnBoard")) {
            if (list->kind!=Kind::array) list->kind=Kind::array;
            for (Value& v:list->items) if (Instance* g=vm->instance(v)) if (!g->destroyed) {
                destroy(g);
                ++count;
            }
            list->items.clear();
        }
        trace("fx RemoveAllGlasses "+std::to_string(count));
    };
    chobiCommands["BCS_ChobiCommand_PreloadClass"]=[=](int object) {
        const Value cls=copyProp(object,"Class");
        trace("fx PreloadClass "+leafOf(pathString(&cls)));
    };
    // PreloadFamTrickCutIn / PlayFamTrickCutIn (x64 0x144D6CC70 / 0x144D6C640): the accepted Fam
    // trick's CutInCategory (EBCS_FamTrickCategory, BCS_FamSkillItemDataAsset+0x154, from
    // BCS_MainGameSubsystem.CurrentFamSkills; two active skills combine into BottleBottle..CardCard)
    // selects a PaperFlipbook in DA_FamTrickCutIn.Flipbooks and shows it as a full-screen
    // BCS_FullscreenFlipbookWidget. Here it is drawn with WB_ShowImageCommand (ImageWidgetClass)
    // over the viewport, switching its texture along KeyFrames.
    auto cutInCategory=[this]() -> int {
        Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
        const Value* list=sub ? vm->get(sub,"CurrentFamSkills") : nullptr;
        std::vector<int> cats;
        if (list && list->kind==Kind::array) for (auto& v:list->items) {
            Instance* item=vm->instance(v);
            if (!item) continue;
            const Value* c=vm->get(item,"CutInCategory");
            const int cat=c && c->kind!=Kind::unknown ? int(integer(*c)) : 0;
            if (cat>0 && cat<=3 && cats.size()<2) cats.push_back(cat);
            if (cats.size()>=2) break;
        }
        if (cats.empty()) return 0;
        if (cats.size()==1) return cats[0];
        int a=cats[0], b=cats[1];
        if (a>b) std::swap(a,b);
        if (a==1 && b==1) return 4;
        if (a==1 && b==2) return 5;
        if (a==1 && b==3) return 6;
        if (a==2 && b==2) return 7;
        if (a==2 && b==3) return 8;
        if (a==3 && b==3) return 9;
        return 0;
    };
    // EBCS_FamTrickCutIn of the accepted Fam tricks (0x144D6C1C0): the same category as the picture.
    chobiConditions["BCS_ChobiCondition_FamTrickCutIn"]=[this,cutInCategory](int object) {
        const Value* v=vm->objects.property(object,"Value");
        return cutInCategory()==(v && v->kind!=Kind::unknown ? int(integer(*v)) : 0);
    };
    chobiCommands["BCS_ChobiCommand_PreloadFamTrickCutIn"]=[=](int object) {
        const Value table=copyProp(object,"Table");
        const std::string path=pathString(&table);
        const int tableObj=resolvePath(*vm,path);
        trace("fx PreloadFamTrickCutIn "+leafOf(path)+(tableObj>=0 ? "" : " (not loaded)"));
    };
    chobiCommands["BCS_ChobiCommand_PlayFamTrickCutIn"]=[=](int object) {
        const Value table=copyProp(object,"Table");
        const std::string path=pathString(&table);
        const int tableObj=resolvePath(*vm,path);
        const int cat=cutInCategory();
        int flipbook=-1;
        double height=1.0;
        if (tableObj>=0) {
            if (const Value* hv=vm->objects.property(tableObj,"Height")) height=number(*hv);
            const Value* map=vm->objects.property(tableObj,"Flipbooks");
            if (map && map->kind==Kind::map) for (auto& pair:map->items) {
                if (pair.items.size()<2) continue;
                if (int(integer(pair.items[0]))!=cat) continue;
                const Value& v=pair.items[1];
                if (v.object>=0) flipbook=v.object;
                else if (!v.s.empty()) { Value r; r.s=v.s; flipbook=vm->resolve(r); }
                break;
            }
        }
        removeCutIn();
        cutInFrames.clear();
        cutInTexture=-1;
        double duration=0;
        if (flipbook>=0) {
            const Value* frames=vm->objects.property(flipbook,"KeyFrames");
            const Value* fpsv=vm->objects.property(flipbook,"FramesPerSecond");
            const double fps=fpsv && number(*fpsv)>0 ? number(*fpsv) : 15.0;
            double runTotal=0;
            if (frames) for (auto& kf:frames->items) {
                const Value* sp=kf.field("Sprite");
                int sprite=sp ? sp->object : -1;
                if (sprite<0 && sp && !sp->s.empty()) { Value r; r.s=sp->s; sprite=vm->resolve(r); }
                int tex=-1;
                if (sprite>=0) if (const Value* tv=vm->objects.property(sprite,"BakedSourceTexture")) {
                    tex=tv->object>=0 ? tv->object : (!tv->s.empty() ? [&] { Value r; r.s=tv->s; return vm->resolve(r); }() : -1);
                }
                const Value* run=kf.field("FrameRun");
                const double n=run && number(*run)>0 ? number(*run) : 1.0;
                cutInFrames.push_back({runTotal/fps,tex});
                runTotal+=n;
            }
            duration=runTotal/fps;
        }
        cutInDuration=duration>0 ? duration : 0;
        cutInLoop=false;
        if (cat>0 && screen) for (const auto& f:cutInFrames) screen->preparePicture(f.texture);
        if (flipbook>=0 && cutInFrames.empty()) {
            // A flipbook without frames: keep its first KeyFrame duration at 1 s.
            cutInDuration=1.0;
        }
        if (cat>0 && flipbook>=0 && screen) {
            int imgCls=-1;
            if (chobi && chobi->settings.count("ImageWidgetClass")) {
                Value r; r.s=chobi->settings["ImageWidgetClass"];
                imgCls=vm->resolve(r);
            }
            if (imgCls<0) { Value r; r.s="/Game/Bacchus/Art/UI/Common/WB_ShowImageCommand.WB_ShowImageCommand_C"; imgCls=vm->resolve(r); }
            pv::ui::Widget* w=imgCls>=0 ? screen->createWidget(imgCls) : nullptr;
            if (w) {
                const int firstTex=cutInFrames.empty() ? -1 : cutInFrames.front().texture;
                if (firstTex>=0) {
                    Value tv=objectValue(firstTex);
                    tv.name="Texture";
                    w->values["Texture"]=tv;
                }
                screen->addToViewport(*w,20);
                if (pv::ui::Widget* img=screen->find(*w,"Image_31")) {
                    const double scale=height>2.0 ? height/100.0 : (height>0 ? height : 1.0);
                    Value rt; rt.kind=Kind::structure; rt.name="RenderTransform";
                    // Scale X/Y only; pivot defaults to 0.5 (centre of the full-screen image).
                    Value sc; sc.kind=Kind::structure; sc.name="Scale";
                    Value sx=makeFloat(scale); sx.name="X";
                    Value sy=makeFloat(scale); sy.name="Y";
                    sc.items.push_back(sx); sc.items.push_back(sy);
                    rt.items.push_back(sc);
                    img->values["RenderTransform"]=rt;
                }
                cutInWidget=w;
                cutInTexture=firstTex;
                cutInTime=0;
            }
        }
        trace("fx PlayFamTrickCutIn cat="+std::to_string(cat)+" flipbook="+
              (flipbook>=0 ? vm->objects.all[std::size_t(flipbook)].name : std::string("none"))+
              " frames="+std::to_string(cutInFrames.size())+" duration="+fmtNum(cutInDuration));
    };
    // ---- Remaining script commands: camera release/wait, Fam max counter, board previews,
    // endings, effects ------------------------------------------------------------
    chobiCommands["BCS_ChobiCommand_ReleaseWinCamera"]=[=](int) {
        trace("fx ReleaseWinCamera");
    };
    chobiCommands["BCS_ChobiCommand_WaitCameraFade"]=[=](int object) {
        const double most=numProp(object,"MaxWaitSeconds",0.0), left=chobi->cameraFadeLeft();
        chobi->commandWait=most>0 ? std::min(most,left) : left;
        trace("fx WaitCameraFade "+fmtNum(chobi->commandWait));
    };
    chobiCommands["BCS_ChobiCommand_CountUpFamAlcoholMax"]=[=](int object) {
        const Value step=copyProp(object,"StepSound");
        // 0x144D69520: from the limit before the level advance to the current one, StepSound at each
        // step but not more often than MaxStepSounds; WaitForFade starts it after the fade-in.
        auto ask=[this](const char* name) -> std::int64_t {
            const std::string key=std::string("BCS_MainGameSubsystem.")+name;
            auto it=vm->natives.find(key);
            if (it==vm->natives.end()) return -1;
            std::vector<Value*> none;
            Value r;
            Call c{*vm,vm->wrap(std::string("BCS_MainGameSubsystem")),none,r,name,&key};
            it->second(c);
            return r.kind==Kind::unknown ? -1 : integer(r);
        };
        const std::int64_t from=ask("GetPreviousFamAlcoholMaxBeforeLevelAdvance"), to=ask("GetCurrentFamAlcoholMax");
        const double length=std::max(0.0,numProp(object,"Duration",0.0));
        famCount=FamCount{};
        if (from>=0 && to>=0 && from!=to) {
            famCount.active=true;
            famCount.from=famCount.shown=from;
            famCount.to=to;
            famCount.length=length;
            famCount.time=boolProp(object,"WaitForFade",false) ? -chobi->cameraFadeLeft() : 0;
            famCount.maxSounds=int(numProp(object,"MaxStepSounds",0));
            const int sound=resolvePath(*vm,pathString(&step));
            if (sound>=0) { famCount.sound.kind=Kind::object; famCount.sound.object=sound; }
            chobi->commandWait=length-famCount.time;
            showFamCount(from);
        }
        trace("fx CountUpFamAlcoholMax "+std::to_string(from)+" -> "+std::to_string(to)+" in "+fmtNum(length)+
              (pathString(&step).empty() ? "" : " step="+leafOf(pathString(&step))));
    };
    chobiCommands["BCS_ChobiCommand_SetPresentationLevel"]=[=](int object) {
        const int level=int(numProp(object,"Level",1));
        if (level>=1 && level<=5) look.level=level;         // 0x144E02510
        trace("fx SetPresentationLevel "+std::to_string(level));
    };
    chobiCommands["BCS_ChobiCommand_RecordOneNight"]=[=](int) {
        if (Instance* p=vm->wrap(std::string("BCS_PlayerProgressSubsystem"))) {
            const Value* cur=vm->get(p,"@oneNightCount");
            const std::int64_t n=cur ? integer(*cur)+1 : 1;
            // 0x144E0F100: the count starts over once it reaches OneNightEndingCount.
            Instance* game=vm->wrap(std::string("BCS_MainGameSubsystem"));
            Instance* rules=game ? vm->instance(*vm->get(game,"MainGameRule")) : nullptr;
            const Value* limit=rules ? vm->get(rules,"OneNightEndingCount") : nullptr;
            const std::int64_t need=limit && limit->kind!=Kind::unknown ? integer(*limit) : 3;
            Value v=makeInt(need>0 && n>=need ? 0 : n); v.name="@oneNightCount";
            p->values["@oneNightCount"]=std::move(v);
            Value morning=makeBool(true); morning.name="@famRoomMorningTalk";
            p->values["@famRoomMorningTalk"]=std::move(morning);
            trace("fx RecordOneNight count="+std::to_string(n));
            autosave();                                 // 0x144D733EE
        } else trace("fx RecordOneNight");
    };
    chobiCommands["BCS_ChobiCommand_LockInput"]=[=](int object) {
        chobi->inputLock=std::max(chobi->inputLock,numProp(object,"Seconds",0.0));
        trace("fx LockInput seconds="+fmtNum(numProp(object,"Seconds",0.0)));
    };
    // Fullscreen flipbook (PlayFullscreenFlipbook / StopFullscreenFlipbook): same flipbook widget
    // path as PlayFamTrickCutIn (WB_ShowImageCommand + KeyFrames); Loop repeats frame times.
    chobiCommands["BCS_ChobiCommand_PlayFullscreenFlipbook"]=[=](int object) {
        const Value flip=copyProp(object,"Flipbook");
        const std::string pth=pathString(&flip);
        int fbObj=-1;
        if (!pth.empty()) { Value r; r.s=pth; fbObj=vm->resolve(r); }
        const double height=numProp(object,"Height",100.0);
        const bool loop=boolProp(object,"Loop",false);
        removeCutIn();
        cutInFrames.clear();
        cutInTexture=-1;
        double duration=0;
        if (fbObj>=0) {
            const Value* frames=vm->objects.property(fbObj,"KeyFrames");
            const Value* fpsv=vm->objects.property(fbObj,"FramesPerSecond");
            const double fps=fpsv && number(*fpsv)>0 ? number(*fpsv) : 15.0;
            double runTotal=0;
            if (frames) for (auto& kf:frames->items) {
                const Value* sp=kf.field("Sprite");
                int sprite=sp ? sp->object : -1;
                if (sprite<0 && sp && !sp->s.empty()) { Value r; r.s=sp->s; sprite=vm->resolve(r); }
                int tex=-1;
                if (sprite>=0) if (const Value* tv=vm->objects.property(sprite,"BakedSourceTexture")) {
                    tex=tv->object>=0 ? tv->object : (!tv->s.empty() ? [&] { Value r; r.s=tv->s; return vm->resolve(r); }() : -1);
                }
                const Value* run=kf.field("FrameRun");
                const double n=run && number(*run)>0 ? number(*run) : 1.0;
                cutInFrames.push_back({runTotal/fps,tex});
                runTotal+=n;
            }
            duration=runTotal/fps;
        }
        cutInDuration=duration>0 ? duration : 0;
        cutInLoop=loop;
        if (screen) for (const auto& f:cutInFrames) screen->preparePicture(f.texture);
        int imgCls=-1;
        if (chobi && chobi->settings.count("ImageWidgetClass")) {
            Value r; r.s=chobi->settings["ImageWidgetClass"];
            imgCls=vm->resolve(r);
        }
        if (imgCls<0) { Value r; r.s="/Game/Bacchus/Art/UI/Common/WB_ShowImageCommand.WB_ShowImageCommand_C"; imgCls=vm->resolve(r); }
        pv::ui::Widget* w=fbObj>=0 && imgCls>=0 && screen ? screen->createWidget(imgCls) : nullptr;
        if (w) {
            const int firstTex=cutInFrames.empty() ? -1 : cutInFrames.front().texture;
            if (firstTex>=0) { Value tv=objectValue(firstTex); tv.name="Texture"; w->values["Texture"]=tv; }
            screen->addToViewport(*w,20);
            if (pv::ui::Widget* img=screen->find(*w,"Image_31")) {
                const double scale=height>2.0 ? height/100.0 : (height>0 ? height : 1.0);
                Value rt; rt.kind=Kind::structure; rt.name="RenderTransform";
                Value sc; sc.kind=Kind::structure; sc.name="Scale";
                Value sx=makeFloat(scale); sx.name="X";
                Value sy=makeFloat(scale); sy.name="Y";
                sc.items.push_back(sx); sc.items.push_back(sy);
                rt.items.push_back(sc);
                img->values["RenderTransform"]=rt;
            }
            cutInWidget=w;
            cutInTexture=firstTex;
            cutInTime=0;
        }
        trace("fx PlayFullscreenFlipbook "+leafOf(pth)+" frames="+std::to_string(cutInFrames.size())+
              " duration="+fmtNum(duration)+(loop ? " loop" : "")+(boolProp(object,"Wait",false) ? " wait" : ""));
    };
    chobiCommands["BCS_ChobiCommand_StopFullscreenFlipbook"]=[=](int object) {
        removeCutIn();
        trace("fx StopFullscreenFlipbook fade="+fmtNum(numProp(object,"FadeOut",-1)));
    };
    // BreakAllGlasses / ArrangeGlassesSymmetric: destroy all glasses on the board / lay them out
    // symmetrically around the board centre (SpacingScale multiplies the default spacing).
    chobiCommands["BCS_ChobiCommand_BreakAllGlasses"]=[=](int object) {
        int count=0;
        Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
        Instance* handler=sub ? vm->instance(*vm->get(sub,"GlassPlacementHandler")) : nullptr;
        if (handler) if (Value* list=vm->get(handler,"GlassesOnBoard")) {
            if (list->kind!=Kind::array) list->kind=Kind::array;
            for (Value& v:list->items) if (Instance* g=vm->instance(v)) if (!g->destroyed) { destroy(g); ++count; }
            list->items.clear();
        }
        const Value fx=copyProp(object,"Effect");
        trace("fx BreakAllGlasses "+std::to_string(count)+" effect="+leafOf(pathString(&fx)));
    };
    chobiCommands["BCS_ChobiCommand_ArrangeGlassesSymmetric"]=[=](int object) {
        const double spacing=std::max(0.0,numProp(object,"SpacingScale",1.0));
        Instance* sub=vm->wrap(std::string("BCS_MainGameSubsystem"));
        Instance* handler=sub ? vm->instance(*vm->get(sub,"GlassPlacementHandler")) : nullptr;
        Value* list=handler ? vm->get(handler,"GlassesOnBoard") : nullptr;
        int count=0;
        if (list && list->kind==Kind::array) {
            std::vector<Instance*> gs;
            for (Value& v:list->items) if (Instance* g=vm->instance(v)) if (!g->destroyed) gs.push_back(g);
            count=int(gs.size());
            for (int i=0;i<count;++i) {
                // 0x144DC5AA0: in steps of SpawnLocationOffset, the middle of the row at the handler.
                const double at=(double(i)-(count-1)/2.0)*spacing;
                Value ov=makeFloat(at); ov.name="@offset";
                gs[std::size_t(i)]->values["@offset"]=std::move(ov);
                placeGlass(gs[std::size_t(i)],handler);
            }
        }
        trace("fx ArrangeGlassesSymmetric "+std::to_string(count)+" scale="+fmtNum(spacing));
    };
    // VanishActor (Name): plays a vanish animation and destroys the actor (Immediate when the
    // animation ends; here the actor is destroyed at once, DestroyAtEnd). SetActorTexture(Name,
    // Texture, Parameter): sets the named texture parameter on the actor's components.
    chobiCommands["BCS_ChobiCommand_VanishActor"]=[=](int object) {
        const std::string name=copyProp(object,"Name").s;
        Instance* target=nullptr;
        auto it=namedActors.find(name);
        if (it!=namedActors.end()) { target=it->second; namedActors.erase(it); }
        if (!target) for (Instance* a:std::vector<Instance*>(actors)) if (a && !a->destroyed) {
            if (const Value* sn=vm->get(a,"@scriptName")) if (sn->s==name) { target=a; break; }
            if (a->object>=0 && vm->objects.all[std::size_t(a->object)].name==name) { target=a; break; }
        }
        if (target) destroy(target);
        trace("fx VanishActor "+name+(target ? "" : " (not found)"));
    };
    chobiCommands["BCS_ChobiCommand_SetActorTexture"]=[=](int object) {
        const std::string name=copyProp(object,"Name").s;
        const Value tex=copyProp(object,"Texture");
        const std::string param=copyProp(object,"Parameter").s;
        const int texObj=resolvePath(*vm,pathString(&tex));
        Instance* target=namedActors.count(name) ? namedActors[name] : nullptr;
        if (!target) for (Instance* a:actors) if (a && !a->destroyed) {
            if (const Value* sn=vm->get(a,"@scriptName")) if (sn->s==name) { target=a; break; }
        }
        if (target && texObj>=0 && !param.empty()) {
            Value tv=objectValue(texObj); tv.name="@texture:"+param;
            target->values["@texture:"+param]=std::move(tv);
        }
        trace("fx SetActorTexture "+name+" "+param+" tex="+std::to_string(texObj));
    };

}

bool MainGame::fxInSearch() const {
    if (!vm) return false;
    Instance* s=vm->wrap(std::string("BCS_SearchModeSubsystem"));
    if (!s) return false;
    const Value* v=vm->get(s,"bIsGamePhase");
    return v && truth(*v);
}

void MainGame::showFamCount(std::int64_t value) {
    famCount.shown=value;
    Instance* fam=famBartender();
    Instance* status=fam ? vm->instance(*vm->get(fam,"DrinkerStatus")) : nullptr;
    const std::string key="BCS_DrinkerStatusComponent.SetAlcoholMax";
    auto it=vm->natives.find(key);
    if (!status || it==vm->natives.end()) return;
    Value v=makeInt(value), r;
    std::vector<Value*> args{&v};
    Call c{*vm,status,args,r,"SetAlcoholMax",&key};
    it->second(c);
}
void MainGame::tickFx(double dt) {
    negaTick(dt);
    tickScoreboard(dt);
    tickSequence(dt);
    if (famCount.active && (famCount.time+=dt)>=0) {
        const std::int64_t steps=famCount.to-famCount.from;
        const double at=famCount.length>0 ? std::min(1.0,famCount.time/famCount.length) : 1;
        const std::int64_t value=famCount.from+std::int64_t(double(steps)*at);
        if (value!=famCount.shown) {
            showFamCount(value);
            const double part=double(value-famCount.from)/double(steps);
            const int due=int(std::ceil(part*std::min<double>(famCount.maxSounds,double(std::abs(steps)))));
            if (due>famCount.sounds) {
                famCount.sounds=due;
                if (famCount.sound.object>=0) pv::audio::uiSound(*vm,&famCount.sound);
            }
        }
        if (at>=1) famCount.active=false;
    }
    auto blend=[dt](double& cur,double& from,double& to,double& time,double& duration) {
        if (duration<=0) return;
        time+=dt;
        const double t=std::max(0.0,std::min(1.0,duration>0 ? time/duration : 1.0));
        cur=from+(to-from)*t;
        if (time>=duration) { cur=to; duration=0; }
    };
    if (vignetteDuration>0) {
        double time=vignetteTime, duration=vignetteDuration;
        blend(vignetteWeight,vignetteWeightFrom,vignetteWeightTo,time,duration);
        blend(vignette,vignetteFrom,vignetteTo,vignetteTime,vignetteDuration);
    }
    if (screenDarkDuration>0) blend(screenDark,screenDarkFrom,screenDarkTo,screenDarkTime,screenDarkDuration);
    if (dofDuration>0) blend(dof,dofFrom,dofTo,dofTime,dofDuration);
    if (radialDuration>0) blend(radial,radialFrom,radialTo,radialTime,radialDuration);
    else if (radialPulse) {
        radialHoldLeft-=dt;
        if (radialHoldLeft<=0) {
            radialPulse=false;
            radialFrom=radial; radialTo=0; radialTime=0; radialDuration=0.12;
        }
    }
    if (shakeTime>0) {
        shakeTime=std::max(0.0,shakeTime-dt);
        if (shakeTime<=0) { shakeDuration=0; shakeAmp=0; }
    }
    if (playerAnimActive) {
        playerAnimTime+=dt;
        int frame=int(playerAnimTime*30.0);
        if (playerAnimMax>0) {
            if (frame>playerAnimMax) {
                if (playerAnimLoop) frame%=playerAnimMax+1;
                else {
                    frame=playerAnimMax;
                    if (playerAnimAutoRemove) playerAnimActive=false;
                }
            }
        }
        playerAnimFrame=frame;
        if (playerAnimActive) updatePlayerAnimMid();
    }
    tickCutIn(dt);
}

void MainGame::tickCutIn(double dt) {
    if (!cutInWidget) return;
    cutInTime+=dt;
    int texture=cutInTexture;
    const double sample=cutInLoop && cutInDuration>0 ? std::fmod(cutInTime,cutInDuration) : cutInTime;
    if (!cutInFrames.empty()) {
        texture=cutInFrames.front().texture;
        for (auto& f:cutInFrames) { if (f.at<=sample) texture=f.texture; else break; }
    }
    if (texture!=cutInTexture && screen) {
        cutInTexture=texture;
        if (pv::ui::Widget* img=screen->find(*cutInWidget,"Image_31")) {
            if (texture>=0) {
                Value brush;
                if (const Value* old=screen->get(*img,"Brush")) brush=*old;
                brush.name="Brush";
                if (brush.kind==Kind::unknown) brush.kind=Kind::structure;
                bool set=false;
                for (Value& it:brush.items) if (it.name=="ResourceObject") {
                    it.kind=Kind::object; it.object=texture; it.s.clear(); it.instance=nullptr; set=true;
                }
                if (!set) {
                    Value r; r.name="ResourceObject"; r.kind=Kind::object; r.object=texture;
                    brush.items.push_back(std::move(r));
                }
                img->values["Brush"]=std::move(brush);
            }
        }
        if (cutInWidget) {
            Value tv=objectValue(texture); tv.name="Texture";
            cutInWidget->values["Texture"]=std::move(tv);
        }
    }
    if (cutInDuration>0 && !cutInLoop && cutInTime>=cutInDuration) removeCutIn();
}
void MainGame::removeCutIn() {
    if (cutInWidget && screen) screen->removeFromViewport(*cutInWidget);
    cutInWidget=nullptr;
    cutInFrames.clear();
    cutInTexture=-1;
    cutInLoop=false;
    cutInTime=0;
    cutInDuration=0;
}

void MainGame::applyShake(pv::scene::Camera& c) const {
    if (const double zoom=nega.playing ? nega.scale*nega.zoom.at(nega.time) : 0;zoom>0.0005)
        c.fov=2*std::atan(std::tan(c.fov*kPi/360)/(1+zoom))*360/kPi/2;
    if (shakeTime<=0 || shakeDuration<=0) return;
    const double elapsed=shakeDuration-shakeTime;
    const double fade=std::max(0.0,std::min(1.0,shakeTime/shakeDuration));
    const double amp=shakeAmp*fade;
    const double freq=shakeAmp>3.0 ? 16.0 : 9.0;
    const double ph=elapsed*2.0*kPi*freq;
    const double wave=std::sin(ph), wave2=std::cos(ph*0.73);
    if (shakeKind==1) {          // OnlyAxisY: vertical shake (pitch + slight roll)
        c.pitch+=wave*amp; c.roll+=wave2*amp*0.3;
        c.z+=wave*amp*0.6;
    } else if (shakeKind==2) {   // OnlyAxisX: yaw
        c.yaw+=wave*amp; c.x+=wave*amp*0.4;
    } else if (shakeKind==3) {   // OnlyAxisZ: roll
        c.roll+=wave*amp*1.5;
    } else {
        c.pitch+=wave*amp*0.7; c.yaw+=wave2*amp*0.7;
        c.x+=wave*amp*0.4; c.z+=wave2*amp*0.3;
    }
}

// Builds the real WB_PlayerAnimation widget over a MaterialInstanceDynamic whose TextureArray
// parameter is the command's T2DArray_Player_* asset and whose frame index follows the
// command's MaxFrame at 30 fps (the original subsystem updates the texture index per frame).
void MainGame::updatePlayerAnimMid() {
    if (!vm || !screen) return;
    if (playerAnimTex<0 && !playerAnimAsset.empty()) playerAnimTex=resolvePath(*vm,playerAnimAsset);
    if (!playerAnimWidget) {
        const std::string pkg="/Game/Bacchus/Art/UI/PlayerAnimation/WB_PlayerAnimation";
        if (vm->require(pkg)) {
            int cls=vm->objects.find(pkg,"WB_PlayerAnimation_C");
            if (cls<0) cls=vm->classOf("WB_PlayerAnimation_C");
            if (cls>=0) playerAnimWidget=screen->createWidget(cls);
        }
    }
    if (!playerAnimMID) {
        playerAnimMID=make(-1,-1,"MaterialInstanceDynamic");
        if (playerAnimTex>=0) {
            Value tv=objectValue(playerAnimTex);
            tv.name="@texture:TextureArray";
            playerAnimMID->values["@texture:TextureArray"]=std::move(tv);
        }
        Value ck=makeFloat(1.0); ck.name="@scalar:UseChromaKey";
        playerAnimMID->values["@scalar:UseChromaKey"]=std::move(ck);
    }
    if (playerAnimTex>=0) {
        Value tv=objectValue(playerAnimTex); tv.name="@texture:TextureArray";
        playerAnimMID->values["@texture:TextureArray"]=std::move(tv);
    }
    // Frame -> Texture2DArray slice through the asset's BCS_TextureArrayFrameMap AssetUserData.
    int slice=playerAnimFrame;
    if (playerAnimTex>=0) if (const Value* ud=vm->objects.property(playerAnimTex,"AssetUserData")) {
        for (const Value& u:ud->items) {
            const int m=u.object>=0 ? u.object : (u.instance ? u.instance->object : -1);
            const Value* map=m>=0 ? vm->objects.property(m,"FrameToSlice") : nullptr;
            if (map && !map->items.empty()) {
                const int last=int(map->items.size())-1;
                const std::size_t k=std::size_t(std::max(0,std::min(playerAnimFrame,last)));
                slice=int(integer(map->items[k]));
                break;
            }
        }
    }
    Value fv=makeFloat(double(slice)); fv.name="@scalar:TextureIndex";
    playerAnimMID->values["@scalar:TextureIndex"]=std::move(fv);
    if (playerAnimWidget) {
        pv::ui::Widget* img=screen->find(*playerAnimWidget,"Image");
        if (img) {
            const Value* old=screen->get(*img,"Brush");
            Value brush=old ? *old : Value{};
            brush.name="Brush";
            bool set=false;
            for (Value& it:brush.items) if (it.name=="ResourceObject") {
                it.kind=Kind::object; it.object=-1; it.s.clear(); it.instance=playerAnimMID; set=true;
            }
            if (!set) {
                Value r; r.name="ResourceObject"; r.kind=Kind::object; r.instance=playerAnimMID;
                brush.items.push_back(std::move(r));
            }
            img->values["Brush"]=std::move(brush);
        }
    }
}

}

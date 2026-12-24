// Fam's mouth during a spoken line (R087): BCS_FamLipSyncComponent of BP_BT0000 with DA_FamMouthTable.
// The loudness of the line (CookedEnvelopeTimeData of its SoundWave, a share of its own peak) opens
// the mouth, and the material of her movie lays the picture of this frame over the closed one
// (MF_FamMouthOverlay). Update 0x144DA5CF0, frame 0x144DA5BB0, picture 0x144D4AFA0, place 0x144D4AFF0.
#include "core/maingame.hpp"
#include "core/audio.hpp"
#include <algorithm>
#include <cmath>
#include <cstdlib>
namespace pv::game {
using pv::io::Value;
namespace {
int whole(const Value* v) { return v ? int(pv::vm::integer(*v)) : 0; }
double real(const Value* v, double missing) { return v ? pv::vm::number(*v) : missing; }
}
void MainGame::loadMouths() {
    if (mouths.loaded || !vm) return;
    mouths.loaded=true;
    const std::string package="/Game/Bacchus/Art/Character/Fam/Mouth/DA_FamMouthTable";
    const auto& o=vm->objects;
    int table=o.find(package,"DA_FamMouthTable");
    if (table<0 && vm->require(package)) table=o.find(package,"DA_FamMouthTable");
    if (table<0) return;
    // Defaults of the class (0x144CF03B0); the asset holds the clips only.
    mouths.smallOpen=real(o.property(table,"SmallOpenThreshold"),0.15);
    mouths.smallClose=real(o.property(table,"SmallCloseThreshold"),0.1);
    mouths.largeOpen=real(o.property(table,"LargeOpenThreshold"),0.5);
    mouths.largeClose=real(o.property(table,"LargeCloseThreshold"),0.4);
    mouths.hold=real(o.property(table,"MinHoldSeconds"),1.0/12);
    mouths.ahead=real(o.property(table,"AudioTimeOffsetSeconds"),0);
    const Value* clips=o.property(table,"Clips");
    if (!clips) return;
    auto point=[](const Value& v,const char* name,int out[2]) {
        const Value* p=v.field(name);
        out[0]=p ? whole(p->field("X")) : 0;
        out[1]=p ? whole(p->field("Y")) : 0;
    };
    for (const Value& c:clips->items) {
        MouthClip clip;
        const Value* path=c.field("MediaSourcePath");
        if (!path) continue;
        clip.source=path->s.substr(0,path->s.find('.'));
        point(c,"SourceImageSize",clip.size);
        clip.frames=whole(c.field("FrameCount"));
        clip.rate=whole(c.field("FrameRate"));
        const char* const names[2]={"SmallOpen","LargeOpen"};
        for (int k=0;k<2;++k) if (const Value* s=c.field(names[k])) {
            MouthShape& shape=clip.shapes[k];
            auto texture=[&](const Value* v) { return !v ? -1 : v->object>=0 ? v->object : vm->resolve(*v); };
            shape.textures.push_back(texture(s->field("Texture")));
            if (const Value* extra=s->field("ExtraTextures")) for (const Value& e:extra->items) shape.textures.push_back(texture(&e));
            point(*s,"ImagePosition",shape.image);
            point(*s,"TexturePosition",shape.at);
            point(*s,"TextureSize",shape.extent);
            if (const Value* y=s->field("FrameOffsetY")) for (const Value& e:y->items) shape.y.push_back(whole(&e));
            if (const Value* v=s->field("FrameVariants")) for (const Value& e:v->items) shape.variants.push_back(whole(&e));
        }
        if (clip.size[0]>0 && clip.size[1]>0 && clip.rate>0) mouths.clips.push_back(std::move(clip));
    }
    if (vm->trace) vm->trace("mouths of "+std::to_string(mouths.clips.size())+" clips");
}
// The place of the mouth on the picture (left, top, right, bottom as shares) and its texture.
int MainGame::mouthPicture(const std::string& source,double seconds,double place[4]) {
    for (const MouthClip& clip:mouths.clips) if (clip.source==source) {
        mouths.seen=0.5;
        if (!mouths.shape) return -1;
        const MouthShape& s=clip.shapes[mouths.shape-1];
        const int frame=clip.frames>0 ? std::max(0,std::min(clip.frames-1,int(std::floor(seconds*clip.rate+0.5)))) : 0;
        if (std::size_t(frame)>=s.y.size() || s.extent[0]<=0 || s.extent[1]<=0) return -1;
        std::size_t variant=0;
        if (!s.variants.empty()) {
            if (std::size_t(frame)>=s.variants.size()) return -1;
            variant=std::size_t(s.variants[std::size_t(frame)]);
        }
        if (variant>=s.textures.size()) return -1;
        const double top=double(s.y[std::size_t(frame)]-s.image[1]+s.at[1]);
        place[0]=double(s.at[0])/clip.size[0];
        place[1]=top/clip.size[1];
        place[2]=double(s.at[0]+s.extent[0])/clip.size[0];
        place[3]=(top+s.extent[1])/clip.size[1];
        return s.textures[variant];
    }
    return -1;
}
// All pictures of a clip, to have them ready before the first word.
std::vector<int> MainGame::mouthPictures(const std::string& source) const {
    std::vector<int> out;
    for (const MouthClip& clip:mouths.clips) if (clip.source==source)
        for (const MouthShape& s:clip.shapes) out.insert(out.end(),s.textures.begin(),s.textures.end());
    return out;
}
void MainGame::tickLips(double dt) {
    if (!vm) return;
    if (mouths.seen<=0) { mouths.shape=0; return; }         // no movie of the table on the screen
    mouths.seen-=dt;
    static const char* const forced=std::getenv("PV_MOUTH");    // diagnostics, Bacchus.Debug.FamMouth
    if (forced) { mouths.shape=std::max(0,std::min(2,std::atoi(forced))); return; }
    double at=0;
    const std::string line=pv::audio::voiceLine(at);
    if (line!=mouths.line) {
        mouths.line=line;
        mouths.level.clear();
        mouths.time.clear();
        mouths.peak=0;
        if (!line.empty()) {
            loadMouths();
            const std::string package="/Game/"+line, name=line.substr(line.rfind('/')+1);
            int wave=vm->objects.find(package,name);
            if (wave<0 && vm->require(package)) wave=vm->objects.find(package,name);
            // Read once: as properties the levels of a line take a hundred times their size.
            const auto known=mouths.lines.find(line);
            if (known!=mouths.lines.end()) { mouths.level=known->second.first; mouths.time=known->second.second; }
            else if (wave>=0) {
                auto& o=const_cast<pv::io::Objects&>(vm->objects);
                for (Value& p:o.all[std::size_t(wave)].props) if (p.name=="CookedEnvelopeTimeData") {
                    for (const Value& e:p.items) {
                        const Value* a=e.field("Amplitude");
                        const Value* t=e.field("TimeSec");
                        if (!a || !t) continue;
                        mouths.level.push_back(float(pv::vm::number(*a)));
                        mouths.time.push_back(float(pv::vm::number(*t)));
                    }
                    std::vector<Value>().swap(p.items);
                }
                mouths.lines[line]={mouths.level,mouths.time};
            }
            for (float a:mouths.level) mouths.peak=std::max(mouths.peak,double(a));
            if (vm->trace) vm->trace("mouth of "+name+": "+std::to_string(mouths.level.size())+" levels");
        }
    }
    double level=0;
    if (mouths.peak>0) {
        const double t=std::max(0.0,at+mouths.ahead);
        const std::size_t next=std::size_t(std::upper_bound(mouths.time.begin(),mouths.time.end(),float(t))-mouths.time.begin());
        if (!next) level=mouths.level.front();
        else if (next>=mouths.level.size()) level=mouths.level.back();
        else {
            const double span=mouths.time[next]-mouths.time[next-1];
            const double share=span>0 ? (t-mouths.time[next-1])/span : 0;
            level=mouths.level[next-1]+(mouths.level[next]-mouths.level[next-1])*share;
        }
        level=std::max(0.0,std::min(1.0,level/mouths.peak));
    }
    mouths.held+=dt;
    if (mouths.held<mouths.hold) return;
    int shape=0;
    if (mouths.shape==1) shape=level>=mouths.largeOpen ? 2 : level<mouths.smallClose ? 0 : 1;
    else if (mouths.shape==2) shape=level<mouths.smallClose ? 0 : level>=mouths.largeClose ? 2 : 1;
    else shape=level>=mouths.largeOpen ? 2 : level>=mouths.smallOpen ? 1 : 0;
    if (shape==mouths.shape) return;
    mouths.shape=shape;
    mouths.held=0;
    if (vm->trace) vm->trace("mouth "+std::to_string(shape)+" at "+std::to_string(at)+" level "+std::to_string(level));
}
} // namespace pv::game
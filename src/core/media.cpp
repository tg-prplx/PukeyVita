// Media framework natives (R022, R035, R037): MediaPlayer opening FileMediaSource movies
// from the PAK or from a re-encoded override file (pv::video::overrideDir()). The player
// keeps time from the movie's own duration (mp4 'mvhd' box), so OnEndReached and the
// Blueprint flow behind it happen when the movie ends. The current frame is decoded on
// demand for MediaTexture (RGBA, <=1280x720); GetWidth/Height report the movie size.
#include "core/media.hpp"
#include "core/gfx.hpp"
#include "core/threadend.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <memory>
#include <vector>
#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#endif

namespace pv::vm {
using namespace pv::io;
namespace {
std::uint64_t be(const Byte* p,int n) { std::uint64_t v=0; for (int k=0;k<n;++k) v=(v<<8)|p[k]; return v; }
// Duration in seconds from moov/mvhd, reading box headers with ranged reads.
bool movieDuration(const pv::video::Input& in,double& seconds) {
    std::uint64_t at=0;
    pv::video::Byte head[16];
    for (int guard=0;guard<64 && at+8<=in.size;++guard) {
        if (!in.range(at,head,8)) return false;
        std::uint64_t size=be(head,4);
        std::uint64_t header=8;
        if (size==1) {
            if (!in.range(at+8,head+8,8)) return false;
            size=be(head+8,8);
            header=16;
        } else if (!size) size=in.size-at;
        if (size<header) return false;
        if (!std::memcmp(head+4,"moov",4)) {
            // Children of moov: find mvhd.
            std::uint64_t c=at+header;
            while (c+8<=at+size) {
                pv::video::Byte h[8];
                if (!in.range(c,h,8)) return false;
                const std::uint64_t cs=be(h,4);
                if (cs<8) return false;
                if (!std::memcmp(h+4,"mvhd",4)) {
                    pv::video::Byte m[32];
                    if (!in.range(c+8,m,32)) return false;
                    if (m[0]==1) { seconds=double(be(m+20,8))/double(be(m+16,4) ? be(m+16,4) : 1); }
                    else { seconds=double(be(m+16,4))/double(be(m+12,4) ? be(m+12,4) : 1); }
                    return true;
                }
                c+=cs;
            }
            return false;
        }
        at+=size;
    }
    return false;
}
// Range callback for pv::video::Decoder backed by the PAK file or an override file (R037).
struct MovieSource {
    const Pak* pak=nullptr;
    PakFile file;
    std::shared_ptr<pv::video::FileSource> local;   // re-encoded replacement in overrideDir
    std::uint64_t size() const { return local ? local->size() : file.size; }
    static bool read(void* context,std::uint64_t offset,pv::video::Byte* dst,std::uint32_t len) {
        auto* self=static_cast<MovieSource*>(context);
        if (!self) return false;
        if (self->local) return self->local->read(offset,dst,len);
        return self->pak &&
               self->pak->readRange(self->file,offset,dst,U(len))==Status::ok;
    }
    pv::video::Input input() {
        pv::video::Input in;
        in.context=this;
        in.read=&MovieSource::read;
        in.size=size();
        return in;
    }
};
enum class AudioPrep { Ok, NoAudio, Failed };
struct AudioTrackData {
    std::shared_ptr<std::vector<std::uint8_t>> adts;
    int channels=0, sampleRate=0;
    std::uint64_t frames=0;
    std::vector<std::uint8_t> config;
};
// R070: shared by the synchronous path (PC / PAK fallback) and the Vita background job.
AudioPrep prepareAudioTrack(const pv::video::Input& input,double duration,
                            AudioTrackData& data,std::string& error,
                            const std::atomic<bool>* cancel) {
    pv::video::Mp4 mp4;
    if (!mp4.open(input)) { error="video audio demux failed"; return AudioPrep::Failed; }
    if (!mp4.hasAudio()) return AudioPrep::NoAudio;
    const pv::video::AudioTrack& at=mp4.audioTrack();
    if (at.sampleRate!=48000 || at.channels<1 || at.channels>2) {
        error="video audio unsupported "+std::to_string(at.sampleRate)+" Hz";
        return AudioPrep::Failed;
    }
    std::uint64_t expected=0;
    const double timeline=duration>0 ? duration : at.duration;
    if (timeline>0) expected=std::uint64_t(std::llround(timeline*48000.0));
    else if (at.sampleCount) expected=std::uint64_t(at.sampleCount)*1024;
    if (expected==0 && at.sampleCount) expected=std::uint64_t(at.sampleCount)*1024;
    if (expected==0) return AudioPrep::Failed;
    auto adts=std::make_shared<std::vector<std::uint8_t>>();
    if (!mp4.audioAdts(*adts,cancel)) {
        if (cancel && cancel->load(std::memory_order_relaxed)) { error.clear(); return AudioPrep::Failed; }
        error="video audio demux failed";
        return AudioPrep::Failed;
    }
    data.adts=std::move(adts);
    data.channels=int(at.channels);
    data.sampleRate=int(at.sampleRate);
    data.frames=expected;
    data.config=at.config;
    return AudioPrep::Ok;
}
#ifdef __vita__
void runMediaAudioJob(MediaAudioJob* job) {
    const auto started=std::chrono::steady_clock::now();
    pv::video::FileSource fs;
    if (!fs.open(job->path)) {
        job->error="video audio decode failed";
        job->done.store(true,std::memory_order_release);
        return;
    }
    AudioTrackData data;
    std::string error;
    const AudioPrep result=prepareAudioTrack(fs.input(),job->duration,data,error,&job->cancel);
    job->prepMs=std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now()-started).count();
    if (job->cancel.load(std::memory_order_relaxed)) {
        job->done.store(true,std::memory_order_release);
        return;
    }
    if (result==AudioPrep::Ok) {
        job->ok=true;
        job->adts=std::move(data.adts);
        job->channels=data.channels;
        job->frames=data.frames;
    } else if (result==AudioPrep::NoAudio) {
        job->noAudio=true;
    } else {
        job->error=error;
    }
    job->done.store(true,std::memory_order_release);
}
int mediaAudioJobThread(SceSize,void* argp) {
    {
        pv::ThreadEnd end;
        void* raw=nullptr;
        if (argp) std::memcpy(&raw,argp,sizeof(raw));
        auto* job=static_cast<MediaAudioJob*>(raw);
        if (job) runMediaAudioJob(job);
        MediaAudioJob::release(job);
    }
    return sceKernelExitDeleteThread(0);
}
bool startMediaAudioJob(MediaAudioJob* job) {
    const SceUID th=sceKernelCreateThread("pv_media_audio",mediaAudioJobThread,0x40,0x8000,0,0,
                                          nullptr);
    if (th<0) return false;
    job->owners.fetch_add(1);
    void* raw=job;
    if (sceKernelStartThread(th,sizeof(raw),&raw)<0) {
        job->owners.fetch_sub(1);
        sceKernelDeleteThread(th);
        return false;
    }
    return true;
}
#endif
void cancelAudioJob(Media::State& s) {
    if (s.audioJob) s.audioJob->cancel.store(true,std::memory_order_release);
    MediaAudioJob::release(s.audioJob);
}
std::map<Machine*,Media*>& registry() {
    static std::map<Machine*,Media*> instances;
    return instances;
}
}
Media::~Media() {
    for (auto& [player,s]:players) {
        if (s.audioPlaying) pv::audio::mixer().stopNamed(s.audioName,0.0);
        cancelAudioJob(s);
    }
    auto& all=registry();
    for (auto it=all.begin();it!=all.end();++it)
        if (it->second==this) { all.erase(it); break; }
}
Media* Media::find(Machine& machine) {
    auto& all=registry();
    auto it=all.find(&machine);
    return it==all.end() ? nullptr : it->second;
}
void Media::attach(Machine& m) {
    vm=&m;
    pv::video::setTrace([this](const std::string& message) { if (vm && vm->trace) vm->trace(message); });
    registry()[&m]=this;
    m.tickers.push_back([this](double dt) { tick(dt); });
    // OpenSource(Source) -> bool. OpenSourceLatent(WorldContext, LatentInfo, Source, Options, out bSuccess).
    m.natives["MediaPlayer.OpenSource"]=[this](Call& c) {
        c.result=makeBool(c.self && !c.args.empty() && c.args[0] && open(*c.self,*c.args[0]));
    };
    m.natives["MediaPlayer.OpenSourceLatent"]=[this](Call& c) {
        if (c.args.size()<5 || !c.self) return;
        const bool ok=open(*c.self,*c.args[2]);
        if (ok && c.args[3]) {
            // EMediaPlayerOptionBooleanOverride: 0 = MediaPlayer setting, 1 = enabled, 2 = disabled.
            auto& s=players[c.self];
            if (const Value* loop=c.args[3]->field("Loop")) {
                const std::int64_t v=integer(*loop);
                if (v==1) s.loop=true; else if (v==2) s.loop=false;
            }
            if (const Value* play=c.args[3]->field("PlayOnOpen")) {
                const std::int64_t v=integer(*play);
                if (v==1) s.playing=s.open; else if (v==2) s.playing=false;
            }
        }
        if (c.args[4]) *c.args[4]=makeBool(ok);
        const Value& info=*c.args[1];
        Machine::Latent l;
        l.at=vm->now;
        const Value* link=info.field("Linkage");
        const Value* fn=info.field("ExecutionFunction");
        const Value* target=info.field("CallbackTarget");
        l.linkage=link ? integer(*link) : 0;
        l.function=fn ? fn->s : std::string();
        l.target=target && target->instance ? target->instance : target && target->object>=0 ? vm->wrap(target->object) : nullptr;
        if (!l.target && c.args[0]) l.target=c.args[0]->instance;
        vm->latent.push_back(l);
    };
    m.natives["MediaPlayer.Play"]=[this](Call& c) { if (c.self) { auto& s=players[c.self]; s.playing=s.open; } c.result=makeBool(true); };
    m.natives["MediaPlayer.Pause"]=[this](Call& c) { if (c.self) { auto& s=players[c.self]; stopAudioVoice(s); s.playing=false; } c.result=makeBool(true); };
    m.natives["MediaPlayer.Close"]=[this](Call& c) {
        if (c.self) { auto& s=players[c.self]; stopAudioVoice(s); cancelAudioJob(s); s=State{}; }
    };
    m.natives["MediaPlayer.Rewind"]=[this](Call& c) {
        if (c.self) { auto& s=players[c.self]; stopAudioVoice(s); s.time=0; }
        c.result=makeBool(true);
    };
    m.natives["MediaPlayer.IsPlaying"]=[this](Call& c) { c.result=makeBool(c.self && players[c.self].playing); };
    m.natives["MediaPlayer.IsReady"]=[this](Call& c) { c.result=makeBool(c.self && players[c.self].open); };
    m.natives["MediaPlayer.IsPaused"]=[this](Call& c) { c.result=makeBool(c.self && players[c.self].open && !players[c.self].playing); };
    m.natives["MediaPlayer.SetLooping"]=[this](Call& c) {
        if (c.self && !c.args.empty() && c.args[0]) {
            auto& s=players[c.self];
            const bool loop=truth(*c.args[0]);
            if (s.loop!=loop) { s.loop=loop; stopAudioVoice(s); }
        }
        c.result=makeBool(true);
    };
    m.natives["MediaPlayer.GetTime"]=[this](Call& c) { c.result=makeFloat(c.self ? players[c.self].time : 0); };
    m.natives["MediaPlayer.GetDuration"]=[this](Call& c) { c.result=makeFloat(c.self ? players[c.self].duration : 0); };
    m.natives["MediaPlayer.SetRate"]=[](Call& c) { c.result=makeBool(true); };
    m.natives["MediaPlayer.Seek"]=[this](Call& c) {
        if (c.self && !c.args.empty() && c.args[0]) {
            auto& s=players[c.self];
            stopAudioVoice(s);
            s.time=number(*c.args[0]);
        }
        c.result=makeBool(true);
    };
    // MediaTexture (R035): movie size from the MediaPlayer's opened source; the frame itself
    // is decoded lazily by Screen drawing.
    m.natives["MediaTexture.GetWidth"]=[this](Call& c) {
        int w=0,h=0;
        const int texture=c.self ? c.self->object : -1;
        c.result=makeInt(textureSize(texture,w,h) ? w : 0);
    };
    m.natives["MediaTexture.GetHeight"]=[this](Call& c) {
        int w=0,h=0;
        const int texture=c.self ? c.self->object : -1;
        c.result=makeInt(textureSize(texture,w,h) ? h : 0);
    };
}
bool Media::open(Instance& player,const Value& source) {
    pv::watchdog::Scope openScope("load/video");
    auto existing=players.find(&player);
    if (existing!=players.end()) { stopAudioVoice(existing->second); cancelAudioJob(existing->second); }
    State s;
    const Objects& o=vm->objects;
    const int src=source.instance ? source.instance->object : source.object;
    const Value* path=src>=0 ? o.property(src,"FilePath") : nullptr;
    if (!path) { players[&player]=std::move(s); return false; }
    std::string p=path->s;
    if (!p.compare(0,2,"./")) p=p.substr(2);
    s.file="PUKEY_GODDESS_SHOT_TRICK/Content/"+p;
    // R037: a re-encoded file under overrideDir() replaces the PAK movie of the same relative path.
    std::string overridePath;
    if (pv::video::findOverride(s.file,overridePath)) s.overridePath=std::move(overridePath);
    // R081: the length of every movie is read once; Fam asks for it at the start of each clip.
    static std::map<std::string,double> lengths;
    const std::string lengthKey=s.overridePath.empty() ? s.file : s.overridePath;
    const auto known=lengths.find(lengthKey);
    if (known!=lengths.end()) s.duration=known->second;
    else {
        MovieSource probe;
        if (!s.overridePath.empty()) {
            probe.local=std::make_shared<pv::video::FileSource>();
            probe.local->bufferBytes=32*1024;
            if (!probe.local->open(s.overridePath)) { probe.local.reset(); s.overridePath.clear(); }
        }
        if (!probe.local) {
            PakFile f;
            const Pak* pak=mount.pak();
            if (!pak || !pak->find(s.file,f)) { players[&player]=std::move(s); return false; }
            probe.pak=pak;
            probe.file=f;
        }
        pv::video::Input probeInput=probe.input();
        if (!movieDuration(probeInput,s.duration)) { players[&player]=std::move(s); return false; }
        lengths[s.overridePath.empty() ? s.file : s.overridePath]=s.duration;
    }
    s.open=true;
    // MediaPlayer assets play on open unless PlayOnOpen is false (UMediaPlayer default true).
    const Value* playOnOpen=player.object>=0 ? o.property(player.object,"PlayOnOpen") : nullptr;
    s.playing=!playOnOpen || truth(*playOnOpen);
    const Value* loop=player.object>=0 ? o.property(player.object,"Loop") : nullptr;
    s.loop=loop && truth(*loop);
    // Opening is asynchronous in UE: OnMediaOpened(OpenedUrl) comes after the call returns, so
    // a delegate bound right after OpenSource (WB_MainGame_RunSkill) still hears it.
    s.announce=true;
    char voiceName[40];
    std::snprintf(voiceName,sizeof(voiceName),"@video:%p",static_cast<void*>(&player));
    s.audioName=voiceName;
    players[&player]=std::move(s);
    if (vm->trace) vm->trace("media open "+players[&player].file+" "+std::to_string(players[&player].duration)+" s");
    return true;
}

bool Media::decodeAudio(State& s) {
    pv::watchdog::Scope audioDecodeScope("media/audio-decode");
    s.audioDecoded=true;
    if (!s.open || s.file.empty()) return false;
#ifdef __vita__
    // R070: parsing the MP4 and reading every audio sample over the memory card took
    // ~1.9 s on the console in a single frame. When a re-encoded override file is used
    // (always on Vita), prepare the ADTS track in a background thread; Media::tick polls
    // the job and starts the voice when it is ready.
    if (!s.overridePath.empty()) {
        auto* job=new MediaAudioJob;
        job->path=s.overridePath;
        job->duration=s.duration;
        if (startMediaAudioJob(job)) { s.audioJob=job; return true; }
        MediaAudioJob::release(job);
        if (vm && vm->trace) vm->trace("video audio job thread failed "+s.file);
    }
#endif
    MovieSource src;
    if (!s.overridePath.empty()) {
        src.local=std::make_shared<pv::video::FileSource>();
        if (!src.local->open(s.overridePath)) {
            if (vm && vm->trace) vm->trace("video audio decode failed "+s.file+" unreadable override");
            s.audioFailed=true;
            return false;
        }
    } else {
        const Pak* pak=mount.pak();
        if (!pak || !pak->find(s.file,src.file)) { s.audioFailed=true; return false; }
        src.pak=pak;
    }
    AudioTrackData track;
    std::string error;
    const AudioPrep prep=prepareAudioTrack(src.input(),s.duration,track,error,nullptr);
    if (prep==AudioPrep::NoAudio) return false;       // movie without an audio track
    if (prep==AudioPrep::Failed) {
        if (vm && vm->trace) vm->trace((error.empty() ? "video audio demux failed" : error)+" "+s.file);
        s.audioFailed=true;
        return false;
    }
#ifdef __vita__
    // R064: keep the compressed ADTS stream (hundreds of KB) and decode it through the
    // mixer's 2 s ring buffer instead of materializing the full PCM track.
    s.audioAdts=std::move(track.adts);
    s.audioChannels=track.channels;
    s.audioFrames=track.frames;
    if (vm && vm->trace) vm->trace("video audio stream "+s.file+" "+std::to_string(track.frames));
    return true;
#else
    auto data=std::make_shared<pv::audio::Decoded>();
    if (!pv::audio::decodeAacAdts(track.adts->data(),track.adts->size(),track.channels,
                                  track.sampleRate,track.config,0,track.frames,*data)) {
        if (vm && vm->trace) vm->trace("video audio decode failed "+s.file);
        s.audioFailed=true;
        return false;
    }
    s.audio=std::move(data);
    return true;
#endif
}
void Media::pollAudioJob(State& s) {
    if (!s.audioJob || !s.audioJob->done.load(std::memory_order_acquire)) return;
    MediaAudioJob* job=s.audioJob;
    s.audioJob=nullptr;
    if (job->cancel.load(std::memory_order_relaxed)) { MediaAudioJob::release(job); return; }
    if (job->ok) {
        s.audioAdts=std::move(job->adts);
        s.audioChannels=job->channels;
        s.audioFrames=job->frames;
        if (vm && vm->trace) vm->trace("video audio stream "+s.file+" "+
                                       std::to_string(s.audioFrames)+" prep "+
                                       std::to_string(job->prepMs)+" ms");
    } else if (!job->noAudio) {
        s.audioFailed=true;
        if (vm && vm->trace) vm->trace((job->error.empty() ? "video audio demux failed" : job->error)+" "+s.file);
    }
    MediaAudioJob::release(job);
}

void Media::startAudioVoice(State& s,bool announce) {
#ifdef __vita__
    if (s.audioAdts) {
        const std::size_t total=std::size_t(s.audioFrames);
        if (total==0) return;
        auto stream=pv::audio::openStreamMemory(s.audioAdts,s.audioChannels,s.audioFrames,0);
        if (!stream) return;
        std::size_t start=0;
        if (s.time>0.0) {
            const double scaled=s.time*48000.0;
            start=scaled>=double(total) ? total : std::size_t(scaled);
        }
        s.audioStream=stream;
        pv::audio::mixer().playStream(std::move(stream),pv::audio::Category::SE,1.0f,s.loop,
                                      s.audioName,s.audioName,start);
        s.audioPlaying=true;
        s.audioSync=0.0;
        if (announce && vm && vm->trace)
            vm->trace("video audio play "+s.file+" "+std::to_string(total)+" stream");
        return;
    }
#endif
    if (!s.open || !s.audio || s.audio->frames()==0) return;
    const std::size_t total=s.audio->frames();
    std::size_t start=0;
    if (s.time>0.0) {
        const double scaled=s.time*48000.0;
        start=scaled>=double(total) ? total : std::size_t(scaled);
    }
    pv::audio::mixer().play(s.audio,pv::audio::Category::SE,1.0f,s.loop,0.0,s.audioName,s.audioName,start);
    s.audioPlaying=true;
    s.audioSync=0.0;
    if (announce && vm && vm->trace)
        vm->trace("video audio play "+s.file+" "+std::to_string(total));
}

void Media::stopAudioVoice(State& s) {
    if (!s.audioPlaying) return;
    pv::audio::mixer().stopNamed(s.audioName,0.0);
    s.audioPlaying=false;
    s.audioStream.reset();
    if (vm && vm->trace) vm->trace("video audio stop "+s.file);
}

bool Media::ensureDecoder(State& s) {
    pv::watchdog::Scope decoderScope("video/open");
    s.drawnAt=pv::gfx::frameSerial();
    if (s.decoder) return s.decoder->isOpen();
    if (s.decodeFailed || !s.open || s.file.empty()) return false;
    // R063: do not destroy other players' parsed decoders here; the Vita decoder keeps a
    // single hardware context globally (gCurrent) and evicts it lazily on a real clip
    // change, reusing the retained buffer when only the same clip is drawn again.
    auto source=std::make_shared<MovieSource>();
    if (!s.overridePath.empty()) {
        source->local=std::make_shared<pv::video::FileSource>();
        if (!source->local->open(s.overridePath)) {
            if (vm && vm->trace) vm->trace("media decode open failed "+s.file+" unreadable override");
            s.decodeFailed=true;
            return false;
        }
    } else {
        const Pak* pak=mount.pak();
        if (!pak || !pak->find(s.file,source->file)) { s.decodeFailed=true; return false; }
        source->pak=pak;
    }
    auto decoder=pv::video::createDecoder();
    if (!decoder) { s.decodeFailed=true; return false; }
    pv::video::Input input=source->input();
    // UI widgets are drawn on the 960x540 canvas; smaller output keeps conversion cheap.
    if (!decoder->open(input,960,540)) {
        if (vm && vm->trace) vm->trace("media decode open failed "+s.file+" "+decoder->error());
        s.decodeFailed=true;
        return false;
    }
    s.videoW=int(decoder->videoWidth());
    s.videoH=int(decoder->videoHeight());
    s.source=std::move(source);
    s.decoder=std::move(decoder);
    return true;
}
bool Media::active() const {
    for (const auto& [player,s]:players)
        if (s.playing) return true;
    return false;
}
Instance* Media::texturePlayer(int mediaTextureObject) {
    if (!vm || mediaTextureObject<0 || std::size_t(mediaTextureObject)>=vm->objects.all.size()) return nullptr;
    const Objects& o=vm->objects;
    if (o.all[std::size_t(mediaTextureObject)].cls!="MediaTexture") return nullptr;
    const Value* mp=o.property(mediaTextureObject,"MediaPlayer");
    if (!mp) return nullptr;
    Value ref=*mp;
    int player=ref.object;
    if (player<0 && !ref.s.empty() && ref.s!="None" && ref.s.compare(0,6,"/Game/")==0)
        player=vm->resolve(ref);
    if (player<0) return nullptr;
    return vm->wrap(player);
}
bool Media::textureFrame(int mediaTextureObject,const Byte*& rgba,int& width,int& height) {
    pv::watchdog::Scope decodeScope("video/decode");
    Instance* player=texturePlayer(mediaTextureObject);
    if (!player) return false;
    auto it=players.find(player);
    if (it==players.end() || !it->second.open) return false;
    State& s=it->second;
    if (!ensureDecoder(s)) return false;
    // R074: on Vita the decoder runs in its own thread; the requested frame is only picked
    // from already-decoded buffers and may be absent for the first frames after opening.
    s.decoder->setLoop(s.loop);
    if (!s.decoder->frame(s.time)) return false;
    std::uint32_t stride=0;
    const Byte* pixels=s.decoder->framePixels(&stride);
    const int w=int(s.decoder->width()), h=int(s.decoder->height());
    if (!w || !h || !pixels || stride!=std::uint32_t(w)*4u) return false;
    if (s.videoW<=0 || s.videoH<=0) {
        s.videoW=int(s.decoder->videoWidth());
        s.videoH=int(s.decoder->videoHeight());
    }
    rgba=pixels;
    width=w;
    height=h;
    return true;
}
bool Media::textureSize(int mediaTextureObject,int& width,int& height) {
    Instance* player=texturePlayer(mediaTextureObject);
    if (!player) return false;
    auto it=players.find(player);
    if (it==players.end() || !it->second.open) return false;
    State& s=it->second;
    if (s.videoW<=0 || s.videoH<=0) {
        if (!ensureDecoder(s)) return false;
        s.videoW=int(s.decoder->videoWidth());
        s.videoH=int(s.decoder->videoHeight());
    }
    if (s.videoW<=0 || s.videoH<=0) return false;
    width=s.videoW;
    height=s.videoH;
    return true;
}
// BCS_ChobiCommand_{PlayMovie,PreloadMovie,StopMovie,PauseMovie} (R035 comic video).
// The command's Movie is a CBS_AssetSource path to a BCS_FamAnimationDataAsset whose
// FamAnimationData.MediaSource is the FileMediaSource; the player and texture are the
// BCS_ChobiSettings ComicMediaPlayer/ComicMediaTexture (MP_Comic_Movie / MT_Comic_Movie).
// PlayMovie opens the movie at time 0, starts it (sound goes through the mixer with the
// MediaPlayer) and decodes the first frame before returning, so the ChangeComicImage
// right after it switches to an already valid frame.
double Media::skillMovie(Machine& machine,int command,
                         const std::map<std::string,std::string>& settings) {
    Media* media=Media::find(machine);
    if (!media) return 0.0;
    const Objects& o=machine.objects;
    auto resolvePath=[&](const std::string& path)->int {
        if (path.empty() || path.compare(0,6,"/Game/")!=0) return -1;
        Value ref;
        ref.s=path;
        return machine.resolve(ref);
    };
    const Value* movie=o.property(command,"Movie");
    const Value* moviePath=movie ? movie->field("Path") : nullptr;
    if (!moviePath || moviePath->s.empty()) {
        if (machine.trace) machine.trace("media skill no movie");
        return 0.0;
    }
    const int sourceObj=resolvePath(moviePath->s);
    if (sourceObj<0) {
        if (machine.trace) machine.trace("media skill movie not found "+moviePath->s);
        return 0.0;
    }
    // The player of WB_MainGame_RunSkill: CDO property MediaPlayer of the widget class from
    // BCS_ChobiSettings.SkillEffectWidgetClass, else the sibling MP_MainGame_Runskill package.
    int playerObj=-1;
    auto setting=settings.find("SkillEffectWidgetClass");
    if (setting!=settings.end() && !setting->second.empty()) {
        const int clsObj=resolvePath(setting->second);
        if (clsObj>=0) {
            const std::string& pkg=o.all[std::size_t(clsObj)].package;
            const std::string cname=o.all[std::size_t(clsObj)].name;
            const int cdo=o.find(pkg,"Default__"+cname);
            if (cdo>=0) if (const Value* mp=o.property(cdo,"MediaPlayer")) {
                if (mp->object>=0) playerObj=mp->object;
                else if (!mp->s.empty()) playerObj=machine.resolve(*mp);
            }
            if (playerObj<0) {
                const auto slash=pkg.rfind('/');
                if (slash!=std::string::npos) {
                    Value ref;
                    ref.s=pkg.substr(0,slash+1)+"MP_MainGame_Runskill.MP_MainGame_Runskill";
                    playerObj=machine.resolve(ref);
                }
            }
        }
    }
    if (playerObj<0) {
        if (machine.trace) machine.trace("media skill no player");
        return 0.0;
    }
    Instance* player=machine.wrap(playerObj);
    if (!player) return 0.0;
    Value src;
    src.kind=Kind::object;
    src.object=sourceObj;
    if (!media->open(*player,src)) {
        if (machine.trace) machine.trace("media skill open failed");
        return 0.0;
    }
    auto it=media->players.find(player);
    if (it==media->players.end() || !it->second.open) return 0.0;
    State& s=it->second;
    s.playing=true;
    s.time=0.0;
    s.loop=false;
    if (machine.trace) machine.trace("media skill play "+s.file+" "+std::to_string(s.duration)+" s");
    return s.duration;
}
namespace {
int comicPlayerFromSettings(const Machine& machine,const std::map<std::string,std::string>& settings) {
    const Objects& o=machine.objects;
    auto resolvePath=[&](const std::string& path)->int {
        if (path.empty()) return -1;
        Value ref;
        ref.s=path;
        return const_cast<Machine&>(machine).resolve(ref);
    };
    auto setting=[&](const char* key)->std::string {
        auto it=settings.find(key);
        return it==settings.end() ? std::string() : it->second;
    };
    int playerObj=resolvePath(setting("ComicMediaPlayer"));
    const int textureObj=resolvePath(setting("ComicMediaTexture"));
    if (playerObj<0 && textureObj>=0) {
        const Value* mp=o.property(textureObj,"MediaPlayer");
        if (mp) {
            if (mp->object>=0) playerObj=mp->object;
            else if (!mp->s.empty()) playerObj=resolvePath(mp->s);
        }
    }
    return playerObj;
}
}
double Media::comicMovieTime(Machine& machine,const std::map<std::string,std::string>& settings) {
    Media* media=Media::find(machine);
    if (!media) return 0.0;
    const int playerObj=comicPlayerFromSettings(machine,settings);
    Instance* player=playerObj>=0 ? machine.wrap(playerObj) : nullptr;
    if (!player) return 0.0;
    auto it=media->players.find(player);
    return it!=media->players.end() && it->second.open ? it->second.time : 0.0;
}
int Media::comicTextureObject(Machine& machine,const std::map<std::string,std::string>& settings) {
    auto it=settings.find("ComicMediaTexture");
    if (it==settings.end() || it->second.empty()) return -1;
    Value ref;
    ref.s=it->second;
    return machine.resolve(ref);
}
double Media::playFullscreen(Machine& machine,int sourceObject,
                             const std::map<std::string,std::string>& settings) {
    Media* media=Media::find(machine);
    if (!media || sourceObject<0) return 0.0;
    const int playerObj=comicPlayerFromSettings(machine,settings);
    if (playerObj<0) {
        if (machine.trace) machine.trace("media fullscreen no player");
        return 0.0;
    }
    Instance* player=machine.wrap(playerObj);
    if (!player) return 0.0;
    Value src;
    src.kind=Kind::object;
    src.object=sourceObject;
    if (!media->open(*player,src)) {
        if (machine.trace) machine.trace("media fullscreen open failed");
        return 0.0;
    }
    auto it=media->players.find(player);
    if (it==media->players.end() || !it->second.open) return 0.0;
    State& s=it->second;
    s.playing=true;
    s.time=0;
    s.loop=false;
    if (media->ensureDecoder(s)) s.decoder->frame(0.0);
    else if (machine.trace) machine.trace("media fullscreen decode failed "+s.file);
    if (machine.trace) machine.trace("media fullscreen play "+s.file+" "+std::to_string(s.duration)+" s");
    return s.duration;
}
double Media::fullscreenRemaining(Machine& machine,
                                  const std::map<std::string,std::string>& settings) {
    Media* media=Media::find(machine);
    if (!media) return 0.0;
    const int playerObj=comicPlayerFromSettings(machine,settings);
    Instance* player=playerObj>=0 ? machine.wrap(playerObj) : nullptr;
    if (!player) return 0.0;
    auto it=media->players.find(player);
    if (it==media->players.end() || !it->second.open || !it->second.playing) return 0.0;
    return std::max(0.0,it->second.duration-it->second.time);
}
void Media::stopFullscreen(Machine& machine,
                           const std::map<std::string,std::string>& settings) {
    Media* media=Media::find(machine);
    if (!media) return;
    const int playerObj=comicPlayerFromSettings(machine,settings);
    Instance* player=playerObj>=0 ? machine.wrap(playerObj) : nullptr;
    if (!player) return;
    auto it=media->players.find(player);
    if (it==media->players.end() || !it->second.open) return;
    media->stopAudioVoice(it->second);
    cancelAudioJob(it->second);
    it->second.playing=false;
    it->second.time=0;
    if (machine.trace) machine.trace("media fullscreen stop "+it->second.file);
}
bool Media::chobiCommand(Machine& machine,const std::string& cls,int command,
                         const std::map<std::string,std::string>& settings) {
    if (cls!="BCS_ChobiCommand_PlayMovie" && cls!="BCS_ChobiCommand_PreloadMovie" &&
        cls!="BCS_ChobiCommand_StopMovie" && cls!="BCS_ChobiCommand_PauseMovie") return false;
    Media* media=Media::find(machine);
    if (!media) return false;
    const Objects& o=machine.objects;
    auto setting=[&](const char* key)->std::string {
        auto it=settings.find(key);
        return it==settings.end() ? std::string() : it->second;
    };
    auto resolvePath=[&](const std::string& path)->int {
        if (path.empty()) return -1;
        if (path.compare(0,6,"/Game/")!=0) return -1;
        Value ref;
        ref.s=path;
        return machine.resolve(ref);
    };
    auto objectOfValue=[&](const Value& v)->int {
        if (v.object>=0) return v.object;
        if (v.instance && v.instance->object>=0) return v.instance->object;
        return resolvePath(v.s);
    };
    int playerObj=resolvePath(setting("ComicMediaPlayer"));
    const int textureObj=resolvePath(setting("ComicMediaTexture"));
    if (playerObj<0 && textureObj>=0) {
        const Value* mp=o.property(textureObj,"MediaPlayer");
        if (mp) playerObj=objectOfValue(*mp);
    }
    if (playerObj<0) {
        if (machine.trace) machine.trace("media comic no player");
        return true;
    }
    Instance* player=machine.wrap(playerObj);
    if (!player) return true;
    if (cls=="BCS_ChobiCommand_PauseMovie") {
        auto it=media->players.find(player);
        if (it!=media->players.end()) {
            media->stopAudioVoice(it->second);
            it->second.playing=false;
        }
        if (machine.trace) machine.trace("media comic pause");
        return true;
    }
    if (cls=="BCS_ChobiCommand_StopMovie") {
        auto it=media->players.find(player);
        if (it!=media->players.end() && it->second.open) {
            media->stopAudioVoice(it->second);
            cancelAudioJob(it->second);
            it->second.playing=false;
            it->second.time=0;
            it->second.decoder.reset();
            it->second.source.reset();
        }
        if (machine.trace) machine.trace("media comic stop");
        return true;
    }
    // PlayMovie / PreloadMovie: Movie property is a struct with Path (CBS_AssetSource_Asset).
    const Value* movie=o.property(command,"Movie");
    const Value* moviePath=movie ? movie->field("Path") : nullptr;
    if (!moviePath || moviePath->s.empty()) {
        if (machine.trace) machine.trace("media comic no movie");
        return true;
    }
    const int assetObj=resolvePath(moviePath->s);
    const Value* data=assetObj>=0 ? o.property(assetObj,"FamAnimationData") : nullptr;
    if (!data) {
        if (machine.trace) machine.trace("media comic no animation data");
        return true;
    }
    int sourceObj=-1;
    std::string sourcePath;
    if (const Value* src=data->field("MediaSource")) {
        if (src->object>=0) sourceObj=src->object;
        else if (src->instance && src->instance->object>=0) sourceObj=src->instance->object;
        else sourcePath=src->s;
    }
    int loopOpt=0, playOnOpenOpt=0;
    if (const Value* opts=data->field("MediaPlayerOptions")) {
        if (const Value* l=opts->field("Loop")) loopOpt=int(integer(*l));
        if (const Value* p=opts->field("PlayOnOpen")) playOnOpenOpt=int(integer(*p));
    }
    if (sourceObj<0) sourceObj=resolvePath(sourcePath);
    if (sourceObj<0) {
        if (machine.trace) machine.trace("media comic no media source");
        return true;
    }
    Value srcValue;
    srcValue.kind=Kind::object;
    srcValue.object=sourceObj;
    if (!media->open(*player,srcValue)) {
        if (machine.trace) machine.trace("media comic open failed");
        return true;
    }
    auto it=media->players.find(player);
    if (it==media->players.end()) return true;
    State& s=it->second;
    if (loopOpt==1) s.loop=true;
    else if (loopOpt==2) s.loop=false;
    if (playOnOpenOpt==2) s.playing=false;
    if (cls=="BCS_ChobiCommand_PreloadMovie") {
        // R062: parsing the container is enough for a preload; the hardware decoder is
        // created on the first frame actually drawn or played.
        s.playing=false;
        s.announce=false;
        if (machine.trace) machine.trace("media comic preload "+s.file);
        return true;
    }
    s.playing=s.open;
    s.time=0;
    if (media->ensureDecoder(s)) s.decoder->frame(0.0);
    else if (machine.trace) machine.trace("media comic decode failed "+s.file);
    if (machine.trace) machine.trace("media comic play "+s.file+" "+std::to_string(s.duration)+" s");
    return true;
}
void Media::tick(double dt) {
    pv::watchdog::Scope mediaScope("media/tick");
    bool redraw=false;
    constexpr std::uint64_t kUnseen=60;
    const std::uint64_t screenFrame=pv::gfx::frameSerial();
    for (auto& [player,s]:players) {
        // R093: a movie nobody draws gives its decoder back, 6 MB of video memory and a thread.
        // Players of closed windows kept theirs to the end, and the movies of the skills had none.
        if (s.decoder && screenFrame>s.drawnAt+kUnseen) {
            s.decoder.reset();
            s.source.reset();
            if (vm && vm->trace) vm->trace("media unseen "+s.file);
        }
        if (s.announce) {
            s.announce=false;
            auto it=player->values.find("OnMediaOpened");
            if (it!=player->values.end()) { Value url=makeString("./"+s.file); const Value d=it->second; vm->broadcast(d,{&url}); }
        }
        if (!s.playing) {
            cancelAudioJob(s);
            stopAudioVoice(s);
            continue;
        }
        pollAudioJob(s);
        if (!s.audioDecoded && !s.audioFailed) decodeAudio(s);
        s.time+=dt;
        redraw=true;                        // the next decoded video frame must be drawn (R053)
        if (s.time<s.duration) {
            if (!s.audioPlaying && (s.audio || s.audioAdts)) startAudioVoice(s,true);
            if (s.audioPlaying && (s.audio || s.audioStream) && !pv::audio::audioOff()) {
                s.audioSync+=dt;
                if (s.audioSync>=0.25) {
                    s.audioSync=0.0;
                    const std::size_t total=s.audio ? s.audio->frames()
                        : (s.audioStream ? std::size_t(s.audioStream->frames()) : 0);
                    std::size_t target=s.time>0.0 ? std::size_t(s.time*48000.0) : 0;
                    if (total) target%=total;
                    const double played=pv::audio::mixer().voicePosition(s.audioName);
                    if (played>0) {
                        const std::size_t pos=total ? std::size_t(played)%total : 0;
                        std::size_t diff=pos>target ? pos-target : target-pos;
                        if (total) diff=std::min(diff,total-diff);
#ifdef __vita__
                        // Restarting a stream rescans its ADTS data and drops the ring: with an
                        // uneven frame rate a 32 ms limit restarted the sound again and again.
                        constexpr std::size_t kMaxDrift=7200;    // 150 ms
#else
                        constexpr std::size_t kMaxDrift=1536;    // 32 ms, tighter than a 24 fps frame
#endif
                        if (diff>kMaxDrift) {
                            pv::audio::mixer().stopNamed(s.audioName,0.0);
                            s.audioPlaying=false;
                            startAudioVoice(s,false);
                        }
                    }
                }
            }
            continue;
        }
        if (s.loop) {
            if (s.duration>0.0) {
                s.time=std::fmod(s.time,s.duration);
                if (s.time<0.0) s.time=0.0;
            } else s.time=0.0;
            if (!s.audioPlaying && (s.audio || s.audioAdts)) startAudioVoice(s,true);
            continue;
        }
        stopAudioVoice(s);
        cancelAudioJob(s);
        s.playing=false;
        s.time=s.duration;
        s.audio.reset();
        s.audioStream.reset();
        s.audioAdts.reset();
        s.audioDecoded=false;
        s.decoder.reset();
        s.source.reset();
        auto it=player->values.find("OnEndReached");
        if (it!=player->values.end()) vm->broadcast(it->second);
    }
    // Game::update redraws when the VM call counter advanced beyond the tick itself; a
    // playing media frame advances without a script call, so count it as a change.
    if (redraw && vm) ++vm->calls;
}
}

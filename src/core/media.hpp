#pragma once
#include "core/audio.hpp"
#include "core/vm.hpp"
#include "core/video.hpp"
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

// MediaPlayer natives (R022, R035). A player opened on a FileMediaSource of the PAK runs
// for the movie's duration and then broadcasts OnEndReached. On Windows the current frame
// is decoded on demand through pv::video::Decoder for MediaTexture widgets and GetWidth/Height.
namespace pv::vm {
// R070: background preparation of a movie's compressed ADTS audio track on PS Vita
// (mp4 parse + audio sample reads over the memory card used to stall a frame for ~2 s).
struct MediaAudioJob {
    // Two owners, the player and the worker thread: an explicit atomic count, because the
    // counters of shared_ptr are not atomic in the static Vita link (R078).
    std::atomic<int> owners{1};
    static void release(MediaAudioJob*& job) {
        if (job && job->owners.fetch_sub(1)==1) delete job;
        job=nullptr;
    }
    std::string path;                                      // override file on ux0
    double duration = 0;
    std::shared_ptr<std::vector<std::uint8_t>> adts;
    int channels = 0;
    std::uint64_t frames = 0;
    bool ok = false, noAudio = false;
    std::string error;
    long long prepMs = 0;
    std::atomic<bool> done{false};
    std::atomic<bool> cancel{false};
};
class Media {
public:
    explicit Media(pv::io::Mount& m) : mount(m) {}
    ~Media();
    void attach(Machine& machine);
    void tick(double dt);
    void mark(Marker& m);                                // collect.cpp
    struct State {
        std::string file;
        double duration=0, time=0;
        bool open=false, playing=false, loop=false;
        bool announce=false;                             // OnMediaOpened due on the next tick
        bool decodeFailed=false;
        std::string overridePath;                        // R037 re-encoded file in overrideDir (empty = PAK)
        std::shared_ptr<void> source;                    // context of the decoder Input callback
        std::unique_ptr<pv::video::Decoder> decoder;
        std::uint64_t drawnAt=0;                         // frame of the screen that showed it last
        int videoW=0, videoH=0;                          // movie aperture size
        std::shared_ptr<pv::audio::Decoded> audio;       // decoded AAC track, 48 kHz stereo s16
        std::shared_ptr<pv::audio::Stream> audioStream;  // R064: Vita streaming movie audio
        std::shared_ptr<std::vector<std::uint8_t>> audioAdts;   // compressed ADTS for restarts
        int audioChannels=0;
        std::uint64_t audioFrames=0;
        bool audioDecoded=false, audioFailed=false, audioPlaying=false;
        std::string audioName;                           // unique mixer voice name
        double audioSync=0;                              // seconds since last drift check
        MediaAudioJob* audioJob=nullptr;                 // R070: Vita background prep
    };
    std::map<Instance*,State> players;
    // Current RGBA frame of a MediaTexture's MediaPlayer (limited to <=1280x720).
    bool textureFrame(int mediaTextureObject,const Byte*& rgba,int& width,int& height);
    // True while any MediaPlayer is playing: the UI must repaint even when no script calls
    // happen (the single hardware decoder is fed only by drawing the MediaTexture).
    bool active() const;
    // Movie size for MediaTexture.GetWidth/GetHeight (0 when the player has no source).
    bool textureSize(int mediaTextureObject,int& width,int& height);
    // ChobiScript movie commands (BCS_ChobiCommand_PlayMovie/PreloadMovie/StopMovie/PauseMovie):
    // opens the Movie asset's MediaSource in BCS_ChobiSettings.ComicMediaPlayer and plays it.
    // Returns true when the command class was handled (call from Chobi::step at the skip site).
    static bool chobiCommand(Machine& machine,const std::string& cls,int command,
                             const std::map<std::string,std::string>& settings);
    // BCS_ChobiCommand_PlaySkillMovie (x64 0x144D82220): Movie is a FileMediaSource asset; it
    // plays on the SkillEffect widget's MediaPlayer (MP_MainGame_Runskill). Returns the movie
    // duration in seconds (0 when it could not be opened) so the script can wait for its end.
    static double skillMovie(Machine& machine,int command,
                             const std::map<std::string,std::string>& settings);
    // BCS_ChobiCommand_PlayFullscreenMovie / WaitFullscreenMovie / HideFullscreenMovie:
    // FileMediaSource Movie opened on the comic MediaPlayer/MediaTexture (BCS_ChobiFullscreenMovie
    // Subsystem creates its own player+texture; the engine reuses the comic pair). Returns the
    // duration in seconds (0 when it could not be opened); remaining() is 0 when the movie ended
    // or was never opened.
    static double playFullscreen(Machine& machine,int sourceObject,
                                 const std::map<std::string,std::string>& settings);
    static double fullscreenRemaining(Machine& machine,
                                      const std::map<std::string,std::string>& settings);
    static void stopFullscreen(Machine& machine,
                               const std::map<std::string,std::string>& settings);
    static int comicTextureObject(Machine& machine,
                                  const std::map<std::string,std::string>& settings);
    // Current playback time of the comic MediaPlayer (seconds; 0 when not opened).
    static double comicMovieTime(Machine& machine,
                                 const std::map<std::string,std::string>& settings);
    static Media* find(Machine& machine);
private:
    pv::io::Mount& mount;
    Machine* vm=nullptr;
    bool open(Instance& player,const Value& source);
    bool ensureDecoder(State& state);
    bool decodeAudio(State& state);
    void pollAudioJob(State& state);
    void startAudioVoice(State& state,bool announce);
    void stopAudioVoice(State& state);
    Instance* texturePlayer(int mediaTextureObject);
};
}

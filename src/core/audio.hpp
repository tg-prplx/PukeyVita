// Audio of the engine (R038, DECISIONS 99): 48 kHz stereo mixer, manifest of re-encoded
// sounds (AAC-LC ADTS for BGM/Voice, IMA ADPCM WAV for SE/ME), IMA ADPCM WAV decoder and a
// platform AAC decoder interface. No platform calls here.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace pv::io {
class Objects;
struct Value;
}
namespace pv::vm {
class Machine;
}

#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#endif

namespace pv::audio {

#ifdef __vita__
// R077: in the static Vita link libstdc++ sees no pthreads and std::recursive_mutex is a
// no-op: the mixer/output thread raced with the main thread on active voices (null stream
// after vector reallocation). Recursive spinlock with a kernel delay when contended.
// R078: shared_ptr counters are not atomic there either, so the output thread never copies or
// releases a voice: mix() only marks it finished and the main thread frees it in collect().
class MixerMutex {
public:
    void lock() {
        const int self = sceKernelGetThreadId();
        for (;;) {
            int cur = owner_.load(std::memory_order_relaxed);
            if (cur == self) {
                // RMW validation: a stale self from an earlier lock must not be mistaken
                // for current ownership.
                if (owner_.compare_exchange_strong(cur, self, std::memory_order_relaxed))
                    { ++depth_; return; }
                continue;
            }
            if (cur == 0) {
                if (owner_.compare_exchange_strong(cur, self, std::memory_order_acquire))
                    { depth_ = 1; return; }
                continue;
            }
            sceKernelDelayThread(50);
        }
    }
    void unlock() {
        if (--depth_ == 0) owner_.store(0, std::memory_order_release);
    }
private:
    std::atomic<int> owner_{0};   // SceUID of the owning thread, 0 = free
    int depth_ = 0;               // touched only by the owner
};
#else
using MixerMutex = std::recursive_mutex;
#endif

constexpr int kRate = 48000;

enum class Category { BGM = 0, SE = 1, Voice = 2, ME = 3 };
// Parameters of a playing SoundCue (AudioComponent.SetIntParameter/SetFloatParameter, R038).
struct CueParams {
    std::unordered_map<std::string, int> ints;
    std::unordered_map<std::string, float> floats;
    std::unordered_map<std::string, bool> bools;
};
struct CueSelection {
    std::string asset;      // manifest key of the selected SoundWave
    float volume = 1.0f;    // SoundNodeModulator/Mixer volume multiplier
    bool loop = false;      // SoundNodeWavePlayer.bLooping / SoundNodeLooping
    double delay = 0.0;     // SoundNodeDelay, seconds
};

struct ManifestEntry {
    std::string path, file;
    int channels = 0;
    std::uint64_t samples = 0;   // frames at 48 kHz
    int delay = 0;               // AAC encoder delay frames to drop
    Category category = Category::SE;
};

struct Decoded {
    int channels = 0;
    int rate = kRate;
    std::vector<std::int16_t> pcm;   // interleaved s16 at 48 kHz
    std::size_t frames() const { return channels > 0 ? pcm.size() / std::size_t(channels) : 0; }
};

// IMA ADPCM WAV (format 0x11, 48 kHz, mono/stereo). expectedSamples > 0 trims/pads frames.
bool decodeWav(const std::string& file, Decoded& out, std::uint64_t expectedSamples = 0);
bool decodeWavBytes(const std::uint8_t* data, std::size_t size, Decoded& out,
                    std::uint64_t expectedSamples = 0);

// Platform AAC-LC ADTS decoder (Media Foundation on Windows, sceAudiodec on PS Vita):
// drops `delay` leading frames and trims/pads to `expectedSamples`.
bool decodeAacFile(const std::string& file, int delay, std::uint64_t expectedSamples, Decoded& out);
// Same decoder over an in-memory ADTS stream (movie audio tracks, Mp4::audioAdts). `asc` is
// the AudioSpecificConfig; expectedSamples > 0 trims/pads to 48 kHz frames.
bool decodeAacAdts(const std::uint8_t* data, std::size_t size, int channels, int sampleRate,
                   const std::vector<std::uint8_t>& asc, int delay,
                   std::uint64_t expectedSamples, Decoded& out);

// Streaming PCM source for long tracks (R064, R075, Vita): ADTS frames are decoded by a
// dedicated thread into a lock-free single-producer/single-consumer ring (~1.4 s) and the
// mixer only reads; mix() never blocks on the decoder. Null on platforms without a
// streaming decoder (falls back to a whole-file decode).
class Stream {
public:
    virtual ~Stream() = default;
    virtual int channels() const = 0;
    virtual std::uint64_t frames() const = 0;   // frames per loop
    // Pulls up to `frames` interleaved s16 frames already decoded; a short return means the
    // ring ran dry (the caller keeps the duration and counts the missing frames).
    virtual std::size_t read(std::int16_t* out, std::size_t frames) = 0;
    // Repositions the source to `frame` within the loop; false keeps the current position.
    virtual bool seek(std::uint64_t frame) = 0;
    // Any thread: the decoder thread leaves on its own, so the destructor does not wait for it.
    virtual void requestStop() {}
    // Diagnostics (R075): decoder stopped and frames currently decoded in the ring.
    virtual bool failed() const { return false; }
    virtual std::size_t buffered() const { return 0; }
    virtual std::string state() const { return {}; }
};
// Opens a streaming ADTS file (BGM) / in-memory ADTS stream (movie audio). Returns null when
// streaming is unavailable or the arguments cannot be streamed.
std::shared_ptr<Stream> openStream(const std::string& file, int channels,
                                   std::uint64_t samples, int delay);
std::shared_ptr<Stream> openStreamMemory(std::shared_ptr<std::vector<std::uint8_t>> adts,
                                         int channels, std::uint64_t samples, int delay);

// Platform audio output (audio_win.cpp / audio_vita.cpp). PV_AUDIO_OFF=1 disables the device
// (mixer calls and traces still work); the output starts lazily on the first voice.
void startOutput();
bool audioOff();

// Normalizes an asset path (/Game/Bacchus/Audio/SE/ClickButton.ClickButton) to a manifest key.
std::string assetKey(const std::string& path);

class Mixer {
public:
    struct Voice {
        std::shared_ptr<Decoded> data;
        std::shared_ptr<Stream> stream;  // R064: streaming source (then data is null)
        std::int16_t streamCache[512 * 2]{};   // per-mix prefetched interleaved samples
        std::size_t streamCacheFrames = 0, streamCachePos = 0;
        bool streamWarm = false;         // first data arrived (start-up silence is not an underrun)
        bool streamStarved = false;      // current gap already counted as an underrun event
        std::size_t startPos = 0;        // pos at playback start (first 85 ms is pre-roll)
        std::size_t pos = 0;             // frames played
        float volume = 1.0f;
        bool loop = false;
        Category category = Category::SE;
        std::string name, owner;
        double fadeIn = 0.0, fadeInLeft = 0.0;
        double fadeOut = 0.0, fadeOutLeft = 0.0;
        bool stopping = false;
        bool finished = false;           // played out or stopped; released by Mixer::collect
        int layer = -1;                  // BGM layer of the voice (0 Base, 1 Event)
        std::string asset;               // manifest key (BGM position keeping, a pending sound)
        bool pending = false;            // R085: its samples are still being decoded by the loader
        float lpL = 0.0f, lpR = 0.0f;    // voice-effect low-pass state (BCS_VoiceEffectSubsystem)
    };

    Mixer();
    ~Mixer();
    void setDir(const std::string& dir);
    const std::string& dir();
    // Manifest lookup; loads <dir>/manifest.tsv once.
    const ManifestEntry* entry(const std::string& asset);
    // True when the catalog directory has a non-empty manifest (audio configured).
    bool available();
    // Full decode of an asset (SE/ME cached; BGM/Voice not cached).
    std::shared_ptr<Decoded> load(const std::string& asset, bool cache = true);
    // Finds or decodes an asset and returns decoded PCM for tests (no voice).
    bool decodeAsset(const std::string& asset, Decoded& out);

    // Voice control (thread safe). startFrame begins playback at an offset (seek/resume).
    void play(const std::shared_ptr<Decoded>& data, Category cat, float volume, bool loop,
              double fadeIn, const std::string& name, const std::string& owner,
              std::size_t startFrame = 0);
    // Streaming voice (BGM/Voice/movie audio on Vita); startFrame is applied through
    // Stream::seek, fadeIn ramps the gain like other voices.
    bool playStream(std::shared_ptr<Stream> stream, Category cat, float volume, bool loop,
                    const std::string& name, const std::string& owner,
                    std::size_t startFrame = 0, double fadeIn = 0.0);
    void playAsset(const std::string& asset, Category cat, float volume, bool loop,
                   double fadeIn, const std::string& name, const std::string& owner);
    // BGM: 2 layers (BCS_AudioSubsystem.SetBGM/ClearBGM, x64 0x144D4FA90/0x144D4D400).
    // layer 0 = Base, 1 = Event; Event has priority over Base. fadeOut < 0 uses the
    // effective layer's FadeOutTime. requester empty = null (clears any); otherwise must match.
    void setBgm(int layer, const std::string& asset, float fadeIn, float fadeOut,
                bool keepPlaybackPosition, float volumeMultiplier, const std::string& requester);
    void clearBgm(int layer, double fadeOut, const std::string& requester);
    std::string layerBgm(int layer) const;
    std::string currentBgm() const;
    bool isBgmPlaying() const;
    void setBgmPaused(bool paused);
    // ChobiScript PlayBGM/StopBGM map to the Event layer (1); kept for callers.
    void playBgm(const std::string& asset, float fadeIn, float fadeOut, float volume);
    void stopBgm(double fadeOut);
    void stopAllBgm(double fadeOut);
    void stopNamed(const std::string& name, double fadeOut);
    void stopAllNamed(double fadeOut);
    void stopOwner(const std::string& owner, double fadeOut);
    // Stops voices with the same managed Name+Owner (shared when owner is empty).
    void stopManaged(const std::string& name, const std::string& owner, double fadeOut);
    void stopAll(double fadeOut);
    // Master + category volumes (0..1). setUserVolumes takes BCS_GameUserSettings 0..100 values.
    void setMasterVolume(float volume);
    float masterVolume() const;
    void setUserVolumes(int master, int bgm, int se, int voice);
    void setCategoryVolume(Category cat, float volume);
    float categoryVolume(Category cat) const;
    void setBgmVolume(float volume, double duration);
    // Voice effect profile of BCS_VoiceEffectSubsystem (SetVoiceEffect/ClearVoiceEffect):
    // dry gain and low-pass approximation of the "Abyss" submix preset, ramped over fade seconds.
    void setVoiceEffect(const std::string& profile, double fade);
    void clearVoiceEffect(double fade);
    // Remaining seconds of the newest active Voice-category voice with this name (0 if none).
    double voiceRemaining(const std::string& name = "@voice") const;
    // Frames played by the live voice with this name, -1 when there is none.
    double voicePosition(const std::string& name) const;

    // Mixes `frames` stereo float frames (48 kHz, +-1 range).
    void mix(float* out, int frames);
    void clear();
    // Main thread: releases the voices mix() has finished (every frame and before a new one).
    void collect();

    std::vector<Voice> voices() const;
    int activeVoices() const;
    std::uint64_t decodedCount() const { return decoded.load(); }
    std::uint64_t missingCount() const { return missing.load(); }
    // R075: streaming ring starvation counters (frames kept silent after playback started).
    std::uint64_t underrunEvents() const { return underrunEvents_.load(std::memory_order_relaxed); }
    std::uint64_t underrunFrames() const { return underrunFrames_.load(std::memory_order_relaxed); }
    // Last voice/stream that starved, with its ring fill and decoder state.
    std::string lastUnderrun() const;

private:
    mutable MixerMutex mutex;
    std::string audioDir;
    bool manifestTried = false;
    std::unordered_map<std::string, ManifestEntry> manifest;
    std::unordered_map<std::string, std::shared_ptr<Decoded>> cache;
    std::vector<Voice> active;
    float categoryVolume_[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    float masterVolume_ = 1.0f;
    // BGM gain ramp for SetBGMVolume.
    float bgmGain = 1.0f;
    float bgmGainTarget = 1.0f;
    double bgmGainRate = 0.0;    // gain change per frame
    // Voice-effect preset (BCS_VoiceEffectSubsystem): dry gain target/ramp and low-pass cutoff.
    float voiceGain_ = 1.0f, voiceGainTarget_ = 1.0f;
    float voiceCutoff_ = 0.0f;
    double voiceGainRate_ = 0.0;
    struct BgmSlot {
        std::string asset;
        bool set = false;
        float fadeIn = 0.0f, fadeOut = 0.0f, volumeMultiplier = 1.0f;
        bool keepPlaybackPosition = false;
        std::string requester;
    };
    BgmSlot bgmSlots_[2];
    std::string bgmCurrentAsset_;
    int bgmCurrentLayer_ = -1;
    bool bgmPaused_ = false;
    void applyBgmTransition(double explicitFadeOut);
    void mixBlock(float* out, int frames);
    // Stops the record with the same managed name and owner; the mutex is held by the caller.
    void stopSame(const std::string& name, const std::string& owner);
    // A short sound that is not decoded yet: a pending voice and an order for the loader. False
    // when it has to be decoded at once (cached already, not a WAV, no thread).
    bool playLater(const std::string& asset, Category cat, float volume, bool loop,
                   double fadeIn, const std::string& name, const std::string& owner);
    struct Loader;
    std::unique_ptr<Loader> loader_;
    bool loaderTried_ = false;
    std::atomic<std::uint64_t> decoded{0}, missing{0};
    std::atomic<std::uint64_t> underrunEvents_{0}, underrunFrames_{0};
    mutable std::string lastUnderrun_;
};

Mixer& mixer();
Category categoryOf(const ManifestEntry& e);
Category categoryOfKey(const std::string& key);

// ---- Game glue (vm_library.cpp stubs and ChobiScript commands) ----
// Resolves a SoundWave/SoundCue value (InstancedStruct with Path, soft path, object ref) to a
// manifest key. Returns false and fills `why` when the value is null or not a sound.
// Installs the BCS_AudioDirector_MainGame stand-in ticker once per VM (adaptive Base BGM:
// battle BGM by game level / ChallengeBGMGameLevel / alcohol; clears Chobi Event layer on
// battle start). Called from soundResolve/chobiCommand; safe to call repeatedly.
void installAudioDirector(pv::vm::Machine& vm);
bool soundPath(pv::vm::Machine& vm, const pv::io::Value& v, std::string& path, std::string& why);
// A sound of the interface: an FSlateSound {ResourceObject} or a sound object; none is silent.
void uiSound(pv::vm::Machine& vm, const pv::io::Value* sound, float gain = 1.0f);
// Same with a SoundCue parameter set; returns the selected SoundWave key and the cue's
// volume multiplier/loop flag. `why` is "none" for a null sound, "cue" for an unresolved cue.
bool soundResolve(pv::vm::Machine& vm, const pv::io::Value& v, std::string& path, std::string& why,
                  const CueParams* params, float* volume, bool* loop);
// SoundCue evaluation (audio_cue.cpp): follows SoundNodeWavePlayer/Switch/Random/Modulator/
// Mixer/Concatenator/Looping/Delay/Branch; returns false and fills `why` when no wave is selected.
bool cueSelect(pv::vm::Machine& vm, int cueObject, const CueParams* params,
               CueSelection& out, std::string& why);
std::string valueOwnerKey(const pv::io::Value& v);
// Adaptive battle BGM (BCS_AudioDirector_MainGame.RefreshBGM, x64 0x144D4C420):
// looks at BCS_PlayerProgressSubsystem.CurrentGameLevel / ChallengeBGMGameLevel,
// DA_MainGameRule.GameLevelDatas[level].BattleBGMByAlcohol and the player's AlcoholCurrent.
// `setChallengeBgmLevel` mirrors BCS_PlayerProgressSubsystem.SetChallengeBGMGameLevel (0x144E12770).
bool setChallengeBgmLevel(pv::vm::Machine& vm, int level);
int challengeBgmLevel(pv::vm::Machine& vm);
bool selectBattleBgm(pv::vm::Machine& vm, std::string& path, int* levelUsed = nullptr,
                     int* alcoholUsed = nullptr);
bool refreshBattleBgm(pv::vm::Machine& vm, const pv::io::Value* params = nullptr);
// ChobiScript audio commands (PlaySE/PlayBGM/StopBGM/StopSE/SetBGMVolume/SetChallengeBGMLevel).
bool chobiCommand(pv::vm::Machine& vm, const std::string& cls, int cmd);
// Voice of a dialogue line (BCS_ChobiCommand_Dialogue): its Voice property, else the Voice asset named
// like the line's text key (Voice/EVE_000_010 <-> DA_LocalizeTextData_Event:EVE_000_010). The previous
// line's voice stops.
 void dialogueVoice(pv::vm::Machine& vm, int cmd, const std::string& textKey);
// The line of a door (R088): a voice of its own, the line of the dialogue goes on.
void approachVoice(pv::vm::Machine& vm, const pv::io::Value& sound);
// ChobiScript BCS_ChobiCommand_SetVoiceEffect / ClearVoiceEffect (BCS_VoiceEffectSubsystem).
void setVoiceEffect(const std::string& profile, double fade);
void clearVoiceEffect(double fade);
// Dialogue voice wait helpers for chobi.cpp (BCS_ChobiCommand_Dialogue / Auto mode): true while the
// line's voice is still playing, remaining seconds until the end of the voice (0 when none).
bool voicePlaying();
void silentClock(double dt);
// Asset ("Bacchus/Audio/Voice/...") of the line being spoken and its position in seconds; empty: none.
std::string voiceLine(double& seconds);
double voiceRemaining();
// Length in seconds of the voice of the line started last, 0 when it has none.
double lineLength();
}  // namespace pv::audio

// Called from chobi.cpp (declared there in the replaced audio block).
bool audioCommand(pv::vm::Machine& vm, const std::string& cls, int cmd);
namespace pv::game {
bool audioCommand(pv::vm::Machine& vm, const std::string& cls, int cmd);
}

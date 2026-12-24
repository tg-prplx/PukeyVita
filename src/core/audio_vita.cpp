// PS Vita audio backend (R038): AAC-LC ADTS through sceAudiodec and stereo 48 kHz output
// through sceAudioOut (BGM port). Compiled only on PS Vita.
#ifdef __vita__
#include "core/audio.hpp"
#include "core/threadend.hpp"
#include "core/vitalog.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <psp2/audioout.h>
#include <psp2/audiodec.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>

namespace pv::audio {
namespace {

// Called from the main thread, the audio output thread and the AAC decode threads.
void audioLog(const std::string& line) { pv::vlog::post("audio.log", line); }

std::string hexRc(int rc) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08x", static_cast<unsigned>(rc));
    return buf;
}

// ADTS frame length (header + payload), 0 if invalid.
std::size_t adtsFrameLength(const std::uint8_t* p, std::size_t left) {
    if (left < 7) return 0;
    if (p[0] != 0xFF || (p[1] & 0xF0) != 0xF0) return 0;
    const bool protectionAbsent = p[1] & 1;
    const std::size_t header = protectionAbsent ? 7 : 9;
    const std::size_t len = ((std::size_t(p[3]) & 3) << 11) | (std::size_t(p[4]) << 3) |
                            (std::size_t(p[5]) >> 5);
    if (len < header || len > left) return 0;
    return len;
}

std::atomic<int> gAacInitState{0};   // 0 = not tried, 1 = ok, -1 = failed
bool initAacLibrary() {
    int state = gAacInitState.load(std::memory_order_acquire);
    if (state != 0) return state > 0;
    static SpinLock initMutex;
    SpinGuard lk(initMutex);
    state = gAacInitState.load(std::memory_order_relaxed);
    if (state != 0) return state > 0;
    // R062: AUDIOCODEC is a loadable sysmodule like AVCDEC; a load error is not fatal
    // when it is already resident (0x805A1000 on retail), InitLibrary is the real probe.
    const int load = sceSysmoduleLoadModule(SCE_SYSMODULE_AUDIOCODEC);
    SceAudiodecInitParam param{};
    param.size = sizeof(SceAudiodecInitParam);
    param.aac.size = sizeof(SceAudiodecInitStreamParam);
    // R064: BGM layers and movie audio keep decoders alive alongside one-shot decodes.
    // R075: Voice lines now stream too; 6 covers 2 BGM (fade out + fade in) + 2 Voice + media.
    param.aac.totalStreams = 6;
    int rc = sceAudiodecInitLibrary(SCE_AUDIODEC_TYPE_AAC, &param);
    if (rc < 0) {
        param.aac.totalStreams = 4;
        rc = sceAudiodecInitLibrary(SCE_AUDIODEC_TYPE_AAC, &param);
    }
    const bool ok = rc >= 0;
    if (!ok)
        audioLog("aac init failed " + hexRc(rc) + " (module " + hexRc(load) + ")");
    else
        audioLog("aac init ok totalStreams " + std::to_string(param.aac.totalStreams) +
                 " (module " + hexRc(load) + ")");
    gAacInitState.store(ok ? 1 : -1, std::memory_order_release);
    return ok;
}

bool loadFileBytes(const std::string& path, std::vector<std::uint8_t>& out) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::setvbuf(f, nullptr, _IONBF, 0);      // whole requests to the card, not 1 KB pieces (R080)
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    if (n < 0) { std::fclose(f); return false; }
    std::fseek(f, 0, SEEK_SET);
    out.resize(std::size_t(n));
    const std::size_t got = n > 0 ? std::fread(out.data(), 1, std::size_t(n), f) : 0;
    std::fclose(f);
    out.resize(got);
    return true;
}

// R070: with ADTS (isAdts = 1) the hardware accepts up to SCE_AUDIODEC_AAC_MAX_ES_SIZE +
// 0x100 = 1792 bytes of ES per frame (still 256-byte aligned).
constexpr std::size_t kAacMaxAdtsEsSize = SCE_AUDIODEC_AAC_MAX_ES_SIZE + 0x100;
alignas(SCE_AUDIODEC_ALIGNMENT_SIZE) std::uint8_t gEs[kAacMaxAdtsEsSize];
alignas(SCE_AUDIODEC_ALIGNMENT_SIZE) std::int16_t gPcm[SCE_AUDIODEC_AAC_MAX_SAMPLES * 2];
// R075: each streaming decoder runs in its own thread, so the aligned ES/PCM scratch
// buffers are allocated per stream (Scratch below) instead of being shared.

// R070: 0x807f000d was SCE_AUDIODEC_ERROR_INVALID_SIZE from sceAudiodecCreateDecoder:
// SceAudiodecInfo.size must be the size of the AAC variant (0x14), not of the whole union
// (0x1c), and the AAC fields are inputs to CreateDecoder (ADTS flag, channels, rate).
void fillAacInfo(SceAudiodecInfo& info, unsigned channels, unsigned rate, bool adts) {
    info = SceAudiodecInfo{};
    info.size = sizeof(SceAudiodecInfoAac);
    info.aac.isAdts = adts ? 1u : 0u;
    info.aac.ch = channels;
    info.aac.samplingRate = rate;
    info.aac.isSbr = 0;
}

void fillAacCtrl(SceAudiodecCtrl& ctrl, SceAudiodecInfo& info, void* es, std::size_t esSize,
                 void* pcm, std::size_t pcmSize) {
    ctrl = SceAudiodecCtrl{};
    ctrl.size = sizeof(SceAudiodecCtrl);
    ctrl.pInfo = &info;
    ctrl.pEs = static_cast<std::uint8_t*>(es);
    ctrl.pPcm = pcm;
    ctrl.wordLength = SCE_AUDIODEC_WORD_LENGTH_16BITS;
    ctrl.maxEsSize = SceUInt32(esSize);
    ctrl.maxPcmSize = SceUInt32(pcmSize);
}

const std::uint32_t* aacRates() {
    static const std::uint32_t rates[13] = {96000, 88200, 64000, 48000, 44100, 32000,
                                            24000, 22050, 16000, 12000, 11025, 8000, 7350};
    return rates;
}

unsigned adtsChannelConfig(const std::uint8_t* p, std::size_t left, unsigned fallback) {
    if (left >= 4) {
        const unsigned cfg = ((unsigned(p[2]) & 1u) << 2) | (unsigned(p[3]) >> 6);
        if (cfg == 1) return 1;
        if (cfg == 2) return 2;
    }
    return fallback;
}

unsigned adtsSampleRate(const std::uint8_t* p, std::size_t left) {
    if (left >= 3) {
        const unsigned idx = (unsigned(p[2]) >> 2) & 0xfu;
        if (idx < 13) return aacRates()[idx];
    }
    return 48000;
}

bool decodeAdtsBytes(const std::uint8_t* bytes, std::size_t count, int channelsHint, int delay,
                     std::uint64_t expectedSamples, Decoded& out) {
    pv::watchdog::Scope aacScope("audio/aac");
    if (!initAacLibrary()) return false;
    unsigned channelsIn = channelsHint >= 1 && channelsHint <= 2 ? unsigned(channelsHint) : 2u;
    channelsIn = adtsChannelConfig(bytes, count, channelsIn);
    const unsigned rateIn = adtsSampleRate(bytes, count);
    SceAudiodecCtrl ctrl{};
    SceAudiodecInfo info{};
    fillAacInfo(info, channelsIn, rateIn, true);
    fillAacCtrl(ctrl, info, gEs, sizeof(gEs), gPcm, sizeof(gPcm));
    int rc = sceAudiodecCreateDecoder(&ctrl, SCE_AUDIODEC_TYPE_AAC);
    if (rc < 0) {
        audioLog("aac create failed " + hexRc(rc) + " info " + std::to_string(info.size) +
                 " es " + std::to_string(sizeof(gEs)) + " pcm " + std::to_string(sizeof(gPcm)) +
                 " ch " + std::to_string(channelsIn) + " rate " + std::to_string(rateIn));
        return false;
    }
    out.pcm.clear();
    out.channels = 0;
    out.rate = kRate;
    // R063: reserve the expected PCM up front (BGM tracks are tens of MB) so the vector
    // never doubles through a 1.5x temporary peak while decoding.
    int reserveChannels = channelsHint;
    if (reserveChannels < 1 || reserveChannels > 2) {
        if (count >= 4) {
            const unsigned chCfg = ((unsigned(bytes[2]) & 1u) << 2) | (unsigned(bytes[3]) >> 6);
            reserveChannels = chCfg == 1 ? 1 : chCfg == 2 ? 2 : 0;
        } else reserveChannels = 0;
    }
    if (expectedSamples > 0 && reserveChannels > 0 &&
        expectedSamples <= std::uint64_t(1u << 30) &&
        out.pcm.max_size() / std::size_t(reserveChannels) >= std::size_t(expectedSamples)) {
        out.pcm.reserve(std::size_t(expectedSamples) * std::size_t(reserveChannels));
    }
    std::size_t pos = 0;
    bool ok = true;
    while (pos + 7 <= count) {
        const std::size_t len = adtsFrameLength(bytes + pos, count - pos);
        if (len == 0) { ok = false; audioLog("aac bad adts at " + std::to_string(pos)); break; }
        if (len > sizeof(gEs)) {
            ok = false;
            audioLog("aac frame too big " + std::to_string(len));
            break;
        }
        std::memcpy(gEs, bytes + pos, len);
        ctrl.pEs = gEs;
        ctrl.inputEsSize = SceUInt32(len);
        ctrl.pPcm = gPcm;
        ctrl.outputPcmSize = 0;
        ctrl.maxPcmSize = sizeof(gPcm);
        {
            pv::watchdog::Scope decodeScope("audio/aac");
            rc = sceAudiodecDecode(&ctrl);
        }
        if (rc < 0) {
            ok = false;
            audioLog("aac decode failed " + hexRc(rc) + " frame " + std::to_string(len));
            break;
        }
        int channels = info.aac.ch > 0 ? int(info.aac.ch) : 0;
        if (channels < 1 || channels > 2) channels = channelsHint;
        if (channels < 1 || channels > 2) {
            // ADTS channel_configuration: 1 = mono, 2 = stereo.
            const unsigned chCfg = ((unsigned(bytes[pos + 2]) & 1u) << 2) | (unsigned(bytes[pos + 3]) >> 6);
            channels = chCfg == 1 ? 1 : chCfg == 2 ? 2 : 0;
        }
        if (channels < 1 || channels > 2) {
            ok = false;
            audioLog("aac bad channels " + std::to_string(channels));
            break;
        }
        if (out.channels == 0) out.channels = channels;
        const std::size_t bytesOut = ctrl.outputPcmSize;
        const std::size_t samples = bytesOut / 2;
        const std::int16_t* src = reinterpret_cast<const std::int16_t*>(gPcm);
        out.pcm.insert(out.pcm.end(), src, src + samples);
        pos += len;
    }
    sceAudiodecDeleteDecoder(&ctrl);
    if (!ok || out.channels == 0) return false;
    if (out.pcm.empty()) audioLog("aac decoded no pcm");
    const std::size_t ch = std::size_t(out.channels);
    if (delay > 0) {
        const std::size_t drop = std::min(out.pcm.size(), std::size_t(delay) * ch);
        out.pcm.erase(out.pcm.begin(), out.pcm.begin() + std::ptrdiff_t(drop));
    }
    if (expectedSamples > 0) {
        const std::size_t want = std::size_t(expectedSamples) * ch;
        if (out.pcm.size() > want) out.pcm.resize(want);
        else if (out.pcm.size() < want) out.pcm.resize(want, 0);
    }
    return !out.pcm.empty();
}

// R075: thread priorities. Vita user threads accept only 0x40.. (0x10/0x20 fail with
// SCE_KERNEL_ERROR_ILLEGAL_PRIORITY 0x80028023). 0x40 is the highest user priority
// (SCE_KERNEL_PROCESS_PRIORITY_USER_HIGH); the output and decoder threads both use it.
// The decoder yields 2 ms after every AAC frame so the output thread (same priority)
// always gets its 21 ms block even during a decode burst and a busy main thread cannot
// starve the ring (the first run at 0x50 dropped ~6 s of BGM during a 6 s level load).
constexpr int kOutThreadPriority = 0x40;
constexpr int kDecodeThreadPriority = 0x40;

// Per-stream aligned ES/PCM scratch for sceAudiodec (one decode thread per stream).
struct AacScratch {
    std::uint8_t* raw = nullptr;
    std::uint8_t* es = nullptr;
    std::int16_t* pcm = nullptr;
    static constexpr std::size_t kPcmBytes =
        SCE_AUDIODEC_AAC_MAX_SAMPLES * 2 * sizeof(std::int16_t);
    AacScratch() {
        const std::size_t align = SCE_AUDIODEC_ALIGNMENT_SIZE;
        raw = static_cast<std::uint8_t*>(
            std::malloc(kAacMaxAdtsEsSize + kPcmBytes + 2 * align));
        if (raw) {
            const std::uintptr_t base =
                (reinterpret_cast<std::uintptr_t>(raw) + align - 1) & ~(std::uintptr_t(align) - 1);
            es = reinterpret_cast<std::uint8_t*>(base);
            pcm = reinterpret_cast<std::int16_t*>(
                base + ((kAacMaxAdtsEsSize + align - 1) & ~(align - 1)));
        }
    }
    ~AacScratch() { std::free(raw); }
    AacScratch(const AacScratch&) = delete;
    AacScratch& operator=(const AacScratch&) = delete;
};

// R064/R075: streaming ADTS AAC decoder. A dedicated high-priority thread decodes frames
// into a lock-free SPSC ring (65536 frames = 1.37 s stereo, ~256 KiB); the mixer only
// reads from the ring, so mix() never runs sceAudiodec. Works over a file (BGM/Voice) or
// an in-memory ADTS stream (movie audio); loops seamlessly at the manifest length.
class AdtsStream : public Stream {
public:
    // The decode thread opens the file: fopen on the memory card costs the main thread
    // milliseconds at every BGM change and voice line.
    AdtsStream(std::string name, int channels, std::uint64_t samples, int delay)
        : name_(std::move(name)), channels_(channels), totalFrames_(samples),
          delay_(std::max(0, delay)), drop_(delay_) {
        initRing();
        fileBuf_.resize(16384);
        audioLog("audio stream open " + name_ + " samples " + std::to_string(totalFrames_.load()) +
                 " ch " + std::to_string(channels_.load()) + " delay " + std::to_string(delay_));
        startThread();
    }
    AdtsStream(std::shared_ptr<std::vector<std::uint8_t>> data, int channels,
               std::uint64_t samples, int delay)
        : mem_(std::move(data)), name_("@media"), channels_(channels), totalFrames_(samples),
          delay_(std::max(0, delay)), drop_(delay_) {
        initRing();
        static std::atomic<bool> gMediaLogged{false};
        if (!gMediaLogged.exchange(true))
            audioLog("audio stream open @media samples " + std::to_string(totalFrames_.load()) +
                     " ch " + std::to_string(channels_.load()));
        startThread();
    }
    ~AdtsStream() override {
        requestStop();
        if (thread_ >= 0) {
            sceKernelWaitThreadEnd(thread_, nullptr, nullptr);
            sceKernelDeleteThread(thread_);
            thread_ = -1;
        }
        closeDecoder();
        if (fp_) {
            std::fclose(fp_);
            fp_ = nullptr;
            if (framesDecoded_ || loops_)
                audioLog("audio stream close " + name_ + " loops " + std::to_string(loops_) +
                         " frames " + std::to_string(framesDecoded_));
        }
    }
    int channels() const override { return channels_.load(std::memory_order_relaxed); }
    std::uint64_t frames() const override { return totalFrames_.load(std::memory_order_relaxed); }
    void requestStop() override { stop_.store(true, std::memory_order_release); }
    bool failed() const override { return failed_.load(std::memory_order_relaxed); }
    std::size_t buffered() const override {
        const std::uint64_t w = ringWrite_.load(std::memory_order_acquire);
        const std::uint64_t r = ringRead_.load(std::memory_order_acquire);
        return std::size_t(w - r);
    }
    std::string state() const override {
        const std::uint64_t w = ringWrite_.load(std::memory_order_acquire);
        const std::uint64_t r = ringRead_.load(std::memory_order_acquire);
        return "w=" + std::to_string(w) + " r=" + std::to_string(r) +
               " dec=" + std::to_string(diagDecoded_.load(std::memory_order_relaxed)) +
               " out=" + std::to_string(diagOut_.load(std::memory_order_relaxed)) +
               " loops=" + std::to_string(diagLoops_.load(std::memory_order_relaxed));
    }
    bool started() const { return thread_ >= 0; }
    std::size_t read(std::int16_t* out, std::size_t frames) override;
    bool seek(std::uint64_t frame) override;

private:
    void initRing() { ring_.assign(kRingFrames * 2, 0); }
    static int threadEntry(SceSize, void* argp);
    void startThread();
    int decodeLoop();
    int nextFrame(std::uint8_t* dst, std::size_t& len);
    bool ensureDecoder();
    void closeDecoder();
    bool decodeOne();
    bool resetSource(bool countLoop);
    bool scanToFrame(std::uint64_t index, std::size_t& offset) const;
    std::size_t pushFrames(const std::int16_t* pcm, std::size_t frames, int ch);
    std::size_t pushZeros(std::size_t frames);

    std::FILE* fp_ = nullptr;
    std::vector<std::uint8_t> fileBuf_;
    std::size_t bufPos_ = 0, bufLen_ = 0;
    std::shared_ptr<std::vector<std::uint8_t>> mem_;
    std::size_t memPos_ = 0;
    std::string name_;
    std::atomic<int> channels_{2};
    std::atomic<std::uint64_t> totalFrames_{0};
    int delay_ = 0, drop_ = 0;
    std::uint64_t loopOut_ = 0, loops_ = 0, framesDecoded_ = 0, nextLogFrames_ = 480000;
    std::atomic<bool> failed_{false}, stop_{false};
    std::atomic<std::uint64_t> diagDecoded_{0}, diagOut_{0};
    std::atomic<int> diagLoops_{0};
    bool decoderOpen_ = false;
    SceAudiodecCtrl ctrl_{};
    SceAudiodecInfo info_{};
    AacScratch scratch_;
    static constexpr std::size_t kRingFrames = 65536;   // 1.37 s at 48 kHz, power of two
    static constexpr std::size_t kRingMask = kRingFrames - 1;
    static constexpr std::size_t kTargetFrames = 24576; // decoder stays ~0.5 s ahead
    std::vector<std::int16_t> ring_;   // stereo slots (2 x int16 per frame)
    std::atomic<std::uint64_t> ringWrite_{0}, ringRead_{0};
    SpinLock ctl_;                      // serializes decoder state with seek()
    SceUID thread_ = -1;
};

int AdtsStream::nextFrame(std::uint8_t* dst, std::size_t& len) {
    const std::uint8_t* p = nullptr;
    std::size_t avail = 0;
    if (mem_) {
        if (memPos_ >= mem_->size()) return 0;
        p = mem_->data() + memPos_;
        avail = mem_->size() - memPos_;
        if (avail < 7) return 0;
    } else if (fp_) {
        if (bufLen_ - bufPos_ < 7) {
            if (bufPos_ > 0) {
                std::memmove(fileBuf_.data(), fileBuf_.data() + bufPos_, bufLen_ - bufPos_);
                bufLen_ -= bufPos_;
                bufPos_ = 0;
            }
            while (bufLen_ < 7 && bufLen_ < fileBuf_.size()) {
                const std::size_t got =
                    std::fread(fileBuf_.data() + bufLen_, 1, fileBuf_.size() - bufLen_, fp_);
                if (got == 0) break;
                bufLen_ += got;
            }
        }
        if (bufLen_ - bufPos_ < 7)
            return std::ferror(fp_) ? -1 : 0;
        p = fileBuf_.data() + bufPos_;
        avail = bufLen_ - bufPos_;
    } else {
        return -1;
    }
    if (p[0] != 0xFF || (p[1] & 0xF0) != 0xF0) {
        audioLog("audio stream bad adts sync " + name_);
        return -1;
    }
    const std::size_t header = (p[1] & 1) ? 7 : 9;
    const std::size_t flen = ((std::size_t(p[3]) & 3) << 11) | (std::size_t(p[4]) << 3) |
                             (std::size_t(p[5]) >> 5);
    if (flen < header || flen > kAacMaxAdtsEsSize) {
        audioLog("audio stream bad frame length " + std::to_string(flen) + " " + name_);
        return -1;
    }
    if (avail < flen) {
        if (mem_ || flen > fileBuf_.size()) return -1;
        if (bufPos_ > 0) {
            std::memmove(fileBuf_.data(), fileBuf_.data() + bufPos_, bufLen_ - bufPos_);
            bufLen_ -= bufPos_;
            bufPos_ = 0;
        }
        while (bufLen_ < flen) {
            const std::size_t got =
                std::fread(fileBuf_.data() + bufLen_, 1, fileBuf_.size() - bufLen_, fp_);
            if (got == 0) break;
            bufLen_ += got;
        }
        if (bufLen_ < flen)
            return std::ferror(fp_) ? -1 : 0;
        p = fileBuf_.data();
    }
    std::memcpy(dst, p, flen);
    len = flen;
    if (mem_) memPos_ += flen;
    else bufPos_ += flen;
    return 1;
}

int AdtsStream::threadEntry(SceSize, void* argp) {
    pv::ThreadEnd end;
    AdtsStream* self = nullptr;
    if (!argp) return 0;
    std::memcpy(&self, argp, sizeof(self));
    return self ? self->decodeLoop() : 0;
}

void AdtsStream::startThread() {
    if (!scratch_.raw) {
        audioLog("aac scratch alloc failed " + name_);
        failed_.store(true, std::memory_order_release);
        return;
    }
    stop_.store(false, std::memory_order_release);
    void* raw = this;
    const SceUID th = sceKernelCreateThread("pv_aac", threadEntry, kDecodeThreadPriority, 0x8000, 0, 0,
                                            nullptr);
    if (th < 0) {
        audioLog("aac decode thread create failed " + hexRc(th) + " " + name_);
        failed_.store(true, std::memory_order_release);
        return;
    }
    if (sceKernelStartThread(th, sizeof(raw), &raw) < 0) {
        audioLog("aac decode thread start failed " + name_);
        sceKernelDeleteThread(th);
        failed_.store(true, std::memory_order_release);
        return;
    }
    thread_ = th;
}

int AdtsStream::decodeLoop() {
    if (!mem_ && !stop_.load(std::memory_order_acquire)) {
        SpinGuard ctl(ctl_);
        fp_ = std::fopen(name_.c_str(), "rb");
        if (fp_) std::setvbuf(fp_, nullptr, _IONBF, 0);
        if (!fp_) {
            audioLog("audio stream file missing " + name_);
            failed_.store(true, std::memory_order_release);
        }
    }
    while (!stop_.load(std::memory_order_acquire)) {
        if (failed_.load(std::memory_order_relaxed)) break;
        const std::uint64_t w = ringWrite_.load(std::memory_order_relaxed);
        const std::uint64_t r = ringRead_.load(std::memory_order_acquire);
        const std::size_t used = std::size_t(w - r);
        if (used >= kTargetFrames) {
            sceKernelDelayThread(5000);
            continue;
        }
        if (kRingFrames - used < 2048) {
            sceKernelDelayThread(2000);
            continue;
        }
        bool ok = true;
        {
            SpinGuard ctl(ctl_);
            if (stop_.load(std::memory_order_relaxed)) break;
            ok = decodeOne();
        }
        if (!ok) {
            failed_.store(true, std::memory_order_release);
            break;
        }
        // Yield so the equal-priority output thread and the main thread are not starved
        // by a decode burst (the ring covers ~0.5 s ahead at steady state).
        sceKernelDelayThread(2000);
    }
    if (!stop_.load(std::memory_order_acquire))
        audioLog("aac decode thread exited " + name_ + " failed=" +
                 std::to_string(failed_.load(std::memory_order_relaxed) ? 1 : 0) +
                 " ring=" + std::to_string(buffered()));
    return 0;
}

bool AdtsStream::ensureDecoder() {
    if (decoderOpen_) return true;
    if (!initAacLibrary()) {
        failed_.store(true, std::memory_order_release);
        return false;
    }
    const unsigned ch = channels_.load(std::memory_order_relaxed) == 1 ? 1u : 2u;
    fillAacInfo(info_, ch, kRate, true);
    fillAacCtrl(ctrl_, info_, scratch_.es, kAacMaxAdtsEsSize, scratch_.pcm, AacScratch::kPcmBytes);
    const int rc = sceAudiodecCreateDecoder(&ctrl_, SCE_AUDIODEC_TYPE_AAC);
    if (rc < 0) {
        audioLog("audio stream create decoder failed " + hexRc(rc) + " info " +
                 std::to_string(info_.size) + " es " + std::to_string(kAacMaxAdtsEsSize) +
                 " pcm " + std::to_string(AacScratch::kPcmBytes) + " ch " + std::to_string(ch) +
                 " " + name_);
        failed_.store(true, std::memory_order_release);
        return false;
    }
    static std::atomic<bool> gStreamLogged{false};
    if (!gStreamLogged.exchange(true))
        audioLog("aac stream decoder created ch " + std::to_string(ch) + " es " +
                 std::to_string(kAacMaxAdtsEsSize) + " pcm " +
                 std::to_string(AacScratch::kPcmBytes));
    decoderOpen_ = true;
    return true;
}

void AdtsStream::closeDecoder() {
    if (!decoderOpen_) return;
    sceAudiodecDeleteDecoder(&ctrl_);
    ctrl_ = SceAudiodecCtrl{};
    decoderOpen_ = false;
}

bool AdtsStream::resetSource(bool countLoop) {
    closeDecoder();
    if (mem_) {
        memPos_ = 0;
    } else if (fp_) {
        if (std::fseek(fp_, 0, SEEK_SET) != 0) {
            failed_.store(true, std::memory_order_release);
            return false;
        }
        std::clearerr(fp_);
        bufPos_ = bufLen_ = 0;
    }   // else: the decode thread has not opened the file yet and starts from its beginning
    drop_ = delay_;
    loopOut_ = 0;
    if (countLoop) {
        ++loops_;
        diagLoops_.store(int(loops_), std::memory_order_relaxed);
        if (fp_) audioLog("audio stream loop " + name_ + " #" + std::to_string(loops_));
    }
    return true;
}

std::size_t AdtsStream::pushFrames(const std::int16_t* pcm, std::size_t frames, int ch) {
    const std::uint64_t w = ringWrite_.load(std::memory_order_relaxed);
    const std::uint64_t r = ringRead_.load(std::memory_order_acquire);
    const std::size_t used = std::size_t(w - r);
    if (used >= kRingFrames) return 0;
    const std::size_t n = std::min(frames, kRingFrames - used);
    const bool mono = channels_.load(std::memory_order_relaxed) == 1;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t idx = std::size_t(w + i) & kRingMask;
        if (mono) {
            const std::int16_t s = ch >= 1 ? pcm[i * std::size_t(ch)] : 0;
            ring_[idx * 2] = s;
            ring_[idx * 2 + 1] = s;
        } else {
            const std::int16_t l = ch >= 1 ? pcm[i * std::size_t(ch)] : 0;
            const std::int16_t rr = ch >= 2 ? pcm[i * std::size_t(ch) + 1] : l;
            ring_[idx * 2] = l;
            ring_[idx * 2 + 1] = rr;
        }
    }
    ringWrite_.store(w + n, std::memory_order_release);
    return n;
}

std::size_t AdtsStream::pushZeros(std::size_t frames) {
    const std::uint64_t w = ringWrite_.load(std::memory_order_relaxed);
    const std::uint64_t r = ringRead_.load(std::memory_order_acquire);
    const std::size_t used = std::size_t(w - r);
    if (used >= kRingFrames) return 0;
    const std::size_t n = std::min(frames, kRingFrames - used);
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t idx = std::size_t(w + i) & kRingMask;
        ring_[idx * 2] = 0;
        ring_[idx * 2 + 1] = 0;
    }
    ringWrite_.store(w + n, std::memory_order_release);
    return n;
}

bool AdtsStream::decodeOne() {
    for (int guard = 0; guard < 64; ++guard) {
        if (stop_.load(std::memory_order_relaxed)) return true;
        if (failed_.load(std::memory_order_relaxed)) return false;
        const std::uint64_t total = totalFrames_.load(std::memory_order_relaxed);
        if (total > 0 && loopOut_ >= total) {
            if (!resetSource(true)) return false;
        }
        if (!ensureDecoder()) return false;
        std::size_t len = 0;
        const int st = nextFrame(scratch_.es, len);
        if (st < 0) return false;
        if (st == 0) {
            if (total == 0) {
                if (loopOut_ == 0) return false;
                totalFrames_.store(loopOut_, std::memory_order_release);
            } else if (loopOut_ < total) {
                const std::uint64_t w = ringWrite_.load(std::memory_order_relaxed);
                const std::uint64_t r = ringRead_.load(std::memory_order_acquire);
                const std::size_t freeFrames = kRingFrames - std::size_t(w - r);
                if (freeFrames > 0) {
                    const std::size_t pad = std::size_t(std::min<std::uint64_t>(
                        total - loopOut_, freeFrames));
                    loopOut_ += pushZeros(pad);
                }
                return true;
            }
            if (!resetSource(true)) return false;
            continue;
        }
        ctrl_.pEs = scratch_.es;
        ctrl_.inputEsSize = SceUInt32(len);
        ctrl_.pPcm = scratch_.pcm;
        ctrl_.outputPcmSize = 0;
        ctrl_.maxPcmSize = SceUInt32(AacScratch::kPcmBytes);
        const int rc = sceAudiodecDecode(&ctrl_);
        if (rc < 0) {
            audioLog("audio stream decode failed " + hexRc(rc) + " " + name_);
            return false;
        }
        const int curCh = channels_.load(std::memory_order_relaxed);
        int ch = info_.aac.ch > 0 ? int(info_.aac.ch) : curCh;
        if (ch < 1 || ch > 2) ch = curCh;
        if (ch < 1 || ch > 2) return false;
        if (ch != curCh) channels_.store(ch, std::memory_order_release);
        std::size_t outFrames = ctrl_.outputPcmSize / (2 * std::size_t(ch));
        if (outFrames > SCE_AUDIODEC_AAC_MAX_SAMPLES) outFrames = SCE_AUDIODEC_AAC_MAX_SAMPLES;
        const std::int16_t* pcm = scratch_.pcm;
        const std::size_t drop = std::min(outFrames, std::size_t(drop_));
        drop_ -= int(drop);
        pcm += drop * std::size_t(ch);
        outFrames -= drop;
        const std::uint64_t totalNow = totalFrames_.load(std::memory_order_relaxed);
        if (totalNow > 0) {
            if (loopOut_ >= totalNow) outFrames = 0;
            else if (outFrames > totalNow - loopOut_)
                outFrames = std::size_t(totalNow - loopOut_);
        }
        if (outFrames > 0) {
            const std::size_t pushed = pushFrames(pcm, outFrames, ch);
            loopOut_ += pushed;
            framesDecoded_ += pushed;
            diagDecoded_.store(framesDecoded_, std::memory_order_relaxed);
            diagOut_.store(loopOut_, std::memory_order_relaxed);
            if (fp_ && framesDecoded_ >= nextLogFrames_) {
                nextLogFrames_ = framesDecoded_ + 480000;
                audioLog("audio stream progress " + name_ + " frames " +
                         std::to_string(framesDecoded_) + " loopOut " +
                         std::to_string(loopOut_));
            }
            return true;
        }
    }
    return false;
}

std::size_t AdtsStream::read(std::int16_t* out, std::size_t frames) {
    if (!out || frames == 0) return 0;
    const std::uint64_t r = ringRead_.load(std::memory_order_relaxed);
    const std::uint64_t w = ringWrite_.load(std::memory_order_acquire);
    const std::size_t avail = std::size_t(w - r);
    const std::size_t n = std::min(frames, avail);
    const bool mono = channels_.load(std::memory_order_relaxed) == 1;
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t idx = std::size_t(r + i) & kRingMask;
        if (mono) {
            out[i] = ring_[idx * 2];
        } else {
            out[i * 2] = ring_[idx * 2];
            out[i * 2 + 1] = ring_[idx * 2 + 1];
        }
    }
    ringRead_.store(r + n, std::memory_order_release);
    return n;
}

bool AdtsStream::scanToFrame(std::uint64_t index, std::size_t& offset) const {
    if (!mem_) return false;
    const std::uint8_t* data = mem_->data();
    const std::size_t size = mem_->size();
    std::size_t pos = 0;
    for (std::uint64_t i = 0; i < index; ++i) {
        if (pos + 7 > size) return false;
        const std::uint8_t* p = data + pos;
        if (p[0] != 0xFF || (p[1] & 0xF0) != 0xF0) return false;
        const std::size_t header = (p[1] & 1) ? 7 : 9;
        const std::size_t len = ((std::size_t(p[3]) & 3) << 11) | (std::size_t(p[4]) << 3) |
                                (std::size_t(p[5]) >> 5);
        if (len < header || len > kAacMaxAdtsEsSize) return false;
        pos += len;
    }
    if (pos >= size) return false;
    offset = pos;
    return true;
}

bool AdtsStream::seek(std::uint64_t frame) {
    if (failed_.load(std::memory_order_acquire)) return false;
    SpinGuard ctl(ctl_);
    const std::uint64_t total = totalFrames_.load(std::memory_order_relaxed);
    if (total == 0) {
        if (frame != 0) return false;
        ringRead_.store(0, std::memory_order_relaxed);
        ringWrite_.store(0, std::memory_order_relaxed);
        return resetSource(false);
    }
    if (frame >= total) frame %= total;
    if (frame == 0) {
        ringRead_.store(0, std::memory_order_relaxed);
        ringWrite_.store(0, std::memory_order_relaxed);
        return resetSource(false);
    }
    if (!mem_) return false;
    // A fresh decoder can start at any AAC access unit: locate the frame containing
    // (frame + delay) and discard the leading frames inside it.
    const std::uint64_t raw = frame + std::uint64_t(delay_);
    const std::uint64_t frameIndex = raw / 1024;
    const std::size_t skip = std::size_t(raw % 1024);
    std::size_t offset = 0;
    if (!scanToFrame(frameIndex, offset)) return false;
    closeDecoder();
    memPos_ = offset;
    ringRead_.store(0, std::memory_order_relaxed);
    ringWrite_.store(0, std::memory_order_relaxed);
    drop_ = int(skip);
    loopOut_ = frame;
    diagOut_.store(loopOut_, std::memory_order_relaxed);
    return true;
}

}  // namespace

std::shared_ptr<Stream> openStream(const std::string& file, int channels,
                                   std::uint64_t samples, int delay) {
    if (channels < 1 || channels > 2 || samples == 0) return nullptr;
    auto s = std::make_shared<AdtsStream>(file, channels, samples, delay);
    return s->started() ? std::static_pointer_cast<Stream>(s) : nullptr;
}

std::shared_ptr<Stream> openStreamMemory(std::shared_ptr<std::vector<std::uint8_t>> adts,
                                         int channels, std::uint64_t samples, int delay) {
    if (!adts || adts->size() < 7 || channels < 1 || channels > 2 || samples == 0)
        return nullptr;
    auto s = std::make_shared<AdtsStream>(std::move(adts), channels, samples, delay);
    return s->started() ? std::static_pointer_cast<Stream>(s) : nullptr;
}

bool decodeAacFile(const std::string& file, int delay, std::uint64_t expectedSamples, Decoded& out) {
    std::vector<std::uint8_t> bytes;
    if (!loadFileBytes(file, bytes)) return false;
    return decodeAdtsBytes(bytes.data(), bytes.size(), 0, delay, expectedSamples, out);
}

bool decodeAacAdts(const std::uint8_t* data, std::size_t size, int channels, int,
                   const std::vector<std::uint8_t>&, int delay,
                   std::uint64_t expectedSamples, Decoded& out) {
    if (!data || size < 7) return false;
    return decodeAdtsBytes(data, size, channels, delay, expectedSamples, out);
}

namespace {
// R075: 1024 frames (21.3 ms at 48 kHz) instead of 256 (5.3 ms) gives the emulator and the
// device a bigger margin between output callbacks; the mix itself is now tiny because all
// AAC decoding happens in the per-stream decoder threads, never here or under the mixer lock.
constexpr int kOutFrames = 1024;
constexpr long long kStatsPeriodNs = 5000000000LL;
std::atomic<bool> gStarted{false};

int outputThread(SceSize, void*) {
    const int port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, kOutFrames, kRate,
                                         SCE_AUDIO_OUT_MODE_STEREO);
    if (port < 0) {
        audioLog("audio out open failed " + hexRc(port) + " frames " +
                 std::to_string(kOutFrames) + " rate " + std::to_string(kRate));
        return 0;
    }
    audioLog("audio out open frames " + std::to_string(kOutFrames) + " rate " +
             std::to_string(kRate) + " stereo prio " + hexRc(kOutThreadPriority));
    std::vector<float> mix(std::size_t(kOutFrames) * 2);
    std::int16_t pcm[kOutFrames * 2];
    const long long blockNs = 1000000000LL * kOutFrames / kRate;
    const long long lateNs = blockNs + 15000000LL;
    auto now = [] { return std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now().time_since_epoch()).count(); };
    long long lastStats = now();
    long long prevOut = 0;
    std::uint64_t loggedEvents = 0, loggedFrames = 0, periodLate = 0;
    while (true) {
        mixer().mix(mix.data(), kOutFrames);
        for (int i = 0; i < kOutFrames * 2; ++i) {
            float v = mix[std::size_t(i)] * 32767.0f;
            // Saturate to the int16 range (soft mix can exceed 1 with several layers).
            if (v > 32767.0f) v = 32767.0f;
            else if (v < -32768.0f) v = -32768.0f;
            pcm[i] = std::int16_t(v + (v >= 0.0f ? 0.5f : -0.5f));
        }
        sceAudioOutOutput(port, pcm);
        const long long t = now();
        if (prevOut != 0 && t - prevOut > lateNs) ++periodLate;
        prevOut = t;
        if (t - lastStats >= kStatsPeriodNs) {
            lastStats = t;
            const std::uint64_t ev = mixer().underrunEvents();
            const std::uint64_t fr = mixer().underrunFrames();
            const bool bad = ev != loggedEvents || fr != loggedFrames || periodLate != 0;
            std::string line = "audio stats 5s underrun_events=" + std::to_string(ev - loggedEvents) +
                     " underrun_frames=" + std::to_string(fr - loggedFrames) +
                     " total_events=" + std::to_string(ev) + " total_frames=" +
                     std::to_string(fr) + " out_late=" + std::to_string(periodLate) +
                     " voices=" + std::to_string(mixer().activeVoices());
            if (bad) {
                const std::string last = mixer().lastUnderrun();
                if (!last.empty()) line += " last_underrun=" + last;
            }
            audioLog(line);
            loggedEvents = ev;
            loggedFrames = fr;
            periodLate = 0;
        }
    }
    return 0;
}
}  // namespace

void startOutput() {
    if (audioOff()) return;
    if (gStarted.exchange(true)) return;
    SceUID th = sceKernelCreateThread("pv_audio", outputThread, kOutThreadPriority, 0x8000, 0, 0,
                                      nullptr);
    if (th < 0) {
        audioLog("audio out thread create failed " + hexRc(th) + ", retry prio 0x40");
        th = sceKernelCreateThread("pv_audio", outputThread, 0x40, 0x8000, 0, 0, nullptr);
    }
    if (th < 0) {
        audioLog("audio out thread create failed " + hexRc(th));
        return;
    }
    if (sceKernelStartThread(th, 0, nullptr) < 0) audioLog("audio out thread start failed");
}

}  // namespace pv::audio
#else
namespace pv::audio {
bool decodeAacFile(const std::string&, int, std::uint64_t, Decoded&) { return false; }
void startOutput() {}
}  // namespace pv::audio
#endif

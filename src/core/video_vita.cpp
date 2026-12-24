// PS Vita H.264 decoder for pv::video::Decoder (R035, R037, R074) built on sceAvcdec.
// Compiled only on PS Vita (CMake Vita branch). The portable MP4 demultiplexer yields
// Annex B access units with PTS/DTS; the hardware block outputs RGBA8888 through its own
// colour conversion (no CPU pixel conversion on the Cortex-A9), cropped to the movie
// aperture (e.g. 540 rows out of the 544 coded rows), optionally downscaled.
//
// R074: opening, demuxing and decoding all run in a worker thread created with
// sceKernelCreateThread; the main thread only requests the playback time and takes the
// best already-decoded frame. Hardware RGBA frames are written by sceAvcdec directly into
// GXM-mapped memory slots and sampled by the GPU without a CPU copy or cache touch.
//
// R081: the frame memory of the hardware decoder and the output rings outlive the movies, and only
// a movie that is being drawn may take the hardware. Before, a movie that had ended kept asking for
// it: two decoders created it anew in turns and neither got a picture (video.log of 2026-12-23).
#ifdef __vita__
#include "core/gfx.hpp"
#include "core/video.hpp"
#include "core/memstat.hpp"
#include "core/threadend.hpp"
#include "core/vitalog.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <psp2/gxm.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/sysmodule.h>
#include <psp2/videodec.h>

// Exported by SceVideodec_stub (used by working FFmpeg-vita ports) but absent from the
// public psp2/videodec.h: ES ring free size and end-of-stream drain/flush.
extern "C" {
int sceAvcdecDecodeAvailableSize(SceAvcdecCtrl* decoder);
int sceAvcdecDecodeStop(SceAvcdecCtrl* decoder, SceAvcdecArrayPicture* array_picture);
}

namespace pv::video {
namespace {

// Library capability of the re-encoded Vita set (tools/vita_video.py): H.264 Main@3.1,
// width <= 960, height <= 540 (coded 960x544), at most 4 reference frames.
constexpr std::uint32_t kInitWidth = 960;
constexpr std::uint32_t kInitHeight = 544;
constexpr std::uint32_t kInitRefs = 4;
constexpr int kSlotCount = 3;
constexpr std::uint64_t kLeadTicks = 4500;         // decode ~1-2 frames ahead of the request
constexpr std::uint64_t kPreloadLimit = 4u << 20;  // small movies are read once in the worker
constexpr std::uint32_t kSlotStrideBytes =
    ((kInitWidth * kInitHeight * 4u) + 0xfffu) & ~0xfffu; // 4 KiB aligned slots
constexpr std::uint32_t kTotalOutBytes = kSlotStrideBytes * kSlotCount;
constexpr std::uint64_t kFreshUs = 300000;         // a movie not drawn for so long wants nothing

// ---- External GXM texture registry ----------------------------------------------------
// The decoder registers the visible top-left pointer (crop applied) and row stride of each
// mapped output slot; vita_gxm.cpp uses this to create a linear texture directly over the
// avcdec output memory. Queries only happen on the main thread.
struct ExternalEntry {
    const void* pixels = nullptr;
    std::uint32_t stride = 0;
};
constexpr int kMaxExternal = 48;
ExternalEntry gExternal[kMaxExternal];
int gExternalCount = 0;
SpinLock gExternalLock;

void registerExternalFrame(const void* pixels, std::uint32_t stride) {
    if (!pixels || !stride) return;
    SpinGuard lk(gExternalLock);
    for (int i = 0; i < gExternalCount; ++i) {
        if (gExternal[i].pixels == pixels) {
            gExternal[i].stride = stride;
            return;
        }
    }
    if (gExternalCount < kMaxExternal) {
        gExternal[gExternalCount++] = {pixels, stride};
    }
}

void unregisterExternalFrame(const void* pixels) {
    if (!pixels) return;
    SpinGuard lk(gExternalLock);
    for (int i = 0; i < gExternalCount; ++i) {
        if (gExternal[i].pixels != pixels) continue;
        gExternal[i] = gExternal[--gExternalCount];
        return;
    }
}

// R070: Rgba output from avcdec used to land in uncached CDRAM; the CPU copy into rgba_
// read it at only ~13 MB/s (~150 ms for 960x540x4). Kept only for the fallback CPU-copy
// path; the normal hardware path samples the mapped memory on the GPU instead.
void evictCpuCache() {
    static std::vector<std::uint64_t> scratch;
    constexpr std::size_t kScratchBytes = 4u << 20;
    if (scratch.empty()) scratch.assign(kScratchBytes / sizeof(std::uint64_t), 0);
    volatile const std::uint64_t* p = scratch.data();
    std::uint64_t acc = 0;
    const std::size_t n = scratch.size();
    for (std::size_t i = 0; i + 8 <= n; i += 8)
        acc ^= p[i] ^ p[i + 1] ^ p[i + 2] ^ p[i + 3] ^ p[i + 4] ^ p[i + 5] ^ p[i + 6] ^ p[i + 7];
    static volatile std::uint64_t sink = 0;
    sink = acc;
    (void)sink;
}

std::uint64_t nowUs() { return sceKernelGetProcessTimeWide(); }

long long monoNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct LibraryState {
    bool moduleTried = false;
    bool ready = false;
    bool initTraced = false;
};
LibraryState gLibrary;
void videoLog(const std::string& line) { pv::vlog::post("video.log", line); }

enum class OutputMode { Rgba, YuvPacked, YuvPlanar };

OutputMode readOutputMode() {
    static bool known = false;
    static OutputMode mode = OutputMode::Rgba;
    if (known) return mode;
    known = true;
    if (std::FILE* f = std::fopen("ux0:data/PukeyVita/avcdec.txt", "rb")) {
        char word[32] = {};
        if (std::fscanf(f, "%31s", word) == 1) {
            if (!std::strcmp(word, "packed")) mode = OutputMode::YuvPacked;
            else if (!std::strcmp(word, "planar")) mode = OutputMode::YuvPlanar;
        }
        std::fclose(f);
    }
    return mode;
}

const char* modeName(OutputMode mode) {
    return mode == OutputMode::Rgba ? "rgba" :
           mode == OutputMode::YuvPacked ? "yuv420-packed" : "yuv420-planar";
}

std::string hexCode(const char* what, int code) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "avcdec %s failed 0x%08x", what, static_cast<unsigned>(code));
    return buf;
}

void setSplit(SceVideodecTimeStamp& t, std::uint64_t value) {
    t.upper = static_cast<std::uint32_t>(value >> 32);
    t.lower = static_cast<std::uint32_t>(value & 0xffffffffu);
}

std::uint64_t getSplit(const SceVideodecTimeStamp& t) {
    return (static_cast<std::uint64_t>(t.upper) << 32) | static_cast<std::uint64_t>(t.lower);
}

void fitSize(std::uint32_t w, std::uint32_t h, std::uint32_t maxW, std::uint32_t maxH,
             std::uint32_t& outW, std::uint32_t& outH) {
    double scale = 1.0;
    if (maxW && w) scale = std::min(scale, double(maxW) / double(w));
    if (maxH && h) scale = std::min(scale, double(maxH) / double(h));
    if (!(scale > 0.0)) scale = 1.0;
    outW = std::max<std::uint32_t>(1, std::uint32_t(std::llround(double(w) * scale)));
    outH = std::max<std::uint32_t>(1, std::uint32_t(std::llround(double(h) * scale)));
    if (maxW && outW > maxW) outW = maxW;
    if (maxH && outH > maxH) outH = maxH;
}

// Physically contiguous codec memory. Prefers CDRAM (cached, 128 MiB codec/GPU memory,
// what working Vita decoders use); falls back to main PHYCONT_NC_RW if CDRAM is exhausted.
// Size is rounded to 256 KiB; the decoder frame memory asks for 1 MiB alignment.
struct MemBlock {
    SceUID uid = -1;
    void* base = nullptr;
    std::uint32_t capacity = 0;

    ~MemBlock() { release(); }
    void release() {
        if (base) pv::memstat::untrack(base);
        if (uid >= 0) sceKernelFreeMemBlock(uid);
        uid = -1;
        base = nullptr;
        capacity = 0;
    }
    bool alloc(const char* name, std::uint32_t bytes, bool align1M, std::string& error,
               SceKernelMemBlockType primaryType =
                   SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
               SceKernelMemBlockType fallbackType =
                   SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW,
               const char* fallbackName = "PHYCONT_NC_RW", bool* usedPrimary = nullptr) {
        release();
        if (!bytes) { error = "avcdec empty memory request"; return false; }
        const std::uint32_t rounded = (bytes + 0x3ffffu) & ~0x3ffffu; // 256 KiB granularity
        if (rounded < bytes) { error = "avcdec memory size overflow"; return false; }
        SceKernelAllocMemBlockOpt opt{};
        opt.size = sizeof(opt);
        opt.attr = SCE_KERNEL_ALLOC_MEMBLOCK_ATTR_HAS_ALIGNMENT;
        opt.alignment = 0x100000u; // 1 MiB (multiple of 256 KiB)
        SceUID block = sceKernelAllocMemBlock(name, primaryType, rounded,
                                              align1M ? &opt : nullptr);
        const int primaryCode = block < 0 ? int(block) : 0;
        int fallbackCode = 0;
        if (block < 0) {
            // PHYCONT_*_RW does not take the alignment option (as in FFmpeg-vita).
            block = sceKernelAllocMemBlock(name, fallbackType, rounded, nullptr);
            fallbackCode = block < 0 ? int(block) : 0;
        }
        if (block < 0) {
            char buf[200];
            std::snprintf(buf, sizeof(buf),
                          "avcdec %s alloc %u bytes failed 0x%08x / 0x%08x",
                          name, static_cast<unsigned>(rounded),
                          static_cast<unsigned>(primaryCode), static_cast<unsigned>(fallbackCode));
            error = buf;
            return false;
        }
        if (usedPrimary) *usedPrimary = primaryCode == 0;
        if (primaryCode)
            videoLog("avcdec " + std::string(name) + " allocated in " + fallbackName);
        void* ptr = nullptr;
        if (sceKernelGetMemBlockBase(block, &ptr) != 0 || !ptr) {
            sceKernelFreeMemBlock(block);
            error = std::string("avcdec ") + name + " get base failed";
            return false;
        }
        uid = block;
        base = ptr;
        capacity = rounded;
        pv::memstat::track(base, pv::memstat::Cat::video, capacity, 1, "cdram");
        return true;
    }
};

class VitaDecoder;
std::atomic<VitaDecoder*> gHwOwner{nullptr};   // the one hardware decoder context alive at a time
std::atomic<int> gHwWanters{0};
// Until this time a movie of the interface is playing: the background ones keep their last frame.
std::atomic<std::uint64_t> gForegroundUntil{0};

// Frame memory of the hardware decoder, for the largest movie. Touched only by the owner of
// gHwOwner. Allocated by the first movie, when the video memory is still free, and never released.
MemBlock* gFrameMemory = nullptr;

// Output rings: three frames mapped for the GPU. Taken and returned by the main thread only.
struct Ring {
    MemBlock block;
    bool busy = false;
    std::uint64_t returned = 0;     // frameSerial() of the return: the GPU may still read it
};
constexpr int kMaxRings = 5, kKeptRings = 4;     // three clips of Fam and a movie of the interface
Ring* gRings[kMaxRings] = {};

Ring* newRing(std::string& why) {
    auto* r = new Ring;
    if (!r->block.alloc("pv_avcdec_out", kTotalOutBytes, true, why)) { delete r; return nullptr; }
    if (sceGxmMapMemory(r->block.base, r->block.capacity, SCE_GXM_MEMORY_ATTRIB_READ) < 0) {
        why = "gxm map avcdec out failed";
        delete r;
        return nullptr;
    }
    return r;
}
Ring* takeRing(std::string& why) {
    // R093: those that stay are taken at once, while the video memory is still free.
    static bool first = true;
    if (first) {
        first = false;
        for (int k = 0; k < kKeptRings; ++k) if (!(gRings[k] = newRing(why))) break;
    }
    const std::uint64_t serial = pv::gfx::frameSerial();
    Ring* late = nullptr;
    for (Ring* r : gRings) if (r && !r->busy) {
        if (serial >= r->returned + 2) { r->busy = true; return r; }
        late = r;
    }
    for (Ring*& place : gRings) if (!place) {
        place = newRing(why);
        if (!place) break;
        place->busy = true;
        return place;
    }
    if (late) {
        if (auto* backend = pv::gfx::backend()) backend->finish();
        late->busy = true;
    }
    return late;
}
void returnRing(Ring* ring) {
    if (!ring) return;
    ring->busy = false;
    ring->returned = pv::gfx::frameSerial();
    int kept = 0;
    for (Ring* r : gRings) if (r) ++kept;
    if (kept <= kKeptRings) return;
    if (auto* backend = pv::gfx::backend()) backend->finish();
    for (Ring*& r : gRings) if (r == ring) {
        sceGxmUnmapMemory(r->block.base);
        delete r;
        r = nullptr;
    }
}

class VitaDecoder final : public Decoder {
public:
    VitaDecoder() = default;
    ~VitaDecoder() override { close(); }

    bool open(const Input& source, std::uint32_t maxWidth, std::uint32_t maxHeight) override;
    bool open(const std::vector<Byte>& bytes, std::uint32_t maxWidth,
              std::uint32_t maxHeight) override;
    bool frame(double seconds) override;
    bool hold() override;
    bool current() const override {
        return currentSlot_ >= 0 && currentGen_ == reqGen_.load(std::memory_order_relaxed);
    }
    void setLoop(bool on) override { loop_.store(on, std::memory_order_release); }
    void setBackground(bool on) override { background_.store(on, std::memory_order_release); }

    bool isOpen() const override { return opened_.load(std::memory_order_acquire); }
    const std::vector<Byte>& rgba() const override;
    const Byte* framePixels(std::uint32_t* stride) const override;
    std::uint32_t width() const override { return outW_.load(std::memory_order_acquire); }
    std::uint32_t height() const override { return outH_.load(std::memory_order_acquire); }
    std::uint32_t videoWidth() const override { return displayW_.load(std::memory_order_acquire); }
    std::uint32_t videoHeight() const override { return displayH_.load(std::memory_order_acquire); }
    double duration() const override {
        return double(durationUs_.load(std::memory_order_acquire)) / 1e6;
    }
    double frameTime() const override { return framePts_; }
    const std::string& error() const override { return error_; }

    void threadMain();

private:
    static int threadEntry(SceSize, void* argp) {
        pv::ThreadEnd end;
        void* raw = nullptr;
        if (argp) std::memcpy(&raw, argp, sizeof(raw));
        auto* self = static_cast<VitaDecoder*>(raw);
        if (self) self->threadMain();
        return 0;
    }
    static bool memRead(void* context, std::uint64_t offset, Byte* dst, std::uint32_t len);

    bool fail(const std::string& message);
    bool startOpen();
    bool startThread();
    void stopThread();
    void releaseOutputMain();
    bool openWorker();
    OutputMode requestedMode() const { return mode_; }
    bool allocFrameBlockWorker();
    bool allocOutputWorker();
    bool ensureRgbaSlots();
    bool initLibrary();
    bool createDecoder();
    void destroyDecoder();
    bool ensureHardwareWorker();
    void releaseHardwareWorker();
    void setHwWanted(bool value);
    bool othersWanting() const;
    bool yieldIfNeeded();
    bool seekToSample(std::uint64_t sampleIndex);
    void resetStream(std::size_t start);
    std::uint64_t sampleTicks(const Sample& sample, bool dts) const;
    std::uint64_t sampleTicksMain(const Sample& sample) const;
    void preparePicture();
    bool step(bool& produced, std::uint64_t& outTs);
    bool copyPictureToSlot(const SceAvcdecPicture& pic, int slot, const Byte* base);
    bool commitSlot(int slot, std::uint64_t outTs, const SceAvcdecPicture& pic);
    int claimSlot();
    void releaseSlot(int slot);
    bool hasFreeSlot();
    bool computeNeedDecode(std::uint64_t reqGen, std::uint64_t reqSample);
    bool decodeTowardRequest(bool ahead);
    bool wanted() const;            // drawn lately, and no movie before it
    bool endReached();              // every frame of the pass is decoded
    void close();

    Input in_{};
    bool inputOwned_ = false;
    std::vector<Byte> owned_;
    Mp4 movie_;
    VideoTrack vt_;
    std::string error_;
    std::atomic<bool> opened_{false};
    std::atomic<bool> parsed_{false};
    std::atomic<bool> failed_{false};
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> durationUs_{0};
    std::atomic<std::uint32_t> displayW_{0}, displayH_{0}, outW_{0}, outH_{0}, timescale_{0};
    std::uint32_t maxWidth_ = 0, maxHeight_ = 0;
    std::uint32_t codedW_ = 0, codedH_ = 0, refs_ = 0;
    std::uint32_t frameMemSize_ = 0;
    SceAvcdecQueryDecoderInfo query_{};
    OutputMode mode_ = OutputMode::Rgba;

    // Output memory: mapped 3-slot ring for zero-copy RGBA, or one decode buffer plus
    // RGBA slots when the GPU cannot sample the decoder output (YUV emulator / fallback).
    Ring* ring_ = nullptr;
    bool waitsForRing_ = false;     // main thread: every ring is busy, the thread is not started yet
    MemBlock fallbackBlock_;
    bool useExternal_ = false;
    bool outCached_ = false;
    std::vector<Byte> rgbaSlots_[kSlotCount];
    std::vector<Byte> rgba_;

    SceUID thread_ = -1;
    SceAvcdecCtrl ctrl_{};
    bool decoderCreated_ = false;
    bool freshDecoder_ = false;
    SceAvcdecPicture pic_{};

    struct Slot {
        int state = 0;                 // 0 free, 1 decoding, 2 ready
        std::uint64_t ptsTs = 0;
        std::uint64_t gen = 0;
        std::uint64_t usedSerial = 0;
        bool external = false;
        const Byte* pixels = nullptr;
        std::uint32_t stride = 0;
    };
    Slot slots_[kSlotCount];
    // A slot the worker may decode into: free, already shown and out of the GPU's hands, or
    // never shown and older than the requested time. A frame still ahead of the request is kept
    // (R078: it used to be overwritten by the frame after it, so movies skipped frames), and so are
    // the first frames of the next pass of a loop.
    bool reusable(const Slot& s, std::uint64_t serial, std::uint64_t reqGen, std::uint64_t reqTs) const {
        if (s.state == 0) return true;
        if (s.state != 2) return false;
        if (s.usedSerial) return serial >= s.usedSerial + 2u;
        return s.gen < reqGen || (s.gen == reqGen && s.ptsTs < reqTs);
    }
    std::uint64_t requestTs() const {
        const auto& samples = movie_.samples();
        if (samples.empty()) return 0;
        const std::uint64_t at = reqSample_.load(std::memory_order_acquire);
        return sampleTicks(samples[std::size_t(std::min<std::uint64_t>(at, samples.size() - 1))], false);
    }
    SpinLock slotLock_;

    // Main-thread current frame.
    int currentSlot_ = -1;
    bool currentExternal_ = false;
    const Byte* currentPixels_ = nullptr;
    std::uint64_t currentGen_ = 0;
    std::uint32_t currentStride_ = 0;
    double framePts_ = 0;
    bool haveLastReq_ = false;
    std::uint64_t lastReqSample_ = 0;

    // Request published by the main thread for the worker.
    std::atomic<bool> reqValid_{false};
    std::atomic<std::uint64_t> reqSample_{0};
    std::atomic<std::uint64_t> reqGen_{0};
    std::atomic<std::uint64_t> reqTimeUs_{0};   // of the last frame() call
    std::atomic<bool> loop_{false}, background_{false};

    // Worker state.
    std::uint64_t workerGen_ = 0;
    bool streamValid_ = false;
    bool hasLastOut_ = false;
    std::uint64_t lastOutTs_ = 0;
    // Highest decoded PTS for the current request generation; survives a hardware-context
    // yield so an idle decoder with enough retained frames does not fight for the decoder.
    std::uint64_t decodedGen_ = 0;
    std::uint64_t decodedThroughTs_ = 0;
    std::uint64_t doneGen_ = 0;             // the last pass decoded to its end; requests start with 1
    int decodeErrors_ = 0;
    bool memoryLogged_ = false;
    bool hwOwned_ = false;
    bool hwWanted_ = false;
    int decodeSlot_ = -1;
    void* picBase_ = nullptr;
    bool loggedFirst_ = false;
    std::uint64_t statFrames_ = 0, statStepNs_ = 0;
    std::size_t nextInput_ = 0;
    bool started_ = false;
    bool stopped_ = false;
    bool hasPending_ = false;
    Packet pendingPacket_;
    std::uint64_t pendingPts_ = 0, pendingDts_ = 0;
};

static_assert(sizeof(std::uint32_t) == 4, "video decoder assumes 32-bit uint32_t");

bool VitaDecoder::memRead(void* context, std::uint64_t offset, Byte* dst, std::uint32_t len) {
    const auto* bytes = static_cast<const std::vector<Byte>*>(context);
    if (!bytes || offset > bytes->size() || len > bytes->size() - offset) return false;
    if (len) std::memcpy(dst, bytes->data() + offset, len);
    return true;
}

bool VitaDecoder::fail(const std::string& message) {
    if (error_.empty()) {
        error_ = message;
        videoLog("error " + message);
    }
    failed_.store(true, std::memory_order_release);
    return false;
}

bool VitaDecoder::startThread() {
    void* raw = this;
    const SceUID th = sceKernelCreateThread("pv_video", threadEntry, 0x40, 0x10000, 0, 0, nullptr);
    if (th < 0) return false;
    if (sceKernelStartThread(th, sizeof(raw), &raw) < 0) {
        sceKernelDeleteThread(th);
        return false;
    }
    thread_ = th;
    return true;
}

void VitaDecoder::stopThread() {
    stop_.store(true, std::memory_order_release);
    reqValid_.store(false, std::memory_order_release);
    if (thread_ >= 0) {
        sceKernelWaitThreadEnd(thread_, nullptr, nullptr);
        sceKernelDeleteThread(thread_);
        thread_ = -1;
    }
}

bool VitaDecoder::open(const Input& source, std::uint32_t maxWidth, std::uint32_t maxHeight) {
    close();
    if (!source.read || !source.size) return fail("empty input");
    in_ = source;
    inputOwned_ = false;
    maxWidth_ = maxWidth;
    maxHeight_ = maxHeight;
    return startOpen();
}

bool VitaDecoder::open(const std::vector<Byte>& bytes, std::uint32_t maxWidth,
                       std::uint32_t maxHeight) {
    close();
    if (bytes.empty()) return fail("empty input");
    owned_ = bytes;
    pv::memstat::trackVector(owned_.data(), pv::memstat::Cat::video, owned_.capacity(), 1, "input");
    inputOwned_ = true;
    in_.context = &owned_;
    in_.read = &VitaDecoder::memRead;
    in_.size = owned_.size();
    maxWidth_ = maxWidth;
    maxHeight_ = maxHeight;
    return startOpen();
}

bool VitaDecoder::startOpen() {
    error_.clear();
    failed_.store(false, std::memory_order_release);
    parsed_.store(false, std::memory_order_release);
    stop_.store(false, std::memory_order_release);
    reqValid_.store(false, std::memory_order_release);
    reqSample_.store(0, std::memory_order_relaxed);
    reqGen_.store(0, std::memory_order_relaxed);
    currentSlot_ = -1;
    currentExternal_ = false;
    currentPixels_ = nullptr;
    currentStride_ = 0;
    framePts_ = 0;
    haveLastReq_ = false;
    lastReqSample_ = 0;
    loggedFirst_ = false;
    mode_ = readOutputMode();

    // R074: avcdec output slots are allocated and mapped on the main thread (GXM memory
    // management stays off the worker); the worker only writes pixels into them and
    // registers the visible crop pointer for the GXM backend.
    if (mode_ == OutputMode::Rgba && pv::gfx::backend()) {
        pv::watchdog::Scope slotsScope("video/slots");
        std::string why;
        ring_ = takeRing(why);
        if (!ring_) {
            // R093: the movie begins when another one gives its ring back. The way without a
            // ring needs 6 MB more at the same moment, and drew a white picture on the console.
            videoLog("waits for a ring: " + why);
            waitsForRing_ = true;
            opened_.store(true, std::memory_order_release);
            return true;
        }
    }

    opened_.store(true, std::memory_order_release);
    {
        pv::watchdog::Scope threadScope("video/thread");
        if (!startThread()) {
            opened_.store(false, std::memory_order_release);
            releaseOutputMain();
            const bool ok = fail("video thread create failed");
            return ok;
        }
    }
    return true;
}

void VitaDecoder::releaseOutputMain() {
    for (int i = 0; i < kSlotCount; ++i) {
        if (slots_[i].external && slots_[i].pixels) unregisterExternalFrame(slots_[i].pixels);
        slots_[i] = Slot{};
    }
    returnRing(ring_);
    ring_ = nullptr;
    fallbackBlock_.release();
    for (int i = 0; i < kSlotCount; ++i) rgbaSlots_[i].clear();
    rgba_.clear();
}

void VitaDecoder::close() {
    stopThread();
    waitsForRing_ = false;
    releaseOutputMain();
    opened_.store(false, std::memory_order_release);
    parsed_.store(false, std::memory_order_release);
    failed_.store(false, std::memory_order_release);
    stop_.store(false, std::memory_order_release);
    reqValid_.store(false, std::memory_order_release);
    movie_ = Mp4{};
    vt_ = VideoTrack{};
    in_ = Input{};
    inputOwned_ = false;
    owned_.clear();
    error_.clear();
    displayW_.store(0, std::memory_order_release);
    displayH_.store(0, std::memory_order_release);
    outW_.store(0, std::memory_order_release);
    outH_.store(0, std::memory_order_release);
    timescale_.store(0, std::memory_order_release);
    durationUs_.store(0, std::memory_order_release);
    codedW_ = codedH_ = refs_ = 0;
    frameMemSize_ = 0;
    query_ = SceAvcdecQueryDecoderInfo{};
    pic_ = SceAvcdecPicture{};
    useExternal_ = false;
    outCached_ = false;
    decoderCreated_ = false;
    freshDecoder_ = false;
    hwOwned_ = false;
    hwWanted_ = false;
    streamValid_ = false;
    hasLastOut_ = false;
    lastOutTs_ = 0;
    workerGen_ = 0;
    decodedGen_ = 0;
    decodedThroughTs_ = 0;
    doneGen_ = 0;
    decodeErrors_ = 0;
    memoryLogged_ = false;
    loop_.store(false, std::memory_order_release);
    decodeSlot_ = -1;
    picBase_ = nullptr;
    currentSlot_ = -1;
    currentExternal_ = false;
    currentPixels_ = nullptr;
    currentStride_ = 0;
    framePts_ = 0;
    haveLastReq_ = false;
    lastReqSample_ = 0;
    loggedFirst_ = false;
    statFrames_ = statStepNs_ = 0;
    nextInput_ = 0;
    started_ = false;
    stopped_ = false;
    hasPending_ = false;
    pendingPacket_ = Packet{};
    pendingPts_ = pendingDts_ = 0;
}

bool VitaDecoder::initLibrary() {
    if (!gLibrary.moduleTried) {
        gLibrary.moduleTried = true;
        const int load = sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);
        // 0x805A1000 (INVALID_VALUE) also occurs on hardware where the module is already
        // resident; it says nothing about the environment, so only keep unexpected codes.
        if (load < 0 && load != static_cast<int>(0x805a1000))
            videoLog(hexCode("sceSysmoduleLoadModule(AVCDEC)", load));
    }
    if (gLibrary.ready) return true;
    SceVideodecQueryInitInfoHwAvcdec info{};
    info.size = sizeof(info);
    info.horizontal = kInitWidth;
    info.vertical = kInitHeight;
    info.numOfRefFrames = kInitRefs;
    info.numOfStreams = 1;
    const int r = sceVideodecInitLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC, &info);
    if (r < 0) return fail(hexCode("sceVideodecInitLibrary", r));
    gLibrary.ready = true;                          // stays until the end of the program
    if (!gLibrary.initTraced) videoLog("library init 960x544 refs 4");
    return true;
}

bool VitaDecoder::allocFrameBlockWorker() {
    query_.horizontal = codedW_;
    query_.vertical = codedH_;
    query_.numOfRefFrames = refs_;
    SceAvcdecDecoderInfo info{};
    const int r = sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &query_, &info);
    if (r < 0) return fail(hexCode("sceAvcdecQueryDecoderMemSize", r));
    if (!info.frameMemSize) return fail("avcdec sceAvcdecQueryDecoderMemSize returned 0");
    frameMemSize_ = info.frameMemSize;
    if (!gFrameMemory) gFrameMemory = new MemBlock;
    if (gFrameMemory->capacity < frameMemSize_) {
        SceAvcdecQueryDecoderInfo largest = query_;
        largest.horizontal = kInitWidth;
        largest.vertical = kInitHeight;
        largest.numOfRefFrames = kInitRefs;
        SceAvcdecDecoderInfo most{};
        std::uint32_t bytes = frameMemSize_;
        if (sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &largest, &most) >= 0)
            bytes = std::max<std::uint32_t>(bytes, most.frameMemSize);
        std::string why;
        if (!gFrameMemory->alloc("pv_avcdec", bytes, true, why)) {
            // Not the end of this movie: the memory may be free a moment later.
            if (!memoryLogged_) videoLog("error " + why);
            memoryLogged_ = true;
            return false;
        }
    }
    if (!gLibrary.initTraced) {
        gLibrary.initTraced = true;
        videoLog("init frameMemSize " + std::to_string(frameMemSize_));
    }
    return true;
}

bool VitaDecoder::ensureRgbaSlots() {
    const std::uint32_t ow = outW_.load(std::memory_order_acquire);
    const std::uint32_t oh = outH_.load(std::memory_order_acquire);
    if (!ow || !oh) return fail("avcdec output has no dimensions");
    const std::size_t needed = std::size_t(ow) * std::size_t(oh) * 4u;
    for (int i = 0; i < kSlotCount; ++i) {
        if (rgbaSlots_[i].size() != needed) {
            rgbaSlots_[i].assign(needed, 255);
            pv::memstat::trackVector(rgbaSlots_[i].data(), pv::memstat::Cat::video,
                                     rgbaSlots_[i].capacity(), 1, "frame");
        }
    }
    return true;
}

bool VitaDecoder::allocOutputWorker() {
    const std::uint32_t cw = codedW_;
    const std::uint32_t ch = codedH_;
    const std::uint32_t dw = displayW_.load(std::memory_order_acquire);
    const std::uint32_t dh = displayH_.load(std::memory_order_acquire);
    const std::uint32_t ow = outW_.load(std::memory_order_acquire);
    const std::uint32_t oh = outH_.load(std::memory_order_acquire);
    if (!cw || !ch || cw > kInitWidth || ch > kInitHeight) return fail("avcdec bad coded size");
    if (cw > 0xffffffffu / (ch * 4u)) return fail("avcdec output size overflow");
    const std::uint32_t outBytes = cw * ch * 4u;
    useExternal_ = mode_ == OutputMode::Rgba && ring_ && kSlotStrideBytes >= outBytes && ow == dw && oh == dh;
    if (useExternal_) {
        videoLog("out mem mapped ring slots " + std::to_string(kSlotCount) +
                 " stride " + std::to_string(kSlotStrideBytes) + " bytes " +
                 std::to_string(kTotalOutBytes));
        return true;
    }
    std::string why;
    if (!fallbackBlock_.alloc("pv_avcdec_out", outBytes, false, why,
                              SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_RW,
                              SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW,
                              "PHYCONT_NC_RW", &outCached_))
        return fail(why);
    videoLog("out mem " + std::string(outCached_ ? "cached MAIN_PHYCONT_RW"
                                                : "uncached PHYCONT_NC_RW") +
             " bytes " + std::to_string(outBytes));
    return ensureRgbaSlots();
}

bool VitaDecoder::createDecoder() {
    destroyDecoder();
    ctrl_ = SceAvcdecCtrl{};
    ctrl_.frameBuf.pBuf = gFrameMemory->base;
    ctrl_.frameBuf.size = frameMemSize_;
    const int r = sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, &ctrl_, &query_);
    if (r < 0) return fail(hexCode("sceAvcdecCreateDecoder", r));
    if (!ctrl_.handle) return fail("avcdec sceAvcdecCreateDecoder returned handle 0");
    decoderCreated_ = true;
    freshDecoder_ = true;
    return true;
}

void VitaDecoder::destroyDecoder() {
    if (!decoderCreated_) return;
    const int r = sceAvcdecDeleteDecoder(&ctrl_);
    if (r < 0) videoLog(hexCode("sceAvcdecDeleteDecoder", r));
    ctrl_ = SceAvcdecCtrl{};
    decoderCreated_ = false;
}

void VitaDecoder::setHwWanted(bool value) {
    if (hwWanted_ == value) return;
    hwWanted_ = value;
    if (value) gHwWanters.fetch_add(1, std::memory_order_acq_rel);
    else gHwWanters.fetch_sub(1, std::memory_order_acq_rel);
}

bool VitaDecoder::othersWanting() const {
    int n = gHwWanters.load(std::memory_order_acquire);
    if (hwWanted_) --n;
    return n > 0;
}

bool VitaDecoder::ensureHardwareWorker() {
    if (hwOwned_) return true;
    while (!stop_.load(std::memory_order_acquire)) {
        VitaDecoder* expected = nullptr;
        if (gHwOwner.compare_exchange_strong(expected, this, std::memory_order_acq_rel)) {
            if (!initLibrary()) {
                gHwOwner.store(nullptr, std::memory_order_release);
                return false;
            }
            if (!allocFrameBlockWorker()) {
                gHwOwner.store(nullptr, std::memory_order_release);
                return false;
            }
            if (!createDecoder()) {
                gHwOwner.store(nullptr, std::memory_order_release);
                return false;
            }
            hwOwned_ = true;
            streamValid_ = false;
            hasLastOut_ = false;
            resetStream(0);
            return true;
        }
        sceKernelDelayThread(1000);
        if (!wanted()) return false;
    }
    return false;
}

void VitaDecoder::releaseHardwareWorker() {
    destroyDecoder();
    hwOwned_ = false;
    streamValid_ = false;
    hasLastOut_ = false;
    if (gHwOwner.load(std::memory_order_acquire) == this)
        gHwOwner.store(nullptr, std::memory_order_release);
}

bool VitaDecoder::yieldIfNeeded() {
    if (!hwOwned_ || !othersWanting()) return false;
    releaseHardwareWorker();
    return true;
}

bool VitaDecoder::openWorker() {
    Input work = in_;
    if (!inputOwned_ && in_.size && in_.size <= kPreloadLimit) {
        if (stop_.load(std::memory_order_acquire)) return false;
        owned_.resize(std::size_t(in_.size));
        constexpr std::uint32_t kChunk = 256u * 1024u;
        std::uint64_t at = 0;
        while (at < in_.size) {
            if (stop_.load(std::memory_order_acquire)) return false;
            const std::uint32_t n = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(kChunk, in_.size - at));
            if (!in_.range(at, owned_.data() + at, n)) return fail("mp4 preload failed");
            at += n;
        }
        pv::memstat::trackVector(owned_.data(), pv::memstat::Cat::video,
                                 owned_.capacity(), 1, "input");
        work.context = &owned_;
        work.read = &VitaDecoder::memRead;
        work.size = owned_.size();
    }
    if (stop_.load(std::memory_order_acquire)) return false;
    if (!work.read || !work.size) return fail("empty input");
    if (!movie_.open(work)) return fail("mp4: " + movie_.error());
    if (!movie_.hasVideo()) return fail("no video track");
    vt_ = movie_.video();
    if (vt_.codec != Codec::h264) return fail("unsupported codec " + vt_.codecName);
    const std::uint32_t dw = vt_.width ? vt_.width : vt_.spsWidth;
    const std::uint32_t dh = vt_.height ? vt_.height : vt_.spsHeight;
    if (!dw || !dh) return fail("video has no dimensions");
    codedW_ = vt_.macroblockWidth ? vt_.macroblockWidth : ((dw + 15u) & ~15u);
    codedH_ = vt_.macroblockHeight ? vt_.macroblockHeight : ((dh + 15u) & ~15u);
    refs_ = std::max<std::uint32_t>(1, vt_.maxRefFrames);
    if (codedW_ > kInitWidth || codedH_ > kInitHeight || refs_ > kInitRefs) {
        return fail("avcdec image " + std::to_string(codedW_) + "x" + std::to_string(codedH_) +
                    " refs " + std::to_string(refs_) +
                    " exceeds 960x544/4 (PS Vita needs re-encoded movies)");
    }
    std::uint32_t ow = 0, oh = 0;
    fitSize(dw, dh, maxWidth_, maxHeight_, ow, oh);
    displayW_.store(dw, std::memory_order_release);
    displayH_.store(dh, std::memory_order_release);
    outW_.store(ow, std::memory_order_release);
    outH_.store(oh, std::memory_order_release);
    timescale_.store(vt_.timescale ? vt_.timescale : 90000u, std::memory_order_release);
    durationUs_.store(static_cast<std::uint64_t>(std::max(0.0, movie_.duration()) * 1e6),
                      std::memory_order_release);
    videoLog("open " + std::to_string(dw) + "x" + std::to_string(dh) +
             " coded " + std::to_string(codedW_) + "x" + std::to_string(codedH_) +
             " refs " + std::to_string(refs_));
    videoLog(std::string("mode ") + modeName(mode_));
    if (!allocOutputWorker()) return false;
    return true;
}

void VitaDecoder::resetStream(std::size_t start) {
    nextInput_ = start;
    started_ = true;
    stopped_ = false;
    hasPending_ = false;
    pendingPacket_ = Packet{};
    pendingPts_ = pendingDts_ = 0;
}

bool VitaDecoder::seekToSample(std::uint64_t sampleIndex) {
    const auto& samples = movie_.samples();
    if (samples.empty()) return fail("no video samples");
    if (sampleIndex >= samples.size()) sampleIndex = samples.size() - 1;
    std::size_t start = std::size_t(sampleIndex);
    while (start > 0 && !samples[start].key) --start;
    if (!decoderCreated_ || !freshDecoder_) {
        if (!createDecoder()) return false;
    }
    resetStream(start);
    streamValid_ = true;
    hasLastOut_ = false;
    decodedThroughTs_ = 0;
    return true;
}

bool VitaDecoder::wanted() const {
    const std::uint64_t now = nowUs();
    if (now > reqTimeUs_.load(std::memory_order_acquire) + kFreshUs) return false;
    return !background_.load(std::memory_order_acquire) || now >= gForegroundUntil.load(std::memory_order_acquire);
}

bool VitaDecoder::endReached() {
    if (!stopped_ || hasPending_ || nextInput_ < movie_.samples().size()) return false;
    doneGen_ = workerGen_;
    return true;
}

std::uint64_t VitaDecoder::sampleTicks(const Sample& sample, bool dts) const {
    const std::int64_t value = dts ? sample.dts : sample.pts;
    const std::int64_t scale = vt_.timescale ? std::int64_t(vt_.timescale) : 90000;
    if (value <= 0) return 0;
    return std::uint64_t((value * 90000 + scale / 2) / scale);
}

std::uint64_t VitaDecoder::sampleTicksMain(const Sample& sample) const {
    const std::int64_t value = sample.pts;
    const std::int64_t scale = timescale_.load(std::memory_order_acquire);
    if (value <= 0) return 0;
    return std::uint64_t((value * 90000 + (scale ? scale : 90000) / 2) /
                         (scale ? scale : 90000));
}

void VitaDecoder::preparePicture() {
    std::memset(&pic_, 0, sizeof(pic_));
    pic_.size = sizeof(SceAvcdecPicture);
    // framePitch is in pixels for every format (YUV420: one byte per luma sample, chroma
    // plane packed/planar with stride derived from it; Vita3K allocates pitch*h*3/2 bytes).
    pic_.frame.pixelType = mode_ == OutputMode::Rgba ? SCE_AVCDEC_PIXELFORMAT_RGBA8888 :
                           mode_ == OutputMode::YuvPacked ? SCE_AVCDEC_PIXELFORMAT_YUV420_PACKED_RASTER :
                                                            SCE_AVCDEC_PIXELFORMAT_YUV420_RASTER;
    pic_.frame.framePitch = codedW_;
    pic_.frame.frameWidth = codedW_;
    pic_.frame.frameHeight = codedH_;
    if (mode_ == OutputMode::Rgba) {
        pic_.frame.opt.rgba.alpha = 0xFF;
        pic_.frame.opt.rgba.cscCoefficient = 0; // default matrix (field has no enum in psp2/videodec.h)
    }
    pic_.frame.pPicture[0] = picBase_ ? picBase_ : fallbackBlock_.base;
}

bool VitaDecoder::step(bool& produced, std::uint64_t& outTs) {
    produced = false;
    if (stopped_) return true;
    const auto& samples = movie_.samples();
    for (int attempt = 0; attempt < 500; ++attempt) {
        if (!hasPending_) {
            if (nextInput_ >= samples.size()) {
                if (stopped_) return true;
                preparePicture();
                SceAvcdecPicture* pics[1] = { &pic_ };
                SceAvcdecArrayPicture arr{};
                arr.numOfElm = 1;
                arr.pPicture = pics;
                const int r = sceAvcdecDecodeStop(&ctrl_, &arr);
                if (r < 0) return fail(hexCode("sceAvcdecDecodeStop", r));
                if (arr.numOfOutput == 0 || !pics[0]) { stopped_ = true; return true; }
                produced = true;
                outTs = getSplit(pics[0]->info.pts);
                return true;
            }
            const bool packetOk = movie_.packet(nextInput_, pendingPacket_, true);
            if (!packetOk)
                return fail("mp4 packet: " + movie_.error());
            pendingPts_ = sampleTicks(samples[nextInput_], false);
            pendingDts_ = sampleTicks(samples[nextInput_], true);
            hasPending_ = true;
        }
        SceAvcdecAu au{};
        setSplit(au.pts, pendingPts_);
        setSplit(au.dts, pendingDts_);
        const std::uint32_t esSize = static_cast<std::uint32_t>(pendingPacket_.annexB.size());
        bool push = esSize > 0;
        int r = 0;
        bool haveOutput = false;
        std::uint64_t outputTs = 0;
        if (push) {
            const int available = sceAvcdecDecodeAvailableSize(&ctrl_);
            if (available >= 0 && static_cast<std::uint32_t>(available) < esSize) push = false;
        }
        au.es.pBuf = push ? pendingPacket_.annexB.data() : nullptr;
        au.es.size = push ? esSize : 0;
        preparePicture();
        SceAvcdecPicture* pics[1] = { &pic_ };
        SceAvcdecArrayPicture arr{};
        arr.numOfElm = 1;
        arr.pPicture = pics;
        r = sceAvcdecDecode(&ctrl_, &au, &arr);
        if (r == static_cast<int>(SCE_AVCDEC_ERROR_ES_BUFFER_FULL)) push = false;
        else if (r < 0) {
            if (++decodeErrors_ > 3) return fail(hexCode("sceAvcdecDecode", r));
            videoLog(hexCode("sceAvcdecDecode", r) + ", again from the key frame");
            streamValid_ = false;
            decodedThroughTs_ = 0;
            return false;
        }
        if (arr.numOfOutput > 0 && pics[0]) {
            haveOutput = true;
            outputTs = getSplit(pics[0]->info.pts);
        }
        if (push) {
            freshDecoder_ = false;
            hasPending_ = false;
            ++nextInput_;
            pendingPacket_.annexB.clear();
        }
        if (haveOutput) {
            produced = true;
            outTs = outputTs;
            return true;
        }
        if (push) return true;
        // Internal ES ring full (or empty AU requested): let the hardware consume, then retry.
        sceKernelDelayThread(100);
    }
    return fail("avcdec sceAvcdecDecode ES buffer drain limit");
}

bool VitaDecoder::copyPictureToSlot(const SceAvcdecPicture& pic, int slot, const Byte* base) {
    if (!base || slot < 0 || slot >= kSlotCount) return fail("avcdec no output buffer");
    if (mode_ == OutputMode::Rgba && outCached_) evictCpuCache();
    const std::uint32_t cw = codedW_;
    const std::uint32_t ch = codedH_;
    const std::uint32_t dw = displayW_.load(std::memory_order_acquire);
    const std::uint32_t dh = displayH_.load(std::memory_order_acquire);
    const std::uint32_t ow = outW_.load(std::memory_order_acquire);
    const std::uint32_t oh = outH_.load(std::memory_order_acquire);
    if (!ensureRgbaSlots()) return false;
    Byte* dstBase = rgbaSlots_[slot].data();
    std::uint32_t pitch = pic.frame.framePitch ? pic.frame.framePitch : cw;
    std::uint32_t frameH = pic.frame.frameHeight ? pic.frame.frameHeight : ch;
    if (pitch > cw) pitch = cw;
    if (frameH > ch) frameH = ch;
    if (pitch < dw || frameH < dh)
        return fail("avcdec output frame smaller than aperture");
    std::uint32_t cropL = pic.frame.frameCropLeftOffset;
    std::uint32_t cropT = pic.frame.frameCropTopOffset;
    if (cropL > pitch - dw) cropL = pitch - dw;
    if (cropT > frameH - dh) cropT = frameH - dh;
    if (mode_ == OutputMode::Rgba) {
        if (ow == dw && oh == dh) {
            for (std::uint32_t y = 0; y < oh; ++y) {
                const Byte* row = base + (std::size_t(cropT + y) * pitch + cropL) * 4;
                std::memcpy(dstBase + std::size_t(y) * ow * 4, row, std::size_t(ow) * 4);
            }
        } else {
            // Nearest-neighbour downscale used only if a movie exceeds maxWidth/maxHeight.
            for (std::uint32_t y = 0; y < oh; ++y) {
                const std::uint32_t sy = cropT + std::min<std::uint32_t>(
                    dh - 1,
                    static_cast<std::uint32_t>((std::uint64_t(y) * 2 + 1) * dh / (2 * oh)));
                const Byte* row = base + (std::size_t(sy) * pitch + cropL) * 4;
                Byte* dst = dstBase + std::size_t(y) * ow * 4;
                for (std::uint32_t x = 0; x < ow; ++x) {
                    const std::uint32_t sx = std::min<std::uint32_t>(
                        dw - 1,
                        static_cast<std::uint32_t>((std::uint64_t(x) * 2 + 1) * dw /
                                                   (2 * ow)));
                    std::memcpy(dst + x * 4, row + std::size_t(sx) * 4, 4);
                }
            }
        }
        return true;
    }
    // YUV420 (Vita3K emulator): 8-bit Y plane followed by chroma, coded frames cropped to
    // the movie aperture and converted to RGBA with the BT.709 limited-range matrix.
    const std::uint32_t cw2 = pitch / 2;
    const std::size_t yPlane = std::size_t(pitch) * frameH;
    const bool packed = mode_ == OutputMode::YuvPacked;
    auto convert = [&](std::uint32_t sx, std::uint32_t sy, Byte* dst) {
        const std::uint32_t px = cropL + sx, py = cropT + sy;
        const int Y = base[std::size_t(py) * pitch + px];
        int Cb = 128, Cr = 128;
        const std::uint32_t cx = px / 2, cy = py / 2;
        if (packed) {
            const Byte* p = base + yPlane + std::size_t(cy) * pitch + std::size_t(cx) * 2;
            Cb = p[0]; Cr = p[1];
        } else {
            const std::size_t uOff = yPlane + std::size_t(cy) * cw2 + cx;
            const std::size_t vOff = yPlane + std::size_t(cw2) * (frameH / 2) +
                                     std::size_t(cy) * cw2 + cx;
            Cb = base[uOff]; Cr = base[vOff];
        }
        const int y = 298 * (Y - 16) + 128;
        const int cb = Cb - 128, cr = Cr - 128;
        auto clamp8 = [](int v) -> Byte { return Byte(v < 0 ? 0 : v > 255 ? 255 : v); };
        dst[0] = clamp8((y + 459 * cr) >> 8);
        dst[1] = clamp8((y - 55 * cb - 136 * cr) >> 8);
        dst[2] = clamp8((y + 541 * cb) >> 8);
        dst[3] = 255;
    };
    if (ow == dw && oh == dh) {
        for (std::uint32_t y = 0; y < oh; ++y) {
            Byte* dst = dstBase + std::size_t(y) * ow * 4;
            for (std::uint32_t x = 0; x < ow; ++x) convert(x, y, dst + x * 4);
        }
    } else {
        for (std::uint32_t y = 0; y < oh; ++y) {
            const std::uint32_t sy = std::min<std::uint32_t>(
                dh - 1,
                static_cast<std::uint32_t>((std::uint64_t(y) * 2 + 1) * dh / (2 * oh)));
            Byte* dst = dstBase + std::size_t(y) * ow * 4;
            for (std::uint32_t x = 0; x < ow; ++x) {
                const std::uint32_t sx = std::min<std::uint32_t>(
                    dw - 1,
                    static_cast<std::uint32_t>((std::uint64_t(x) * 2 + 1) * dw / (2 * ow)));
                convert(sx, sy, dst + x * 4);
            }
        }
    }
    return true;
}

bool VitaDecoder::commitSlot(int slot, std::uint64_t outTs, const SceAvcdecPicture& pic) {
    if (slot < 0 || slot >= kSlotCount) return fail("avcdec bad slot");
    const std::uint32_t dw = displayW_.load(std::memory_order_acquire);
    const std::uint32_t dh = displayH_.load(std::memory_order_acquire);
    const std::uint32_t ow = outW_.load(std::memory_order_acquire);
    const std::uint32_t oh = outH_.load(std::memory_order_acquire);
    bool external = false;
    const Byte* visible = nullptr;
    std::uint32_t stride = 0;
    if (useExternal_) {
        std::uint32_t pitch = pic.frame.framePitch ? pic.frame.framePitch : codedW_;
        std::uint32_t frameH = pic.frame.frameHeight ? pic.frame.frameHeight : codedH_;
        if (pitch > codedW_) pitch = codedW_;
        if (frameH > codedH_) frameH = codedH_;
        if (pitch < dw || frameH < dh)
            return fail("avcdec output frame smaller than aperture");
        std::uint32_t cropL = pic.frame.frameCropLeftOffset;
        std::uint32_t cropT = pic.frame.frameCropTopOffset;
        if (cropL > pitch - dw) cropL = pitch - dw;
        if (cropT > frameH - dh) cropT = frameH - dh;
        Byte* slotBase = static_cast<Byte*>(ring_->block.base) + std::size_t(slot) * kSlotStrideBytes;
        const std::size_t off = (std::size_t(cropT) * pitch + cropL) * 4u;
        Byte* ptr = slotBase + off;
        if ((reinterpret_cast<std::uintptr_t>(ptr) & 15u) == 0) {
            visible = ptr;
            stride = pitch * 4u;
            external = true;
        } else if (copyPictureToSlot(pic, slot, slotBase)) {
            visible = rgbaSlots_[slot].data();
            stride = ow * 4u;
            external = false;
        } else {
            return false;
        }
    } else {
        if (!copyPictureToSlot(pic, slot, static_cast<const Byte*>(fallbackBlock_.base)))
            return false;
        visible = rgbaSlots_[slot].data();
        stride = ow * 4u;
        external = false;
    }
    {
        SpinGuard lk(slotLock_);
        Slot& s = slots_[slot];
        if (s.external && s.pixels) unregisterExternalFrame(s.pixels);
        s.ptsTs = outTs;
        s.gen = workerGen_;
        s.external = external;
        s.pixels = visible;
        s.stride = stride;
        s.usedSerial = 0;
        if (external) registerExternalFrame(visible, stride);
        s.state = 2;
    }
    decodedGen_ = workerGen_;
    decodedThroughTs_ = outTs;
    ++statFrames_;
    if (!loggedFirst_) {
        loggedFirst_ = true;
        videoLog("first frame " + std::to_string(ow) + "x" + std::to_string(oh) +
                 " at " + std::to_string(double(outTs) / 90000.0));
    }
    if (statFrames_ % 120 == 0) {
        videoLog("decode stats frames " + std::to_string(statFrames_) +
                 " avg_ms step " +
                 std::to_string(double(statStepNs_) / double(statFrames_) / 1e6));
    }
    return true;
}

int VitaDecoder::claimSlot() {
    const std::uint64_t serial = pv::gfx::frameSerial(), gen = reqGen_.load(std::memory_order_acquire), ts = requestTs();
    SpinGuard lk(slotLock_);
    int pick = -1;
    for (int i = 0; i < kSlotCount; ++i) {
        const Slot& s = slots_[i];
        if (!reusable(s, serial, gen, ts)) continue;
        if (s.state == 0) { pick = i; break; }
        if (pick < 0 || s.gen < slots_[pick].gen || (s.gen == slots_[pick].gen && s.ptsTs < slots_[pick].ptsTs)) pick = i;
    }
    if (pick < 0) return -1;
    Slot& s = slots_[pick];
    if (s.external && s.pixels) unregisterExternalFrame(s.pixels);
    s.external = false;
    s.pixels = nullptr;
    s.stride = 0;
    s.ptsTs = 0;
    s.usedSerial = 0;
    s.state = 1;
    return pick;
}

void VitaDecoder::releaseSlot(int slot) {
    if (slot < 0 || slot >= kSlotCount) return;
    SpinGuard lk(slotLock_);
    Slot& s = slots_[slot];
    if (s.external && s.pixels) unregisterExternalFrame(s.pixels);
    s.external = false;
    s.pixels = nullptr;
    s.stride = 0;
    s.ptsTs = 0;
    s.usedSerial = 0;
    s.state = 0;
}

bool VitaDecoder::hasFreeSlot() {
    const std::uint64_t serial = pv::gfx::frameSerial(), gen = reqGen_.load(std::memory_order_acquire), ts = requestTs();
    SpinGuard lk(slotLock_);
    for (int i = 0; i < kSlotCount; ++i) {
        if (reusable(slots_[i], serial, gen, ts)) return true;
    }
    return false;
}

bool VitaDecoder::computeNeedDecode(std::uint64_t reqGen, std::uint64_t reqSample) {
    const auto& samples = movie_.samples();
    if (samples.empty()) return false;
    if (reqSample >= samples.size()) reqSample = samples.size() - 1;
    const std::uint64_t targetTs = sampleTicks(samples[reqSample], false);
    if (doneGen_ >= reqGen) return false;       // all of this pass; workerGen_ may be the next one
    // R074: retained output slots may already cover the current request even after the
    // shared hardware context was yielded to another movie.
    if (decodedGen_ == reqGen && decodedThroughTs_ >= targetTs + kLeadTicks) return false;
    if (!streamValid_ || workerGen_ != reqGen) return true;
    if (hasLastOut_ && lastOutTs_ >= targetTs + kLeadTicks) return false;
    if (endReached()) return false;
    return hasFreeSlot();
}

// ahead: the first frames of the next pass of a looping movie, before anyone has asked for them.
bool VitaDecoder::decodeTowardRequest(bool ahead) {
    const auto& samples = movie_.samples();
    bool reached = false;               // this turn has given a picture for the request
    for (int guard = 0; guard < 200000; ++guard) {
        if (stop_.load(std::memory_order_acquire) || failed_.load(std::memory_order_acquire))
            return false;
        const std::uint64_t reqGen = reqGen_.load(std::memory_order_acquire);
        if (ahead && reqGen == workerGen_) ahead = false;
        if (reqGen + (ahead ? 1 : 0) != workerGen_) return true;
        if (samples.empty()) return false;
        const std::uint64_t targetTs = ahead ? sampleTicks(samples[0], false) : requestTs();
        if (hasLastOut_ && lastOutTs_ >= targetTs + kLeadTicks) return true;
        if (endReached()) return true;
        // Two movies drawn at once take turns, and every turn gives a picture: a turn given away
        // at once left both without one.
        if (!wanted() || ((reached || ahead) && othersWanting())) return true;
        const int slot = claimSlot();
        if (slot < 0) return false;
        decodeSlot_ = slot;
        if (useExternal_) {
            picBase_ = static_cast<Byte*>(ring_->block.base) + std::size_t(slot) * kSlotStrideBytes;
        } else {
            picBase_ = fallbackBlock_.base;
        }
        bool produced = false;
        std::uint64_t outTs = 0;
        const long long stepStart = monoNs();
        const bool ok = step(produced, outTs);
        statStepNs_ += std::uint64_t(std::max<long long>(0, monoNs() - stepStart));
        decodeSlot_ = -1;
        picBase_ = nullptr;
        if (!ok) {
            releaseSlot(slot);
            return false;
        }
        if (!produced) {
            releaseSlot(slot);
            continue;
        }
        lastOutTs_ = outTs;
        hasLastOut_ = true;
        if (!commitSlot(slot, outTs, pic_)) {
            releaseSlot(slot);
            return false;
        }
        if (outTs >= targetTs) reached = true;
    }
    return fail("avcdec frame loop limit");
}

void VitaDecoder::threadMain() {
    if (!openWorker()) {
        opened_.store(false, std::memory_order_release);
        failed_.store(true, std::memory_order_release);
        parsed_.store(true, std::memory_order_release);
        releaseHardwareWorker();
        return;
    }
    parsed_.store(true, std::memory_order_release);
    while (!stop_.load(std::memory_order_acquire)) {
        if (failed_.load(std::memory_order_acquire)) break;
        if (!reqValid_.load(std::memory_order_acquire) || !wanted()) {
            setHwWanted(false);
            yieldIfNeeded();
            sceKernelDelayThread(2000);
            continue;
        }
        const std::uint64_t reqGen = reqGen_.load(std::memory_order_acquire);
        std::uint64_t reqSample = reqSample_.load(std::memory_order_acquire);
        bool ahead = false;
        if (!computeNeedDecode(reqGen, reqSample)) {
            // A looping movie is decoded to its end: its first frames are next. Only while the
            // hardware is here and nobody else needs it.
            if (loop_.load(std::memory_order_acquire) && hwOwned_ && !othersWanting() && streamValid_) {
                const std::uint64_t first = sampleTicks(movie_.samples().front(), false);
                if (workerGen_ == reqGen && doneGen_ == reqGen) {
                    if (!seekToSample(0)) break;
                    workerGen_ = reqGen + 1;
                }
                ahead = workerGen_ == reqGen + 1 && doneGen_ < workerGen_ && !(hasLastOut_ && lastOutTs_ >= first + kLeadTicks) && hasFreeSlot();
            }
            if (!ahead) {
                setHwWanted(false);
                const bool yielded = yieldIfNeeded();
                sceKernelDelayThread(yielded ? 2000 : 4000);
                continue;
            }
        }
        setHwWanted(true);
        if (!ensureHardwareWorker()) {
            setHwWanted(false);
            if (failed_.load(std::memory_order_acquire)) break;
            sceKernelDelayThread(20000);
            continue;
        }
        if (!ahead && (!streamValid_ || workerGen_ != reqGen)) {
            reqSample = reqSample_.load(std::memory_order_acquire);
            if (!seekToSample(reqSample)) {
                setHwWanted(false);
                releaseHardwareWorker();
                break;
            }
            workerGen_ = reqGen;
            decodedGen_ = reqGen;
            decodedThroughTs_ = 0;
        }
        const bool progress = decodeTowardRequest(ahead);
        if (failed_.load(std::memory_order_acquire)) break;
        setHwWanted(false);
        const bool yielded = yieldIfNeeded();
        if (!progress || yielded) sceKernelDelayThread(2000);
    }
    setHwWanted(false);
    releaseHardwareWorker();
    videoLog("close");
    opened_.store(false, std::memory_order_release);
}

const std::vector<Byte>& VitaDecoder::rgba() const {
    if (currentSlot_ >= 0 && currentSlot_ < kSlotCount && !currentExternal_)
        return rgbaSlots_[currentSlot_];
    return rgba_;
}

const Byte* VitaDecoder::framePixels(std::uint32_t* stride) const {
    if (stride) *stride = currentStride_;
    return currentSlot_ >= 0 ? currentPixels_ : nullptr;
}

bool VitaDecoder::frame(double seconds) {
    pv::watchdog::Scope requestScope("video/request");
    if (waitsForRing_) {
        std::string why;
        ring_ = takeRing(why);
        if (!ring_) return false;
        waitsForRing_ = false;
        videoLog("got a ring");
        if (!startThread()) {
            opened_.store(false, std::memory_order_release);
            releaseOutputMain();
            fail("video thread create failed");
        }
        return false;
    }
    if (!opened_.load(std::memory_order_acquire) ||
        failed_.load(std::memory_order_acquire) ||
        !parsed_.load(std::memory_order_acquire))
        return false;
    const auto& samples = movie_.samples();
    if (samples.empty()) return false;
    const double t = seconds < 0.0 ? 0.0 : seconds;
    const std::size_t target = movie_.sampleAt(t);
    bool newGen = !haveLastReq_ || target < lastReqSample_;
    if (!newGen && samples[target].time - samples[lastReqSample_].time > 1.0) newGen = true;
    std::uint64_t gen = reqGen_.load(std::memory_order_relaxed);
    const bool moving = !haveLastReq_ || target != lastReqSample_;
    haveLastReq_ = true;
    lastReqSample_ = target;
    // Publish the sample before the generation so the worker never sees a new seek
    // request paired with the previous sample index.
    reqSample_.store(target, std::memory_order_release);
    if (newGen) {
        ++gen;
        reqGen_.store(gen, std::memory_order_release);
    }
    const std::uint64_t now = nowUs();
    reqTimeUs_.store(now, std::memory_order_release);
    reqValid_.store(true, std::memory_order_release);
    if (!background_.load(std::memory_order_relaxed) && moving)
        gForegroundUntil.store(now + kFreshUs, std::memory_order_release);

    const std::uint64_t targetTs = sampleTicksMain(samples[target]);
    int bestSameLe = -1, bestAnyLe = -1, bestSameFuture = -1, bestAnyFuture = -1;
    int chosen = -1;
    {
        SpinGuard lk(slotLock_);
        for (int i = 0; i < kSlotCount; ++i) {
            const Slot& s = slots_[i];
            if (s.state != 2 || !s.pixels) continue;
            const bool sameGen = s.gen == gen;
            if (s.ptsTs <= targetTs) {
                if (sameGen && (bestSameLe < 0 || s.ptsTs > slots_[bestSameLe].ptsTs)) bestSameLe = i;
                if (bestAnyLe < 0 || s.ptsTs > slots_[bestAnyLe].ptsTs) bestAnyLe = i;
            } else {
                if (sameGen && (bestSameFuture < 0 || s.ptsTs < slots_[bestSameFuture].ptsTs))
                    bestSameFuture = i;
                if (bestAnyFuture < 0 || s.ptsTs < slots_[bestAnyFuture].ptsTs) bestAnyFuture = i;
            }
        }
        // Without a frame of this pass the picture on the screen stays (R081: a loop used to
        // jump some frames back before it started again).
        const bool shown = currentSlot_ >= 0 && slots_[currentSlot_].state == 2 && slots_[currentSlot_].pixels == currentPixels_;
        chosen = bestSameLe >= 0 ? bestSameLe :
                 bestSameFuture >= 0 ? bestSameFuture :
                 shown ? currentSlot_ :
                 bestAnyLe >= 0 ? bestAnyLe : bestAnyFuture;
        if (chosen < 0) {
            currentSlot_ = -1;
            currentPixels_ = nullptr;
            currentStride_ = 0;
            currentExternal_ = false;
            return false;
        }
        Slot& s = slots_[chosen];
        s.usedSerial = pv::gfx::frameSerial();
        currentSlot_ = chosen;
        currentExternal_ = s.external;
        currentPixels_ = s.pixels;
        currentGen_ = s.gen;
        currentStride_ = s.stride;
        framePts_ = double(s.ptsTs) / 90000.0;
    }
    return true;
}

bool VitaDecoder::hold() {
    if (currentSlot_ < 0 || !currentPixels_) return false;
    SpinGuard lk(slotLock_);
    Slot& s = slots_[currentSlot_];
    if (s.state != 2 || s.pixels != currentPixels_) return false;
    s.usedSerial = pv::gfx::frameSerial();
    return true;
}

} // namespace

bool externalFrameTexture(const void* pixels, std::uint32_t* stride) {
    if (!pixels) return false;
    SpinGuard lk(gExternalLock);
    for (int i = 0; i < gExternalCount; ++i) {
        if (gExternal[i].pixels == pixels) {
            if (stride) *stride = gExternal[i].stride;
            return true;
        }
    }
    return false;
}

std::unique_ptr<Decoder> createDecoder() { return std::make_unique<VitaDecoder>(); }

} // namespace pv::video

#endif // __vita__

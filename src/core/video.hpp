#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Portable MP4 (ISO BMFF) demultiplexer for the game's H.264 movies (R035).
// No platform headers: reads through an Input callback that may back onto a file,
// the owner's PAK (Pak::readRange) or memory. Parses moov/mvhd/trak/tkhd/mdhd/hdlr/
// stbl (stsd avcC, stts, ctts, stsc, stsz, stco/co64, stss) and turns the video
// sample table into H.264 NAL access units (Annex B) with SPS/PPS and timestamps.
// The PC test decodes the same bytes with Media Foundation; PS Vita is expected to
// feed the same NAL packets to sceAvcdec.
namespace pv::video {

using Byte = unsigned char;

struct Input {
    void* context = nullptr;
    bool (*read)(void* context, std::uint64_t offset, Byte* dst, std::uint32_t len) = nullptr;
    std::uint64_t size = 0;
    bool range(std::uint64_t offset, Byte* dst, std::uint32_t len) const {
        return read && (offset <= size) && (len <= size - offset) && read(context, offset, dst, len);
    }
};

enum class Codec { none, h264, hevc, vp9, other };

struct VideoTrack {
    std::uint32_t trackId = 0;
    std::uint32_t timescale = 0;
    std::uint64_t durationTicks = 0;
    double duration = 0;                     // mdhd duration / timescale
    std::uint32_t width = 0, height = 0;     // tkhd / stsd display size
    std::uint32_t spsWidth = 0, spsHeight = 0; // cropped SPS size
    std::uint32_t macroblockWidth = 0, macroblockHeight = 0; // coded size (multiple of 16)
    std::uint32_t sampleCount = 0, keyframes = 0;
    double fps = 0;
    std::uint32_t maxRefFrames = 0;
    Codec codec = Codec::none;
    std::uint32_t profile = 0, level = 0;
    std::uint8_t lengthSize = 0;             // NAL length prefix size (avcC lengthSizeMinusOne+1)
    std::string codecName;                   // avc1, avc3, hvc1, hev1, vp09...
    std::vector<Byte> sps, pps;              // NAL units including the NAL header byte
    std::vector<Byte> configAnnexB;          // SPS/PPS as Annex B start-code packets
};

struct AudioTrack {
    bool present = false;
    std::uint32_t trackId = 0;
    std::uint32_t timescale = 0;
    std::uint64_t durationTicks = 0;
    double duration = 0;
    std::uint32_t sampleCount = 0;
    std::uint32_t channels = 0, sampleRate = 0;
    std::uint32_t objectType = 0;            // MPEG-4 objectTypeIndication (0x40 = AAC)
    std::uint32_t audioObjectType = 0;       // AAC AudioSpecificConfig (2 = AAC-LC)
    std::uint32_t samplingIndex = 0;         // ASC samplingFrequencyIndex (3 = 48000 Hz)
    std::uint32_t channelConfig = 0;         // ASC channelConfiguration (2 = stereo)
    std::vector<Byte> config;                // AudioSpecificConfig (esds DecoderSpecificInfo)
    std::string codecName;                   // mp4a, ac-3...
};

struct Sample {
    std::uint64_t offset = 0;                // file byte offset of the sample data
    std::uint32_t size = 0;
    std::int64_t dts = 0, pts = 0;           // in track timescale
    double time = 0;                         // pts seconds
    double dtsSeconds = 0;
    double duration = 0;                     // seconds
    bool key = false;
};

struct Packet {
    double time = 0;                         // presentation time, seconds
    double dts = 0;
    double duration = 0;
    bool key = false;
    std::uint32_t nals = 0;                  // number of NAL units in annexB (including SPS/PPS)
    std::vector<Byte> annexB;                // start-code separated NAL units; key frames include SPS/PPS
};

class Mp4 {
public:
    // Opens the container: finds moov/mvhd, the first video and audio tracks, parses stsd/codec
    // config and expands the video sample table. Returns false and sets error() on failure.
    bool open(const Input& input);
    bool isOpen() const { return opened; }
    const std::string& error() const { return lastError; }
    const Input& input() const { return in; }
    std::uint64_t fileSize() const { return in.size; }

    double duration() const { return movieDuration; }       // mvhd duration / timescale
    std::uint32_t movieTimescale() const { return mvhdTimescale; }
    std::uint64_t movieDurationTicks() const { return mvhdDurationTicks; }
    bool hasVideo() const { return hasVideoTrack; }
    bool hasAudio() const { return audio.present; }
    const VideoTrack& video() const { return vt; }
    const AudioTrack& audioTrack() const { return audio; }
    const std::vector<Sample>& samples() const { return videoSamples; }

    // Index of the sample shown at time t (last sample with pts <= t, or 0 before the first).
    std::size_t sampleAt(double seconds) const;
    // Raw sample payload (H.264: big-endian length-prefixed NAL units).
    bool readSample(std::size_t index, std::vector<Byte>& out) const;
    // Audio sample table (AAC: one raw access unit per sample) built from the audio stbl.
    const std::vector<Sample>& audioSamples() const { return audioTrackSamples; }
    std::size_t audioSampleAt(double seconds) const;
    bool readAudioSample(std::size_t index, std::vector<Byte>& out) const;
    // Builds an ADTS byte stream from the audio samples using the AudioSpecificConfig
    // (AAC-LC raw samples -> complete ADTS frames, 7-byte header, no CRC). Optional cancel
    // flag (R070, Vita background prep) aborts between samples.
    bool audioAdts(std::vector<Byte>& out, const std::atomic<bool>* cancel = nullptr) const;
    // Builds an Annex B access unit for one sample: 4-byte start codes, NAL units
    // length-prefix decoded, and SPS/PPS prepended for key frames when not already present.
    // Timestamps are presentation time (cts applied) and dts, in seconds.
    bool packet(std::size_t index, Packet& out, bool withCodecConfig = true) const;

    // Parses the avcC configuration NAL units directly (also useful for inspection).
    static bool parseAvcc(const std::vector<Byte>& avcc, std::vector<Byte>& sps,
                          std::vector<Byte>& pps, std::uint8_t& lengthSize,
                          std::uint32_t& profile, std::uint32_t& level);

private:
    Input in{};
    bool opened = false;
    mutable std::string lastError;
    double movieDuration = 0;
    std::uint32_t mvhdTimescale = 0;
    std::uint64_t mvhdDurationTicks = 0;
    bool hasVideoTrack = false;
    VideoTrack vt;
    AudioTrack audio;
    std::vector<Sample> videoSamples;
    std::vector<Sample> audioTrackSamples;
    bool fail(const std::string& message);
};

// Platform video decoder (R035): MP4 bytes/stream -> RGBA frame at a time. One current
// frame is kept in RGBA; calls with increasing time read samples sequentially and only
// rewind/loop (or a large forward jump) seeks. maxWidth/maxHeight downscale the output
// without changing the video aperture reported by videoWidth()/videoHeight().
// The Windows implementation uses Media Foundation (video_mf.cpp); the PS Vita one uses
// sceAvcdec (video_vita.cpp, __vita__ only).
class Decoder {
public:
    virtual ~Decoder() = default;
    // The Input callback context must stay alive until the decoder is destroyed/closed.
    virtual bool open(const Input& source, std::uint32_t maxWidth = 0, std::uint32_t maxHeight = 0) = 0;
    virtual bool open(const std::vector<Byte>& bytes, std::uint32_t maxWidth = 0,
                      std::uint32_t maxHeight = 0) = 0;
    // Decodes the frame shown at seconds (last sample with pts <= seconds).
    virtual bool frame(double seconds) = 0;
    virtual bool isOpen() const = 0;
    // Shows the frame of the last successful frame() call again without asking for another one:
    // a movie that has ended while the next one has no picture yet (R081).
    virtual bool hold() { return framePixels() != nullptr; }
    // False while framePixels() still shows an earlier pass or place of the movie (R081).
    virtual bool current() const { return true; }
    // Hints for a decoder with a thread of its own (R081). loop: after the last frame the movie
    // starts again. background: gives the hardware up while another movie is playing.
    virtual void setLoop(bool) {}
    virtual void setBackground(bool) {}
    virtual const std::vector<Byte>& rgba() const = 0; // width()*height()*4, RGBA8
    // R074: current RGBA frame pointer (row-major, top-down). On PS Vita hardware the
    // pixels may live directly in GXM-mapped decoder memory; PC/fallback returns rgba().
    virtual const Byte* framePixels(std::uint32_t* stride = nullptr) const {
        if (stride) *stride = width() * 4;
        return rgba().data();
    }
    virtual std::uint32_t width() const = 0;           // current RGBA frame size
    virtual std::uint32_t height() const = 0;
    virtual std::uint32_t videoWidth() const = 0;      // movie aperture (cropped) width
    virtual std::uint32_t videoHeight() const = 0;
    virtual double duration() const = 0;
    virtual double frameTime() const = 0;              // pts of the current frame
    virtual const std::string& error() const = 0;
};

std::unique_ptr<Decoder> createDecoder();

// ---- Movie file overrides (R037, portable) --------------------------------------------
// Directory with re-encoded replacements for PAK movies (H.264 Main@3.1 <=960x540 made by
// tools/vita_video.py). Empty when disabled. PS Vita: "ux0:data/PukeyVita/video/";
// other platforms: environment variable PV_VIDEO_DIR (empty when unset), with a trailing '/'.
const std::string& overrideDir();
// Looks for a replacement of a PAK movie path ("PUKEY_GODDESS_SHOT_TRICK/Content/<rel>")
// at overrideDir() + <rel>. When the file exists, sets `path` (full file path) and
// `relative` (path below the override directory) and emits "video override <relative>"
// once per PAK path through the trace sink; otherwise returns false silently.
bool findOverride(const std::string& pakPath, std::string& path,
                  std::string* relative = nullptr);
// Local file opened for pv::video::Input range reads (override movies, R037).
class FileSource {
public:
    FileSource() = default;
    ~FileSource();
    FileSource(const FileSource&) = delete;
    FileSource& operator=(const FileSource&) = delete;
    bool open(const std::string& path);
    void close();
    std::uint64_t size() const { return size_; }
    bool read(std::uint64_t offset, Byte* dst, std::uint32_t len);
    Input input();
    std::uint32_t bufferBytes = 256u * 1024u;       // read at once; less to look at the header only
private:
    static bool readThunk(void* context, std::uint64_t offset, Byte* dst, std::uint32_t len);
    bool fillBuffer(std::uint64_t offset);
    std::FILE* file_ = nullptr;
    std::uint64_t size_ = 0, pos_ = 0;
    // R070/R074: 256 KiB read cache. Movie demux reads consecutive sample ranges; on the
    // Vita memory card every small fseek/fread costs milliseconds.
    std::vector<Byte> buf_;
    std::uint64_t bufStart_ = 0;
    std::uint32_t bufLen_ = 0;
};
// Diagnostic sink for decoder/override messages (set by Media::attach; thread-unsafe like
// the rest of the engine).
void setTrace(std::function<void(const std::string&)> sink);
void trace(const std::string& message);

#ifdef __vita__
// R074: GXM-mapped video frame lookup for the Vita backend. Returns true when `pixels`
// belongs to an external frame registered by the background decoder and fills its row
// stride in bytes. Defined in video_vita.cpp; never called on PC.
bool externalFrameTexture(const void* pixels, std::uint32_t* stride);
#endif

} // namespace pv::video

// check_video <Paks> <schema> <asset|file> <time> <out.png> (R035)
// Resolves an Unreal asset (FileMediaSource or an asset holding one, e.g. DA_FamAnim_*)
// or a direct PAK/local .mp4 path, demultiplexes it with the portable pv::video::Mp4
// parser, decodes the frame at <time> seconds through pv::video::Decoder (Media Foundation
// on Windows) and writes an RGBA8 PNG using tests/png.hpp. Without arguments it does
// nothing (CTest smoke).
#include "core/audio.hpp"
#include "core/mount.hpp"
#include "core/video.hpp"
#include "png.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using pv::io::Byte;
using pv::io::Mount;
using pv::io::Objects;
using pv::io::Value;

namespace {

bool endsWith(const std::string& s, const std::string& tail) {
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

bool readAllFile(const std::string& path, std::vector<Byte>& out) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END)) { std::fclose(f); return false; }
    const long n = std::ftell(f);
    if (n < 0 || std::fseek(f, 0, SEEK_SET)) { std::fclose(f); return false; }
    out.resize(std::size_t(n));
    const bool ok = out.empty() || std::fread(out.data(), 1, out.size(), f) == out.size();
    std::fclose(f);
    return ok;
}

bool memRead(void* context, std::uint64_t offset, pv::video::Byte* dst, std::uint32_t len) {
    const auto* bytes = static_cast<const std::vector<Byte>*>(context);
    if (offset > bytes->size() || len > bytes->size() - offset) return false;
    if (len) std::memcpy(dst, bytes->data() + offset, len);
    return true;
}

bool findFileSource(const Objects& o, int object, std::string& filePath) {
    if (object < 0 || std::size_t(object) >= o.all.size()) return false;
    const pv::io::Object& ob = o.all[std::size_t(object)];
    if (ob.cls != "FileMediaSource" && ob.cls != "BaseMediaSource" && !o.isA(ob.cls, "BaseMediaSource"))
        return false;
    if (const Value* fp = o.property(object, "FilePath")) {
        if (!fp->s.empty()) {
            filePath = fp->s;
            return true;
        }
    }
    return false;
}

bool findMovieInValue(const Objects& o, const Value& v, std::string& filePath, int depth) {
    if (depth > 12) return false;
    if (v.kind == pv::io::Kind::object && v.object >= 0) {
        if (findFileSource(o, v.object, filePath)) return true;
    }
    if (v.kind == pv::io::Kind::softObject && v.object >= 0) {
        if (findFileSource(o, v.object, filePath)) return true;
    }
    if (!v.s.empty() && endsWith(v.s, ".mp4")) {
        filePath = v.s;
        return true;
    }
    for (const auto& it : v.items)
        if (findMovieInValue(o, it, filePath, depth + 1)) return true;
    return false;
}

struct Resolved {
    std::vector<Byte> bytes;
    std::string description;
    std::string error;
};

Resolved resolveInput(const std::string& paks, const std::string& schema, const std::string& arg) {
    Resolved result;
    // 1. Existing local file (e.g. an extracted mp4).
    if (arg.empty() || arg[0] != '/') {
        if (readAllFile(arg, result.bytes)) {
            result.description = "file " + arg;
            return result;
        }
    }
    // 2. PAK file or /Game/... asset: needs the game mount (static: Mount owns ~1 MiB tables).
    static Mount mount;
    mount.begin(paks.c_str(), schema.c_str());
    while (mount.step()) {}
    if (mount.report().phase != pv::io::Phase::mounted || !mount.objects()) {
        result.error = "cannot mount Paks with schema";
        return result;
    }
    if (!arg.empty() && arg[0] == '/') {
        // /Game/.../Asset or /Game/.../Asset.Asset
        std::string package = arg;
        const std::size_t slash = arg.rfind('/');
        const std::size_t dot = arg.rfind('.');
        if (dot != std::string::npos && (slash == std::string::npos || dot > slash))
            package = arg.substr(0, dot);
        if (mount.require(package) != pv::io::Status::ok) {
            result.error = "cannot load asset package " + package;
            return result;
        }
        const Objects& objects = *mount.objects();
        std::string filePath;
        // Prefer the package's own FileMediaSource export, then walk its objects' properties.
        for (std::size_t k = 0; k < objects.all.size() && filePath.empty(); ++k) {
            if (objects.all[k].package != package) continue;
            if (findFileSource(objects, int(k), filePath)) break;
        }
        for (std::size_t k = 0; k < objects.all.size() && filePath.empty(); ++k) {
            if (objects.all[k].package != package) continue;
            for (const auto& prop : objects.all[k].props)
                if (findMovieInValue(objects, prop, filePath, 0)) break;
        }
        if (filePath.empty()) {
            result.error = "no FileMediaSource MediaSource/FilePath found in " + package;
            return result;
        }
        std::string relative = filePath;
        if (relative.compare(0, 2, "./") == 0) relative = relative.substr(2);
        const std::string pakPath = "PUKEY_GODDESS_SHOT_TRICK/Content/" + relative;
        // R037: re-encoded replacement under pv::video::overrideDir() (PV_VIDEO_DIR on PC).
        std::string overridePath;
        if (pv::video::findOverride(pakPath, overridePath) && readAllFile(overridePath, result.bytes)) {
            result.description = arg + " -> " + overridePath + " (override)";
            return result;
        }
        if (mount.pakFile(pakPath, result.bytes) != pv::io::Status::ok) {
            result.error = "PAK file not found: " + pakPath + " (from " + filePath + ")";
            return result;
        }
        result.description = arg + " -> " + pakPath;
        return result;
    }
    // 3. Direct PAK path ("PUKEY_GODDESS_SHOT_TRICK/Content/..." or "Bacchus/...").
    std::vector<std::string> candidates;
    candidates.push_back(arg);
    if (arg.compare(0, 5, "Bacch") == 0)
        candidates.push_back("PUKEY_GODDESS_SHOT_TRICK/Content/" + arg);
    if (arg.compare(0, 8, "Content/") == 0)
        candidates.push_back("PUKEY_GODDESS_SHOT_TRICK/" + arg);
    for (const auto& candidate : candidates) {
        std::string pakPath = candidate;
        if (pakPath.compare(0, 8, "Content/") == 0)
            pakPath = "PUKEY_GODDESS_SHOT_TRICK/" + pakPath;
        else if (pakPath.compare(0, 7, "Bacchus") == 0)
            pakPath = "PUKEY_GODDESS_SHOT_TRICK/Content/" + pakPath;
        std::string overridePath;
        if (pv::video::findOverride(pakPath, overridePath) && readAllFile(overridePath, result.bytes)) {
            result.description = arg + " -> " + overridePath + " (override)";
            return result;
        }
        if (mount.pakFile(pakPath, result.bytes) == pv::io::Status::ok) {
            result.description = "pak " + pakPath;
            return result;
        }
    }
    result.error = "not a local file, asset or PAK path: " + arg;
    return result;
}

std::string h264ProfileName(std::uint32_t p) {
    switch (p) {
    case 66: return "Baseline";
    case 77: return "Main";
    case 88: return "Extended";
    case 100: return "High";
    case 110: return "High10";
    case 122: return "High422";
    case 244: return "High444";
    default: return "profile=" + std::to_string(p);
    }
}

std::string aacName(std::uint32_t aot) {
    switch (aot) {
    case 1: return "AAC-Main";
    case 2: return "AAC-LC";
    case 3: return "AAC-SSR";
    case 4: return "AAC-LTP";
    case 5: return "HE-AAC";
    case 29: return "HE-AACv2";
    default: return "AOT=" + std::to_string(aot);
    }
}

bool writeWav16(const std::string& path, const std::vector<std::int16_t>& pcm, int channels, int rate) {
    if (channels < 1 || channels > 2 || rate <= 0) return false;
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    auto u16 = [&](unsigned v) { std::fputc(v & 0xff, f); std::fputc((v >> 8) & 0xff, f); };
    auto u32 = [&](std::uint32_t v) {
        for (int k = 0; k < 4; ++k) std::fputc((v >> (8 * k)) & 0xff, f);
    };
    const std::uint32_t dataBytes = std::uint32_t(pcm.size() * 2);
    std::fwrite("RIFF", 1, 4, f);
    u32(36 + dataBytes);
    std::fwrite("WAVE", 1, 4, f);
    std::fwrite("fmt ", 1, 4, f);
    u32(16);
    u16(1);                       // PCM
    u16(unsigned(channels));
    u32(std::uint32_t(rate));
    u32(std::uint32_t(rate * channels * 2));
    u16(unsigned(channels * 2));
    u16(16);
    std::fwrite("data", 1, 4, f);
    u32(dataBytes);
    if (dataBytes) std::fwrite(pcm.data(), 1, dataBytes, f);
    const bool ok = std::ferror(f) == 0;
    std::fclose(f);
    return ok;
}

std::string bytesHex(const std::vector<Byte>& v) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    for (Byte b : v) {
        if (!s.empty()) s += ' ';
        s += digits[b >> 4];
        s += digits[b & 15];
    }
    return s;
}

std::string nalTypes(const std::vector<Byte>& annexB) {
    std::string out;
    std::size_t at = 0;
    while (at + 4 <= annexB.size()) {
        if (annexB[at] == 0 && annexB[at + 1] == 0 && annexB[at + 2] == 0 && annexB[at + 3] == 1) {
            at += 4;
            if (at < annexB.size()) {
                const unsigned type = annexB[at] & 0x1f;
                if (!out.empty()) out += ',';
                out += std::to_string(type);
            }
        }
        ++at;
    }
    return out;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 6) {
        std::puts("usage: check_video <Paks> <schema> <asset|file> <time> <out.png>");
        std::puts("       check_video <Paks> <schema> --audio <out.wav> <asset|file>");
        return 0; // CTest smoke without arguments
    }
    const std::string paks = argv[1];
    const std::string schema = argv[2];
    std::string audioWav;
    std::vector<std::string> positional;
    for (int i = 3; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--audio") && i + 1 < argc) {
            audioWav = argv[++i];
        } else if (std::strncmp(argv[i], "--", 2) != 0) {
            positional.push_back(argv[i]);
        }
    }
    if (!audioWav.empty()) {
        if (positional.empty()) {
            std::puts("error: --audio needs a movie asset or file");
            return 1;
        }
        const std::string target = positional[0];
        pv::video::setTrace([](const std::string& line) { std::printf("%s\n", line.c_str()); });
        Resolved resolved = resolveInput(paks, schema, target);
        if (!resolved.error.empty()) {
            std::printf("error: %s\n", resolved.error.c_str());
            return 1;
        }
        std::printf("input: %s (%zu bytes)\n", resolved.description.c_str(), resolved.bytes.size());
        pv::video::Mp4 mp4;
        pv::video::Input input;
        input.context = &resolved.bytes;
        input.read = memRead;
        input.size = resolved.bytes.size();
        if (!mp4.open(input)) {
            std::printf("demux error: %s\n", mp4.error().c_str());
            return 1;
        }
        std::printf("demux: mvhd %.3f s, video samples %zu\n", mp4.duration(), mp4.samples().size());
        if (!mp4.hasAudio()) {
            std::printf("error: no audio track\n");
            return 1;
        }
        const pv::video::AudioTrack& at = mp4.audioTrack();
        std::printf("demux: audio %s %s (objectType 0x%x, AOT %u, sfi %u, chcfg %u) "
                    "%u ch %u Hz, samples %u, track %.6f s, config [%s]\n",
                    at.codecName.c_str(), aacName(at.audioObjectType).c_str(), at.objectType,
                    at.audioObjectType, at.samplingIndex, at.channelConfig, at.channels,
                    at.sampleRate, at.sampleCount, at.duration, bytesHex(at.config).c_str());
        std::printf("demux: audio table %zu samples, first pts %.6f s, last pts %.6f s\n",
                    mp4.audioSamples().size(),
                    mp4.audioSamples().empty() ? 0.0 : mp4.audioSamples().front().time,
                    mp4.audioSamples().empty() ? 0.0 : mp4.audioSamples().back().time);
        std::vector<Byte> adts;
        if (!mp4.audioAdts(adts)) {
            std::printf("error: cannot build ADTS stream\n");
            return 1;
        }
        pv::audio::Decoded decoded;
        if (!pv::audio::decodeAacAdts(adts.data(), adts.size(), int(at.channels), int(at.sampleRate),
                                      at.config, 0, 0, decoded)) {
            std::printf("error: AAC decode failed (%zu ADTS bytes)\n", adts.size());
            return 1;
        }
        const std::uint64_t expected = at.duration > 0
            ? std::uint64_t(std::llround(at.duration * 48000.0))
            : (std::uint64_t(at.sampleCount) * 1024);
        const std::size_t rawFrames = decoded.frames();
        const std::size_t ch = decoded.channels > 0 ? std::size_t(decoded.channels) : 1;
        if (expected > 0) {
            const std::size_t want = std::size_t(expected) * ch;
            if (decoded.pcm.size() > want) decoded.pcm.resize(want);
            else if (decoded.pcm.size() < want) decoded.pcm.resize(want, 0);
        }
        double sum = 0.0;
        int peak = 0;
        for (std::int16_t s : decoded.pcm) {
            sum += double(s) * double(s);
            const int a = s < 0 ? -int(s) : int(s);
            if (a > peak) peak = a;
        }
        const double rms = decoded.pcm.empty() ? 0.0 : std::sqrt(sum / double(decoded.pcm.size()));
        const double rmsDb = rms > 0.0 ? 20.0 * std::log10(rms / 32768.0) : -999.0;
        const double peakDb = peak > 0 ? 20.0 * std::log10(double(peak) / 32768.0) : -999.0;
        std::printf("audio: decoded %zu frames (%zu ch, %d Hz); track duration %.6f s = %llu frames; "
                    "diff %+lld frames (%.3f ms)\n",
                    rawFrames, ch, decoded.rate, at.duration, static_cast<unsigned long long>(expected),
                    static_cast<long long>(rawFrames) - static_cast<long long>(expected),
                    (double(static_cast<long long>(rawFrames) - static_cast<long long>(expected)) / 48.0));
        std::printf("audio: frames %zu, rms %.2f dBFS, peak %.2f dBFS (sample %d), adts %zu bytes, "
                    "\"%s\"\n",
                    decoded.frames(), rmsDb, peakDb, peak, adts.size(), audioWav.c_str());
        if (!writeWav16(audioWav, decoded.pcm, decoded.channels, decoded.rate)) {
            std::printf("error: cannot write %s\n", audioWav.c_str());
            return 1;
        }
        return 0;
    }
    if (positional.size() < 3) {
        std::puts("usage: check_video <Paks> <schema> <asset|file> <time> <out.png>");
        return 1;
    }
    const std::string target = positional[0];
    const double time = std::atof(positional[1].c_str());
    const std::string outPng = positional[2];
    pv::video::setTrace([](const std::string& line) { std::printf("%s\n", line.c_str()); });
    Resolved resolved = resolveInput(paks, schema, target);
    if (!resolved.error.empty()) {
        std::printf("error: %s\n", resolved.error.c_str());
        return 1;
    }
    std::printf("input: %s (%zu bytes)\n", resolved.description.c_str(), resolved.bytes.size());
    pv::video::Mp4 mp4;
    pv::video::Input input;
    input.context = &resolved.bytes;
    input.read = memRead;
    input.size = resolved.bytes.size();
    if (!mp4.open(input)) {
        std::printf("demux error: %s\n", mp4.error().c_str());
        return 1;
    }
    const pv::video::VideoTrack& vt = mp4.video();
    std::printf("demux: mvhd %.3f s, video %s %s@%.1f %ux%u (coded %ux%u, SPS %ux%u), fps %.3f, "
                "samples %u, keyframes %u, refs %u, lengthSize %u\n",
                mp4.duration(), vt.codecName.c_str(), h264ProfileName(vt.profile).c_str(),
                double(vt.level) / 10.0, vt.width, vt.height, vt.macroblockWidth, vt.macroblockHeight,
                vt.spsWidth, vt.spsHeight, vt.fps, vt.sampleCount, vt.keyframes, vt.maxRefFrames,
                unsigned(vt.lengthSize));
    if (mp4.hasAudio()) {
        const pv::video::AudioTrack& at = mp4.audioTrack();
        std::printf("demux: audio %s %s (objectType 0x%x, AOT %u) %u ch %u Hz, samples %u\n",
                    at.codecName.c_str(), aacName(at.audioObjectType).c_str(), at.objectType,
                    at.audioObjectType, at.channels, at.sampleRate, at.sampleCount);
    } else {
        std::printf("demux: audio none\n");
    }
    const std::size_t index = mp4.sampleAt(time);
    pv::video::Packet packet;
    if (!mp4.packet(index, packet, true)) {
        std::printf("demux packet error: %s\n", mp4.error().c_str());
        return 1;
    }
    std::printf("demux: sample %zu at %.3f s (requested %.3f), dts %.3f, dur %.3f, key %s: "
                "%u NALs, %zu bytes Annex B [%s]\n",
                index, packet.time, time, packet.dts, packet.duration, packet.key ? "yes" : "no",
                packet.nals, packet.annexB.size(), nalTypes(packet.annexB).c_str());

    std::unique_ptr<pv::video::Decoder> decoder = pv::video::createDecoder();
    if (!decoder) {
        std::printf("decode error: no video decoder on this platform\n");
        return 1;
    }
    if (!decoder->open(input)) {
        std::printf("decode error: %s\n", decoder->error().c_str());
        return 1;
    }
    // Clamp to the last presentation time so a request beyond the end still yields the final picture.
    double decodeTime = time < 0 ? 0.0 : time;
    if (!mp4.samples().empty() && decodeTime > mp4.samples().back().time)
        decodeTime = mp4.samples().back().time;
    if (!decoder->frame(decodeTime)) {
        std::printf("decode error: %s\n", decoder->error().c_str());
        return 1;
    }
    const std::uint32_t width = decoder->width();
    const std::uint32_t height = decoder->height();
    const std::vector<Byte>& rgba = decoder->rgba();
    if (rgba.size() != std::size_t(width) * height * 4) {
        std::printf("decode error: RGBA buffer size %zu for %ux%u\n", rgba.size(), width, height);
        return 1;
    }
    if (!pvtest::png(outPng.c_str(), rgba.data(), width, height)) {
        std::printf("write error: %s\n", outPng.c_str());
        return 1;
    }
    std::printf("decoded: frame at %.3f s (requested %.3f, pts %.3f s), %ux%u -> %s\n",
                decodeTime, time, decoder->frameTime(), width, height, outPng.c_str());
    return 0;
}

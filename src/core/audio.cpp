// Audio mixer and game glue (R038). Platform independent: IMA ADPCM WAV decoder, manifest,
// mixer, SoundWave/SoundCue resolution through the Blueprint objects, ChobiScript commands.
#include "core/audio.hpp"
#include "core/memstat.hpp"
#include "core/vm.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#ifndef __vita__
#include <chrono>
#include <thread>
#endif

namespace pv::audio {
namespace {

const int kIndexTable[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

const int kStepTable[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253,
    279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166,
    1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026,
    4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

inline std::uint16_t rd16(const std::uint8_t* p) {
    return std::uint16_t(p[0] | (std::uint16_t(p[1]) << 8));
}
inline std::uint32_t rd32(const std::uint8_t* p) {
    return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) |
           (std::uint32_t(p[3]) << 24);
}

// One step of IMA ADPCM for every step index and code: the change of the sample and the next index
// (R081: a second of stereo took the console 50 ms sample by sample, in the middle of a frame).
struct ImaTable {
    std::int32_t diff[89 * 16];
    std::uint8_t next[89 * 16];
    ImaTable() {
        for (int index = 0; index < 89; ++index) for (int code = 0; code < 16; ++code) {
            const int step = kStepTable[index];
            int d = step >> 3;
            if (code & 1) d += step >> 2;
            if (code & 2) d += step >> 1;
            if (code & 4) d += step;
            diff[index * 16 + code] = (code & 8) ? -d : d;
            next[index * 16 + code] = std::uint8_t(std::max(0, std::min(88, index + kIndexTable[code & 7])));
        }
    }
};

const ImaTable& imaTable() {
    static const ImaTable table;
    return table;
}

void finishLength(Decoded& out, std::uint64_t expectedSamples) {
    if (expectedSamples > 0) {
        const std::size_t want = std::size_t(expectedSamples) * std::size_t(out.channels);
        if (out.pcm.size() > want) out.pcm.resize(want);
        else if (out.pcm.size() < want) out.pcm.resize(want, 0);
    }
}

bool decodePcmBytes(const std::uint8_t* data, std::size_t size, int format, int channels,
                    int bits, Decoded& out) {
    if (channels < 1 || channels > 2) return false;
    out.channels = channels;
    out.rate = kRate;
    out.pcm.clear();
    if (format == 1 && bits == 16) {
        const std::size_t n = (size / 2) * 2;
        out.pcm.resize(n / 2);
        for (std::size_t i = 0; i < out.pcm.size(); ++i)
            out.pcm[i] = std::int16_t(rd16(data + i * 2));
        return true;
    }
    if (format == 1 && bits == 8) {
        out.pcm.resize(size);
        for (std::size_t i = 0; i < size; ++i)
            out.pcm[i] = std::int16_t((int(data[i]) - 128) * 256);
        return true;
    }
    return false;
}

bool decodeAdpcmBytes(const std::uint8_t* data, std::size_t size, int channels, int blockAlign,
                      Decoded& out) {
    if (channels < 1 || channels > 2 || blockAlign < 4 * channels || blockAlign % (4 * channels))
        return false;
    out.channels = channels;
    out.rate = kRate;
    out.pcm.clear();
    const std::size_t header = std::size_t(4 * channels);
    const std::size_t group = std::size_t(4 * channels);
    const std::size_t groups = (std::size_t(blockAlign) - header) / group;
    const std::size_t framesPerBlock = 1 + groups * 8;
    if (framesPerBlock == 0) return false;
    const std::size_t blocks = size / std::size_t(blockAlign);
    const ImaTable& table = imaTable();
    const std::size_t step = std::size_t(channels);
    out.pcm.resize(blocks * framesPerBlock * step);
    std::int16_t* to = out.pcm.data();
    for (std::size_t b = 0; b < blocks; ++b, to += framesPerBlock * step) {
        const std::uint8_t* blk = data + b * std::size_t(blockAlign);
        for (std::size_t c = 0; c < step; ++c) {
            const std::uint8_t* h = blk + c * 4;
            int pred = std::int16_t(rd16(h)), index = std::min<int>(h[2], 88);
            std::int16_t* o = to + c;
            *o = std::int16_t(pred);
            const std::uint8_t* p = blk + header + c * 4;
            for (std::size_t g = 0; g < groups; ++g, p += group) {
                std::uint32_t word = rd32(p);
                for (int i = 0; i < 8; ++i, word >>= 4) {
                    const std::uint32_t at = std::uint32_t(index) * 16u + (word & 15u);
                    pred += table.diff[at];
                    index = table.next[at];
                    if (pred > 32767) pred = 32767;
                    else if (pred < -32768) pred = -32768;
                    o += step;
                    *o = std::int16_t(pred);
                }
            }
        }
    }
    return true;
}

bool loadFile(const std::string& path, std::vector<std::uint8_t>& bytes) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    const std::streamoff n = f.tellg();
    if (n < 0) return false;
    f.seekg(0, std::ios::beg);
    bytes.resize(std::size_t(n));
    if (n > 0) f.read(reinterpret_cast<char*>(bytes.data()), n);
    return bool(f) || f.eof();
}


std::string rawPathOf(const pv::io::Value& v, int depth = 0) {
    if (depth > 6) return {};
    // SoftObjectPath inside a struct keeps s even when its kind is unknown (objects.cpp).
    if (v.kind != pv::io::Kind::structure && !v.s.empty()) return v.s;
    if (v.kind == pv::io::Kind::structure) {
        if (!v.s.empty()) return v.s;
        if (const pv::io::Value* p = v.field("Path")) {
            std::string s = rawPathOf(*p, depth + 1);
            if (!s.empty()) return s;
        }
        if (const pv::io::Value* p = v.field("Sound")) {
            std::string s = rawPathOf(*p, depth + 1);
            if (!s.empty()) return s;
        }
        for (const auto& it : v.items) {
            std::string s = rawPathOf(it, depth + 1);
            if (!s.empty() && (s.find('/') != std::string::npos || s.find("Bacchus") != std::string::npos))
                return s;
        }
    }
    return {};
}

bool looksSoundPath(const std::string& raw) {
    if (raw.empty() || raw == "None") return false;
    return raw.find("Audio/") != std::string::npos;
}

}  // namespace

std::string assetKey(const std::string& path) {
    std::string p = path;
    // Strip leading /Game/ (also /Content/ if ever seen).
    if (p.compare(0, 6, "/Game/") == 0) p.erase(0, 6);
    else if (p.compare(0, 9, "/Content/") == 0) p.erase(0, 9);
    // Strip the object suffix after the last '/': pkg.Asset or pkg.Outer.Asset.
    const auto slash = p.rfind('/');
    const auto dot = p.find('.', slash == std::string::npos ? 0 : slash + 1);
    if (dot != std::string::npos) p.erase(dot);
    return p;
}

Category categoryOfKey(const std::string& key) {
    const auto audio = key.find("Audio/");
    if (audio == std::string::npos) return Category::SE;
    const std::string rest = key.substr(audio + 6);
    const auto slash = rest.find('/');
    const std::string top = slash == std::string::npos ? rest : rest.substr(0, slash);
    if (top == "BGM") return Category::BGM;
    if (top == "Voice") return Category::Voice;
    if (top == "ME") return Category::ME;
    return Category::SE;
}

Category categoryOf(const ManifestEntry& e) { return e.category; }

bool decodeWavBytes(const std::uint8_t* data, std::size_t size, Decoded& out,
                    std::uint64_t expectedSamples) {
    if (size < 12 || std::memcmp(data, "RIFF", 4) != 0 || std::memcmp(data + 8, "WAVE", 4) != 0)
        return false;
    int format = 0, channels = 0, rate = 0, blockAlign = 0, bits = 0;
    bool haveFmt = false;
    const std::uint8_t* pcm = nullptr;
    std::size_t pcmSize = 0;
    std::size_t pos = 12;
    while (pos + 8 <= size) {
        const std::uint8_t* id = data + pos;
        const std::uint32_t chunk = rd32(data + pos + 4);
        const std::size_t body = pos + 8;
        if (body + chunk > size) break;
        if (std::memcmp(id, "fmt ", 4) == 0 && chunk >= 16) {
            format = rd16(data + body);
            channels = rd16(data + body + 2);
            rate = int(rd32(data + body + 4));
            blockAlign = rd16(data + body + 12);
            bits = rd16(data + body + 14);
            haveFmt = true;
        } else if (std::memcmp(id, "data", 4) == 0) {
            pcm = data + body;
            pcmSize = chunk;
        }
        pos = body + chunk + (chunk & 1);
        if (pcm && haveFmt) break;
    }
    if (!haveFmt || !pcm) return false;
    if (rate != kRate) return false;
    bool ok = false;
    if (format == 0x11) ok = decodeAdpcmBytes(pcm, pcmSize, channels, blockAlign, out);
    else ok = decodePcmBytes(pcm, pcmSize, format, channels, bits, out);
    if (ok) finishLength(out, expectedSamples);
    return ok;
}

bool decodeWav(const std::string& file, Decoded& out, std::uint64_t expectedSamples) {
    std::vector<std::uint8_t> bytes;
    if (!loadFile(file, bytes)) return false;
    pv::memstat::trackVector(bytes.data(), pv::memstat::Cat::audio, bytes.capacity(), 0, "wav_file");
    return decodeWavBytes(bytes.data(), bytes.size(), out, expectedSamples);
}

#if !defined(_WIN32) && !defined(__vita__)
bool decodeAacFile(const std::string&, int, std::uint64_t, Decoded&) { return false; }
bool decodeAacAdts(const std::uint8_t*, std::size_t, int, int, const std::vector<std::uint8_t>&,
                   int, std::uint64_t, Decoded&) { return false; }
#endif
#if !defined(__vita__)
std::shared_ptr<Stream> openStream(const std::string&, int, std::uint64_t, int) { return nullptr; }
std::shared_ptr<Stream> openStreamMemory(std::shared_ptr<std::vector<std::uint8_t>>, int,
                                         std::uint64_t, int) { return nullptr; }
#endif

Mixer& mixer() {
    static Mixer m;
    return m;
}

namespace {
std::size_t voiceFrames(const Mixer::Voice& v) {
    if (v.stream) return std::size_t(v.stream->frames());
    return v.data ? v.data->frames() : 0;
}
constexpr int kMixBlock = 256;
}  // namespace

bool audioOff() {
    static const bool off = [] {
        const char* v = std::getenv("PV_AUDIO_OFF");
        return v && v[0] && v[0] != '0';
    }();
    return off;
}

void Mixer::setDir(const std::string& dir) {
    std::lock_guard<MixerMutex> lk(mutex);
    if (audioDir == dir && manifestTried) return;
    audioDir = dir;
    manifestTried = false;
    manifest.clear();
    cache.clear();
}

const std::string& Mixer::dir() {
    std::lock_guard<MixerMutex> lk(mutex);
    if (audioDir.empty()) {
#ifdef __vita__
        audioDir = "ux0:data/PukeyVita/audio";
#else
        if (const char* e = std::getenv("PV_AUDIO_DIR"); e && e[0]) audioDir = e;
#endif
    }
    return audioDir;
}

namespace {
bool parseManifest(const std::string& dir, std::unordered_map<std::string, ManifestEntry>& out) {
    const std::string file = dir + (dir.empty() || dir.back() == '/' || dir.back() == '\\' ? "" : "/") +
                             "manifest.tsv";
    std::ifstream f(file);
    if (!f) return false;
    std::string line;
    bool first = true;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (first) { first = false; continue; }  // header
        std::istringstream ss(line);
        std::string path, fileCol, ch, samples, delay;
        if (!std::getline(ss, path, '\t')) continue;
        if (!std::getline(ss, fileCol, '\t')) continue;
        std::getline(ss, ch, '\t');
        std::getline(ss, samples, '\t');
        std::getline(ss, delay, '\t');
        ManifestEntry e;
        e.path = path;
        e.file = fileCol;
        e.channels = ch.empty() ? 0 : std::atoi(ch.c_str());
        e.samples = samples.empty() ? 0 : std::strtoull(samples.c_str(), nullptr, 10);
        e.delay = delay.empty() ? 0 : std::atoi(delay.c_str());
        e.category = categoryOfKey(path);
        out.emplace(path, std::move(e));
    }
    return true;
}
}  // namespace

bool Mixer::available() {
    entry(std::string());
    std::lock_guard<MixerMutex> lk(mutex);
    return !manifest.empty();
}

const ManifestEntry* Mixer::entry(const std::string& asset) {
    std::lock_guard<MixerMutex> lk(mutex);
    const std::string& d = dir();
    if (d.empty()) return nullptr;
    if (!manifestTried) {
        manifestTried = true;
        parseManifest(d, manifest);
    }
    const std::string key = assetKey(asset);
    auto it = manifest.find(key);
    return it == manifest.end() ? nullptr : &it->second;
}

std::shared_ptr<Decoded> Mixer::load(const std::string& asset, bool cacheIt) {
    const std::string key = assetKey(asset);
    ManifestEntry e;
    std::string base;
    {
        std::lock_guard<MixerMutex> lk(mutex);
        const ManifestEntry* found = entry(key);
        if (!found) return nullptr;
        e = *found;
        base = dir();
        if (cacheIt) {
            auto it = cache.find(key);
            if (it != cache.end()) return it->second;
        }
    }
    const std::string file = base + (base.empty() || base.back() == '/' || base.back() == '\\' ? "" : "/") + e.file;
    pv::watchdog::Scope loadScope("audio/load");
    auto data = std::make_shared<Decoded>();
    bool ok = false;
    if (e.file.size() >= 4 && e.file.compare(e.file.size() - 4, 4, ".aac") == 0)
        ok = decodeAacFile(file, e.delay, e.samples, *data);
    else
        ok = decodeWav(file, *data, e.samples);
    if (!ok) {
        std::lock_guard<MixerMutex> lk(mutex);
        ++missing;
        return nullptr;
    }
    if (e.channels > 0) data->channels = e.channels;
    pv::memstat::trackVector(data->pcm.data(), pv::memstat::Cat::audio,
                             data->pcm.capacity() * sizeof(std::int16_t), 1, "pcm");
    {
        std::lock_guard<MixerMutex> lk(mutex);
        ++decoded;
        if (cacheIt) cache.emplace(key, data);
    }
    return data;
}

bool Mixer::decodeAsset(const std::string& asset, Decoded& out) {
    auto d = load(asset, false);
    if (!d) return false;
    out = *d;
    pv::memstat::trackVector(out.pcm.data(), pv::memstat::Cat::audio,
                             out.pcm.capacity() * sizeof(std::int16_t), 1, "pcm");
    return true;
}

// Short sounds met for the first time are decoded by a thread of their own (R085): on the console
// one took 90-210 ms in the middle of a frame. Its voice waits in the mixer meanwhile, so that a
// stop by name or owner reaches it, and starts as soon as collect() finds the samples.
struct Mixer::Loader {
    enum : int { waiting, done, failed };
    struct Job {
        std::string key, file;
        int channels = 0;
        std::uint64_t samples = 0;
        Decoded out;
        std::atomic<int> state{waiting};    // the thread touches a job only while it is waiting
    };
    MixerMutex lock;
    std::vector<std::unique_ptr<Job>> jobs;
    std::atomic<bool> stop{false};
#ifdef __vita__
    SceUID thread = -1;
    static int entryPoint(SceSize, void* arg) {
        Loader* self = nullptr;
        std::memcpy(&self, arg, sizeof(self));
        self->run();
        return 0;
    }
    static void rest() { sceKernelDelayThread(3000); }
#else
    std::thread thread;
    static void rest() { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
#endif
    bool start() {
#ifdef __vita__
        // Below the main thread, above the one of the pictures: a sound is waited for by the ear.
        thread = sceKernelCreateThread("pv_sounds", entryPoint, 0xA8, 0x10000, 0, 0, nullptr);
        void* self = this;
        return thread >= 0 && sceKernelStartThread(thread, sizeof(self), &self) >= 0;
#else
        thread = std::thread([this] { run(); });
        return true;
#endif
    }
    ~Loader() {
        stop = true;
#ifdef __vita__
        if (thread >= 0) { sceKernelWaitThreadEnd(thread, nullptr, nullptr); sceKernelDeleteThread(thread); }
#else
        if (thread.joinable()) thread.join();
#endif
    }
    void run() {
        while (!stop) {
            Job* job = nullptr;
            {
                std::lock_guard<MixerMutex> lk(lock);
                for (auto& j : jobs) if (j->state.load() == waiting) { job = j.get(); break; }
            }
            if (!job) { rest(); continue; }
            const bool ok = decodeWav(job->file, job->out, job->samples);
            if (ok && job->channels > 0) job->out.channels = job->channels;
            job->state.store(ok ? done : failed, std::memory_order_release);
        }
    }
    void add(const std::string& key, const std::string& file, int channels, std::uint64_t samples) {
        std::lock_guard<MixerMutex> lk(lock);
        for (auto& j : jobs) if (j->key == key) return;
        auto job = std::make_unique<Job>();
        job->key = key;
        job->file = file;
        job->channels = channels;
        job->samples = samples;
        jobs.push_back(std::move(job));
    }
    std::unique_ptr<Job> take() {
        std::lock_guard<MixerMutex> lk(lock);
        for (std::size_t k = 0; k < jobs.size(); ++k) {
            if (jobs[k]->state.load(std::memory_order_acquire) == waiting) continue;
            auto job = std::move(jobs[k]);
            jobs.erase(jobs.begin() + std::ptrdiff_t(k));
            return job;
        }
        return nullptr;
    }
};

Mixer::Mixer() = default;
Mixer::~Mixer() = default;

bool Mixer::playLater(const std::string& asset, Category cat, float volume, bool loop,
                      double fadeIn, const std::string& name, const std::string& owner) {
#ifndef __vita__
    // The tests of the PC compare traces: the thread only when the console is imitated.
    static const bool wanted = [] { const char* v = std::getenv("PV_TEXAHEAD"); return v && *v == '1'; }();
    if (!wanted) return false;
#endif
    const std::string key = assetKey(asset);
    std::lock_guard<MixerMutex> lk(mutex);
    if (cache.count(key)) return false;
    const ManifestEntry* e = entry(key);
    if (!e || e->file.size() < 4 || e->file.compare(e->file.size() - 4, 4, ".wav") != 0) return false;
    if (!loaderTried_) {
        loaderTried_ = true;
        imaTable();                 // made here: local statics are not guarded between threads on the console
        auto fresh = std::make_unique<Loader>();
        if (fresh->start()) loader_ = std::move(fresh);
    }
    if (!loader_) return false;
    const std::string& base = dir();
    loader_->add(key, base + (base.empty() || base.back() == '/' || base.back() == '\\' ? "" : "/") + e->file,
                 e->channels, e->samples);
    stopSame(name, owner);
    Voice v;
    v.pending = true;
    v.asset = key;
    v.volume = volume;
    v.loop = loop;
    v.category = cat;
    v.name = name;
    v.owner = owner;
    v.fadeIn = std::max(0.0, fadeIn);
    v.fadeInLeft = v.fadeIn;
    active.push_back(std::move(v));
    startOutput();
    return true;
}

// PlayManagedSE: stop a previous record with the same name and owner (shared when owner is empty).
void Mixer::stopSame(const std::string& name, const std::string& owner) {
    if (name.empty() || name == "None") return;
    for (auto& v : active) {
        if (v.category == Category::BGM || v.name != name) continue;
        if (owner.empty() ? !v.owner.empty() : v.owner != owner) continue;
        v.stopping = true;
        v.fadeOut = 0.0;
        v.fadeOutLeft = 0.0;
        v.pos = voiceFrames(v);
    }
}

void Mixer::play(const std::shared_ptr<Decoded>& data, Category cat, float volume, bool loop,
                 double fadeIn, const std::string& name, const std::string& owner,
                 std::size_t startFrame) {
    if (!data || data->frames() == 0 || data->channels < 1) return;
    pv::memstat::trackVector(data->pcm.data(), pv::memstat::Cat::audio,
                             data->pcm.capacity() * sizeof(std::int16_t), 1, "pcm");
    std::lock_guard<MixerMutex> lk(mutex);
    stopSame(name, owner);
    Voice v;
    v.data = data;
    v.volume = volume;
    v.loop = loop;
    v.category = cat;
    v.name = name;
    v.owner = owner;
    v.fadeIn = std::max(0.0, fadeIn);
    v.fadeInLeft = v.fadeIn;
    const std::size_t total = data->frames();
    if (startFrame >= total) v.pos = loop ? startFrame % total : total;
    else v.pos = startFrame;
    v.startPos = v.pos;
    active.push_back(std::move(v));
    startOutput();
}

bool Mixer::playStream(std::shared_ptr<Stream> stream, Category cat, float volume, bool loop,
                       const std::string& name, const std::string& owner,
                       std::size_t startFrame, double fadeIn) {
    if (!stream || stream->frames() == 0 || stream->channels() < 1) return false;
    std::lock_guard<MixerMutex> lk(mutex);
    if (!name.empty() && name != "None") {
        for (auto& v : active) {
            if (v.category == Category::BGM) continue;
            if (v.name != name) continue;
            if (owner.empty() ? v.owner.empty() : v.owner == owner) {
                v.stopping = true;
                v.fadeOut = 0.0;
                v.fadeOutLeft = 0.0;
                v.pos = v.stream ? std::size_t(v.stream->frames())
                                 : (v.data ? v.data->frames() : 0);
            }
        }
    }
    Voice v;
    v.stream = std::move(stream);
    v.volume = volume;
    v.loop = loop;
    v.category = cat;
    v.name = name;
    v.owner = owner;
    v.fadeIn = std::max(0.0, fadeIn);
    v.fadeInLeft = v.fadeIn;
    const std::size_t total = std::size_t(v.stream->frames());
    std::size_t start = startFrame >= total ? (loop ? startFrame % total : total) : startFrame;
    if (start > 0 && start < total && !v.stream->seek(start)) start = 0;
    v.pos = start;
    v.startPos = start;
    active.push_back(std::move(v));
    startOutput();
    return true;
}

void Mixer::playAsset(const std::string& asset, Category cat, float volume, bool loop,
                      double fadeIn, const std::string& name, const std::string& owner) {
    pv::watchdog::Scope playScope("audio/play");
    const bool cacheIt = cat == Category::SE || cat == Category::ME;
    // R075: Voice lines are AAC. On platforms with a streaming decoder (Vita) play them
    // through the decode thread's ring instead of decoding the whole line on the main
    // thread; PC has no stream (openStream returns null) and keeps the whole-file path.
    if (cat == Category::Voice) {
        ManifestEntry e;
        std::string base;
        bool found = false;
        {
            std::lock_guard<MixerMutex> lk(mutex);
            const ManifestEntry* p = entry(assetKey(asset));
            if (p) { e = *p; base = dir(); found = true; }
        }
        if (found && e.channels >= 1 && e.channels <= 2 && e.samples > 0 &&
            e.file.size() >= 4 && e.file.compare(e.file.size() - 4, 4, ".aac") == 0) {
            const std::string file =
                base + (base.empty() || base.back() == '/' || base.back() == '\\' ? "" : "/") + e.file;
            if (auto stream = openStream(file, e.channels, e.samples, e.delay)) {
                if (playStream(std::move(stream), cat, volume, loop, name, owner, 0, fadeIn))
                    return;
            }
        }
    }
    if (cacheIt && playLater(asset, cat, volume, loop, fadeIn, name, owner)) return;
    auto data = load(asset, cacheIt);
    if (!data) return;
    play(data, cat, volume, loop, fadeIn, name, owner);
}

void Mixer::applyBgmTransition(double explicitFadeOut) {
    // mutex held by the caller
    const BgmSlot* eff = nullptr;
    int effLayer = -1;
    if (bgmSlots_[1].set) { eff = &bgmSlots_[1]; effLayer = 1; }
    else if (bgmSlots_[0].set) { eff = &bgmSlots_[0]; effLayer = 0; }
    const std::string want = eff ? eff->asset : std::string();

    auto framesOf = [](const Voice& v) -> std::size_t {
        if (v.stream) return std::size_t(v.stream->frames());
        return v.data ? v.data->frames() : 0;
    };
    auto fadeOutVoice = [&](Voice& v, double fade) {
        if (fade <= 0.0) {
            v.stopping = true;
            v.fadeOut = 0.0;
            v.fadeOutLeft = 0.0;
            v.pos = framesOf(v);
        } else if (!v.stopping) {
            v.stopping = true;
            v.fadeOut = fade;
            v.fadeOutLeft = fade;
        }
    };

    Voice* current = nullptr;
    for (auto& v : active)
        if (v.category == Category::BGM && !v.stopping) { current = &v; break; }

    if (want.empty()) {
        if (current) fadeOutVoice(*current, explicitFadeOut >= 0.0 ? explicitFadeOut : 0.0);
        bgmCurrentAsset_.clear();
        bgmCurrentLayer_ = -1;
        return;
    }

    const double fadeOutTime = explicitFadeOut >= 0.0 ? explicitFadeOut
                                                       : (eff ? double(eff->fadeOut) : 0.0);

    if (current && bgmCurrentAsset_ == want) {
        // UE SetBGM: same effective sound playing -> update only VolumeMultiplier.
        current->volume = eff ? eff->volumeMultiplier : 1.0f;
        bgmCurrentLayer_ = effLayer;
        return;
    }

    std::size_t startFrame = 0;
    if (current) {
        const std::size_t curFrames = framesOf(*current);
        if (eff && eff->keepPlaybackPosition && bgmCurrentAsset_ == want && curFrames > 0)
            startFrame = current->pos % curFrames;
        fadeOutVoice(*current, fadeOutTime);
    }
    // R064: long AAC tracks (BGM) stream into a ring buffer on Vita; short/whole decode elsewhere.
    std::shared_ptr<Stream> stream;
    if (const ManifestEntry* found = entry(want)) {
        if (found->channels >= 1 && found->channels <= 2 && found->samples > 0 &&
            found->file.size() >= 4 &&
            found->file.compare(found->file.size() - 4, 4, ".aac") == 0) {
            const std::string base = dir();
            const std::string file =
                base + (base.empty() || base.back() == '/' || base.back() == '\\' ? "" : "/") +
                found->file;
            stream = openStream(file, found->channels, found->samples, found->delay);
        }
    }
    Voice v;
    if (stream) {
        v.stream = std::move(stream);
    } else {
        auto data = load(want, false);
        if (!data) {
            bgmCurrentAsset_.clear();
            bgmCurrentLayer_ = -1;
            return;
        }
        v.data = std::move(data);
    }
    v.volume = eff ? eff->volumeMultiplier : 1.0f;
    v.loop = true;   // BGM loops the whole file (no loop points in the manifest)
    v.category = Category::BGM;
    v.layer = effLayer;
    v.asset = want;
    v.fadeIn = eff ? std::max(0.0, double(eff->fadeIn)) : 0.0;
    v.fadeInLeft = v.fadeIn;
    const std::size_t total = framesOf(v);
    if (startFrame >= total) v.pos = v.loop && total > 0 ? startFrame % total : total;
    else v.pos = startFrame;
    active.push_back(std::move(v));
    bgmCurrentAsset_ = want;
    bgmCurrentLayer_ = effLayer;
    startOutput();
}

void Mixer::setBgm(int layer, const std::string& asset, float fadeIn, float fadeOut,
                   bool keepPlaybackPosition, float volumeMultiplier, const std::string& requester) {
    std::lock_guard<MixerMutex> lk(mutex);
    if (layer < 0 || layer > 1) return;
    if (asset.empty()) { clearBgm(layer, fadeOut, requester); return; }
    BgmSlot slot;
    slot.asset = asset;
    slot.set = true;
    slot.fadeIn = std::max(0.0f, fadeIn);
    slot.fadeOut = std::max(0.0f, fadeOut);
    slot.volumeMultiplier = std::max(0.0f, volumeMultiplier);
    slot.keepPlaybackPosition = keepPlaybackPosition;
    slot.requester = requester;
    bgmSlots_[layer] = std::move(slot);
    applyBgmTransition(-1.0);
}

void Mixer::clearBgm(int layer, double fadeOut, const std::string& requester) {
    std::lock_guard<MixerMutex> lk(mutex);
    if (layer < 0 || layer > 1) return;
    BgmSlot& slot = bgmSlots_[layer];
    if (!slot.set) return;
    if (!requester.empty() && slot.requester != requester) return;
    const double slotFade = slot.fadeOut;
    slot.set = false;
    slot.asset.clear();
    slot.requester.clear();
    double fade = fadeOut;
    if (fade < 0.0) fade = bgmSlots_[1].set ? bgmSlots_[1].fadeOut : bgmSlots_[0].set ? bgmSlots_[0].fadeOut : slotFade;
    applyBgmTransition(fade);
}

std::string Mixer::layerBgm(int layer) const {
    std::lock_guard<MixerMutex> lk(mutex);
    if (layer < 0 || layer > 1) return {};
    return bgmSlots_[layer].set ? bgmSlots_[layer].asset : std::string();
}

std::string Mixer::currentBgm() const {
    std::lock_guard<MixerMutex> lk(mutex);
    for (const auto& v : active) {
        const std::size_t total = v.stream ? std::size_t(v.stream->frames())
                                           : (v.data ? v.data->frames() : 0);
        if (v.category == Category::BGM && !v.stopping && total > 0 && v.pos < total)
            return bgmCurrentAsset_;
    }
    return {};
}

bool Mixer::isBgmPlaying() const {
    std::lock_guard<MixerMutex> lk(mutex);
    for (const auto& v : active) {
        const std::size_t total = v.stream ? std::size_t(v.stream->frames())
                                           : (v.data ? v.data->frames() : 0);
        if (v.category == Category::BGM && !v.stopping && total > 0 && v.pos < total) return true;
    }
    return false;
}

void Mixer::setBgmPaused(bool paused) {
    std::lock_guard<MixerMutex> lk(mutex);
    bgmPaused_ = paused;
}

void Mixer::playBgm(const std::string& asset, float fadeIn, float fadeOut, float volume) {
    // ChobiScript PlayBGM / StopBGM drive the Event layer (BCS_ChobiCommand_PlayBGM, x64
    // 0x144D64C20: SetBGM(layer=1, ...)).
    setBgm(1, asset, fadeIn, fadeOut, false, volume, {});
}

void Mixer::stopBgm(double fadeOut) { clearBgm(1, fadeOut, {}); }

void Mixer::stopAllBgm(double fadeOut) {
    std::lock_guard<MixerMutex> lk(mutex);
    for (int i = 0; i < 2; ++i) {
        bgmSlots_[i].set = false;
        bgmSlots_[i].asset.clear();
        bgmSlots_[i].requester.clear();
    }
    applyBgmTransition(fadeOut);
}

void Mixer::stopNamed(const std::string& name, double fadeOut) {
    std::lock_guard<MixerMutex> lk(mutex);
    for (auto& v : active) {
        if (v.category == Category::BGM || v.name != name) continue;
        if (fadeOut <= 0.0) { v.stopping = true; v.fadeOut = 0; v.fadeOutLeft = 0; v.pos = voiceFrames(v); }
        else if (!v.stopping) { v.stopping = true; v.fadeOut = fadeOut; v.fadeOutLeft = fadeOut; }
    }
}

void Mixer::stopAllNamed(double fadeOut) {
    std::lock_guard<MixerMutex> lk(mutex);
    for (auto& v : active) {
        if (v.category == Category::BGM || v.name.empty()) continue;
        if (fadeOut <= 0.0) { v.stopping = true; v.fadeOut = 0; v.fadeOutLeft = 0; v.pos = voiceFrames(v); }
        else if (!v.stopping) { v.stopping = true; v.fadeOut = fadeOut; v.fadeOutLeft = fadeOut; }
    }
}

void Mixer::stopOwner(const std::string& owner, double fadeOut) {
    if (owner.empty()) return;
    std::lock_guard<MixerMutex> lk(mutex);
    for (auto& v : active) {
        if (v.category == Category::BGM || v.owner != owner) continue;
        if (fadeOut <= 0.0) { v.stopping = true; v.fadeOut = 0; v.fadeOutLeft = 0; v.pos = voiceFrames(v); }
        else if (!v.stopping) { v.stopping = true; v.fadeOut = fadeOut; v.fadeOutLeft = fadeOut; }
    }
}

void Mixer::stopManaged(const std::string& name, const std::string& owner, double fadeOut) {
    std::lock_guard<MixerMutex> lk(mutex);
    for (auto& v : active) {
        if (v.category == Category::BGM) continue;
        if (!name.empty() && name != "None" && v.name != name) continue;
        if (owner.empty() ? !v.owner.empty() : v.owner != owner) continue;
        if (fadeOut <= 0.0) { v.stopping = true; v.fadeOut = 0; v.fadeOutLeft = 0; v.pos = voiceFrames(v); }
        else if (!v.stopping) { v.stopping = true; v.fadeOut = fadeOut; v.fadeOutLeft = fadeOut; }
    }
}

void Mixer::stopAll(double fadeOut) {
    std::lock_guard<MixerMutex> lk(mutex);
    for (auto& v : active) {
        if (fadeOut <= 0.0) { v.stopping = true; v.fadeOut = 0; v.fadeOutLeft = 0; v.pos = voiceFrames(v); }
        else if (!v.stopping) { v.stopping = true; v.fadeOut = fadeOut; v.fadeOutLeft = fadeOut; }
    }
}

void Mixer::setMasterVolume(float volume) {
    std::lock_guard<MixerMutex> lk(mutex);
    masterVolume_ = std::max(0.0f, volume);
}

float Mixer::masterVolume() const {
    std::lock_guard<MixerMutex> lk(mutex);
    return masterVolume_;
}

void Mixer::setUserVolumes(int master, int bgm, int se, int voice) {
    std::lock_guard<MixerMutex> lk(mutex);
    auto norm = [](int v) { return float(std::max(0, std::min(100, v))) / 100.0f; };
    masterVolume_ = norm(master);
    categoryVolume_[int(Category::BGM)] = norm(bgm);
    categoryVolume_[int(Category::SE)] = norm(se);
    categoryVolume_[int(Category::ME)] = norm(se);
    categoryVolume_[int(Category::Voice)] = norm(voice);
}

void Mixer::setCategoryVolume(Category cat, float volume) {
    std::lock_guard<MixerMutex> lk(mutex);
    categoryVolume_[int(cat)] = std::max(0.0f, volume);
}

float Mixer::categoryVolume(Category cat) const {
    std::lock_guard<MixerMutex> lk(mutex);
    return categoryVolume_[int(cat)];
}

double Mixer::voiceRemaining(const std::string& name) const {
    std::lock_guard<MixerMutex> lk(mutex);
    double best = 0.0;
    for (const auto& v : active) {
        if (v.category != Category::Voice || v.name != name || v.stopping) continue;
        if (!v.data && !v.stream) continue;
        const std::size_t total = voiceFrames(v);
        if (v.pos >= total) continue;
        best = std::max(best, double(total - v.pos) / double(kRate));
    }
    return best;
}

std::string Mixer::lastUnderrun() const {
    std::lock_guard<MixerMutex> lk(mutex);
    return lastUnderrun_;
}

void Mixer::setBgmVolume(float volume, double duration) {
    std::lock_guard<MixerMutex> lk(mutex);
    bgmGainTarget = std::max(0.0f, volume);
    if (duration <= 0.0) {
        bgmGain = bgmGainTarget;
        bgmGainRate = 0.0;
    } else {
        bgmGainRate = (double(bgmGainTarget) - double(bgmGain)) / (duration * kRate);
    }
}
// BCS_VoiceEffectSubsystem (x64 0x144D529C0/0x144D52020): profiles from
// BCS_DeveloperSettings_VoiceEffect; "Abyss" has DryGainDb=-0.15 and two reverb/reflection sends.
// The sends are approximated by a first-order low-pass on the Voice category; the dry gain is
// applied on top of the category/master volumes. Both ramp over the edited fade time.
void Mixer::setVoiceEffect(const std::string& profile, double fade) {
    std::lock_guard<MixerMutex> lk(mutex);
    float gain = 1.0f, cutoff = 0.0f;
    if (profile == "Abyss" || profile == "abyss") {
        gain = std::pow(10.0f, -0.15f / 20.0f);
        cutoff = 6500.0f;
    } else if (!profile.empty() && profile != "None") {
        gain = std::pow(10.0f, -0.5f / 20.0f);
        cutoff = 7000.0f;
    }
    voiceGainTarget_ = gain;
    voiceCutoff_ = cutoff;
    if (fade <= 0.0) {
        voiceGain_ = gain;
        voiceGainRate_ = 0.0;
    } else {
        voiceGainRate_ = (double(gain) - double(voiceGain_)) / (fade * kRate);
    }
}
void Mixer::clearVoiceEffect(double fade) {
    std::lock_guard<MixerMutex> lk(mutex);
    voiceGainTarget_ = 1.0f;
    voiceCutoff_ = 0.0f;
    if (fade <= 0.0) {
        voiceGain_ = 1.0f;
        voiceGainRate_ = 0.0;
    } else {
        voiceGainRate_ = (1.0 - double(voiceGain_)) / (fade * kRate);
    }
}

void Mixer::clear() {
    std::vector<Voice> dead;             // released after the lock: a stream joins its thread
    std::lock_guard<MixerMutex> lk(mutex);
    dead.swap(active);
    for (auto& slot : bgmSlots_) {
        slot = BgmSlot{};
    }
    bgmCurrentAsset_.clear();
    bgmCurrentLayer_ = -1;
    bgmPaused_ = false;
    bgmGain = bgmGainTarget = 1.0f;
    bgmGainRate = 0.0;
}

void Mixer::collect() {
    std::vector<Voice> dead;
    std::lock_guard<MixerMutex> lk(mutex);
    if (loader_) while (auto job = loader_->take()) {
        std::shared_ptr<Decoded> data;
        if (job->state.load() == Loader::done) {
            data = std::make_shared<Decoded>(std::move(job->out));
            pv::memstat::trackVector(data->pcm.data(), pv::memstat::Cat::audio,
                                     data->pcm.capacity() * sizeof(std::int16_t), 1, "pcm");
            ++decoded;
            cache.emplace(job->key, data);
        } else ++missing;
        for (auto& v : active) if (v.pending && v.asset == job->key) {
            v.pending = false;
            v.data = data;
            if (!data || data->frames() == 0) v.finished = true;
        }
    }
    for (auto& v : active) if (v.stopping && (v.pending || v.fadeOut <= 0.0)) v.finished = true;
    auto first = std::stable_partition(active.begin(), active.end(),
                                       [](const Voice& v) { return !v.finished; });
    if (first == active.end()) return;
    dead.assign(std::make_move_iterator(first), std::make_move_iterator(active.end()));
    active.erase(first, active.end());
}

void Mixer::mix(float* out, int frames) {
    if (!out || frames <= 0) return;
    std::memset(out, 0, sizeof(float) * std::size_t(frames) * 2);
    std::lock_guard<MixerMutex> lk(mutex);
    if (active.empty()) return;
    for (int done = 0; done < frames;) {
        const int n = std::min(kMixBlock, frames - done);
        mixBlock(out + std::size_t(done) * 2, n);
        done += n;
    }
    for (auto& v : active) {
        if (v.finished || v.pending) continue;
        if (!v.data && !v.stream) v.finished = true;
        else if (v.stopping) v.finished = v.fadeOut <= 0.0 || v.fadeOutLeft <= 0.0;
        else v.finished = !v.loop && v.pos >= voiceFrames(v);
        if (v.finished && v.stream) v.stream->requestStop();
    }
}

// One block: the gain ramps shared by the voices are computed once, then every voice adds
// runs of consecutive samples (a run ends at the loop point or at the end of the decoded data).
void Mixer::mixBlock(float* out, int frames) {
    const double dt = 1.0 / double(kRate);
    float bgmRamp[kMixBlock], voiceRamp[kMixBlock];
    auto ramp = [frames](float& gain, float target, double& rate, float* values) {
        if (rate == 0.0) return false;
        for (int f = 0; f < frames; ++f) {
            if (rate != 0.0) {
                const double next = double(gain) + rate;
                if ((rate > 0 && next >= target) || (rate < 0 && next <= target)) {
                    gain = target;
                    rate = 0.0;
                } else gain = float(next);
            }
            values[f] = gain;
        }
        return true;
    };
    const bool bgmRamps = ramp(bgmGain, bgmGainTarget, bgmGainRate, bgmRamp);
    const bool voiceRamps = ramp(voiceGain_, voiceGainTarget_, voiceGainRate_, voiceRamp);
    const float lowPass = voiceCutoff_ > 0.0f
        ? 1.0f - std::exp(-2.0f * 3.14159265f * voiceCutoff_ / float(kRate)) : 0.0f;
    for (auto& v : active) {
        if (v.finished) continue;
        const std::size_t total = voiceFrames(v);
        const int channels = v.stream ? v.stream->channels() : v.data ? v.data->channels : 0;
        if (channels < 1 || total == 0) { v.pos = 0; continue; }
        if (v.category == Category::BGM && bgmPaused_) continue;
        const float* shared = v.category == Category::BGM ? (bgmRamps ? bgmRamp : nullptr)
                            : v.category == Category::Voice ? (voiceRamps ? voiceRamp : nullptr) : nullptr;
        float base = v.volume * categoryVolume_[int(v.category)] * masterVolume_ / 32768.0f;
        if (!shared && v.category == Category::BGM) base *= bgmGain;
        if (!shared && v.category == Category::Voice) base *= voiceGain_;
        const bool filtered = v.category == Category::Voice && lowPass > 0.0f;
        for (int f = 0; f < frames;) {
            if (v.stopping && (v.fadeOut <= 0.0 || v.fadeOutLeft <= 0.0)) break;
            if (v.pos >= total) {
                if (!v.loop) break;
                v.pos %= total;
            }
            std::size_t run = std::min<std::size_t>(std::size_t(frames - f), total - v.pos);
            const std::int16_t* s = nullptr;
            if (v.stream) {
                if (v.streamCachePos >= v.streamCacheFrames) {
                    v.streamCacheFrames = v.stream->read(v.streamCache,
                                                         std::min<std::size_t>(512, total - v.pos));
                    v.streamCachePos = 0;
                }
                const std::size_t ready = v.streamCacheFrames - v.streamCachePos;
                if (ready) {
                    v.streamWarm = true;
                    v.streamStarved = false;
                    run = std::min(run, ready);
                    s = v.streamCache + v.streamCachePos * std::size_t(channels);
                    v.streamCachePos += run;
                } else if (v.streamWarm && v.pos - v.startPos >= 4096) {   // after the first 85 ms
                    // The rest of the block is silent; the position keeps the track's duration.
                    underrunFrames_.fetch_add(run, std::memory_order_relaxed);
                    if (!v.streamStarved) {
                        v.streamStarved = true;
                        underrunEvents_.fetch_add(1, std::memory_order_relaxed);
                        std::string info = !v.name.empty() ? v.name : !v.asset.empty() ? v.asset : "?";
                        info += " ch=" + std::to_string(channels);
                        info += " buf=" + std::to_string(v.stream->buffered());
                        info += " pos=" + std::to_string(v.pos) + "/" + std::to_string(total);
                        info += " loop=" + std::to_string(v.loop ? 1 : 0);
                        info += " fail=" + std::to_string(v.stream->failed() ? 1 : 0);
                        info += " [" + v.stream->state() + "]";
                        lastUnderrun_ = std::move(info);
                    }
                }
            } else {
                s = v.data->pcm.data() + v.pos * std::size_t(channels);
            }
            const bool fades = v.fadeInLeft > 0.0 || (v.stopping && v.fadeOut > 0.0);
            if (s && !shared && !filtered && !fades) {
                float* o = out + std::size_t(f) * 2;
                if (channels == 1) for (std::size_t k = 0; k < run; ++k) {
                    const float x = float(s[k]) * base;
                    o[k * 2] += x;
                    o[k * 2 + 1] += x;
                } else for (std::size_t k = 0; k < run * 2; ++k) o[k] += float(s[k]) * base;
            } else {
                for (std::size_t k = 0; k < run; ++k) {
                    if (v.stopping && v.fadeOut > 0.0 && v.fadeOutLeft <= 0.0) { run = k; break; }
                    float gain = base;
                    if (shared) gain *= shared[std::size_t(f) + k];
                    if (v.fadeInLeft > 0.0) {
                        gain *= float(std::max(0.0, 1.0 - v.fadeInLeft / v.fadeIn));
                        v.fadeInLeft = std::max(0.0, v.fadeInLeft - dt);
                    }
                    if (v.stopping && v.fadeOut > 0.0) {
                        gain *= float(std::min(1.0, v.fadeOutLeft / v.fadeOut));
                        v.fadeOutLeft = std::max(0.0, v.fadeOutLeft - dt);
                    }
                    if (!s) continue;
                    float l = float(s[k * std::size_t(channels)]);
                    float r = channels == 1 ? l : float(s[k * std::size_t(channels) + 1]);
                    if (filtered) {
                        v.lpL += (l - v.lpL) * lowPass;
                        v.lpR += (r - v.lpR) * lowPass;
                        l = v.lpL;
                        r = v.lpR;
                    }
                    out[(std::size_t(f) + k) * 2] += l * gain;
                    out[(std::size_t(f) + k) * 2 + 1] += r * gain;
                }
            }
            v.pos += run;
            f += int(run);
            if (!run) break;
        }
    }
}

std::vector<Mixer::Voice> Mixer::voices() const {
    std::vector<Voice> out;
    std::lock_guard<MixerMutex> lk(mutex);
    for (const auto& v : active) if (!v.finished) out.push_back(v);
    return out;
}

int Mixer::activeVoices() const {
    std::lock_guard<MixerMutex> lk(mutex);
    return int(std::count_if(active.begin(), active.end(), [](const Voice& v) { return !v.finished; }));
}

double Mixer::voicePosition(const std::string& name) const {
    std::lock_guard<MixerMutex> lk(mutex);
    for (const auto& v : active)
        if (!v.finished && !v.stopping && v.name == name) return double(v.pos);
    return -1.0;
}

// ---- Game glue ----

bool soundResolve(pv::vm::Machine& vm, const pv::io::Value& v, std::string& path, std::string& why,
                  const CueParams* params, float* volume, bool* loop) {
    installAudioDirector(vm);
    const pv::io::Objects& o = vm.objects;
    path.clear();
    why.clear();
    if (volume) *volume = 1.0f;
    if (loop) *loop = false;
    int obj = -1;
    std::string raw = rawPathOf(v);
    if (raw == "None") raw.clear();
    if (v.kind == pv::io::Kind::object && v.object >= 0) obj = v.object;
    if (v.instance && v.instance->object >= 0) obj = v.instance->object;
    if (obj < 0 && !raw.empty() && raw.rfind("/Game/", 0) == 0) {
        pv::io::Value ref;
        ref.s = raw;
        obj = vm.resolve(ref);
    }
    if (obj >= 0 && std::size_t(obj) < o.all.size()) {
        const pv::io::Object& ob = o.all[std::size_t(obj)];
        if (ob.cls == "SoundCue" || o.isA(ob.cls, "SoundCue")) {
            CueSelection sel;
            std::string cueWhy;
            if (cueSelect(vm, obj, params, sel, cueWhy)) {
                path = sel.asset;
                if (volume) *volume = sel.volume;
                if (loop) *loop = sel.loop;
                return !path.empty();
            }
            why = cueWhy.empty() ? "cue" : cueWhy;
            return false;
        }
        if (ob.cls == "SoundWave" || o.isA(ob.cls, "SoundWave") || o.isA(ob.cls, "SoundBase")) {
            path = assetKey(o.fullName(obj));
            return !path.empty();
        }
        // Any other object (widgets, maps, abilities) is not a sound.
        if (!looksSoundPath(raw)) { why = "none"; return false; }
    }
    if (!looksSoundPath(raw)) {
        why = "none";
        return false;
    }
    path = assetKey(raw);
    return !path.empty();
}

bool soundPath(pv::vm::Machine& vm, const pv::io::Value& v, std::string& path, std::string& why) {
    return soundResolve(vm, v, path, why, nullptr, nullptr, nullptr);
}

void uiSound(pv::vm::Machine& vm, const pv::io::Value* sound, float gain) {
    if (sound && sound->kind == pv::io::Kind::structure) sound = sound->field("ResourceObject");
    std::string path, why;
    float volume = 1.0f;
    if (!sound || !mixer().available() || !soundResolve(vm, *sound, path, why, nullptr, &volume, nullptr) ||
        !mixer().entry(path)) return;
    if (vm.trace) vm.trace("ui sound " + path);
    mixer().playAsset(path, Category::SE, volume * gain, false, 0.0, {}, {});
}

namespace {
pv::io::Instance* progressOf(pv::vm::Machine& vm) {
    return vm.wrap(std::string("BCS_PlayerProgressSubsystem"));
}

pv::io::Instance* ruleOf(pv::vm::Machine& vm) {
    const char* pkg = "/Game/Bacchus/Gameplay/MainGame/DA_MainGameRule";
    if (!vm.require(pkg)) return nullptr;
    const int obj = vm.objects.find(pkg, "DA_MainGameRule");
    return obj >= 0 ? vm.wrap(obj) : nullptr;
}

int intValue(pv::vm::Machine& vm, pv::io::Instance* in, const char* name, int otherwise) {
    if (!in) return otherwise;
    const pv::io::Value* v = vm.get(in, name);
    if (!v || v->kind == pv::io::Kind::unknown) return otherwise;
    return int(pv::vm::integer(*v));
}

int maxGameLevel(pv::vm::Machine& vm, pv::io::Instance* rule) {
    if (!rule) return 1;
    const pv::io::Value* levels = vm.get(rule, "GameLevelDatas");
    if (!levels || levels->items.empty()) return 1;
    return int(levels->items.size());
}

int playerAlcohol(pv::vm::Machine& vm) {
    pv::io::Instance* sub = vm.wrap(std::string("BCS_MainGameSubsystem"));
    if (!sub) return 0;
    auto it = sub->values.find("Player");
    pv::io::Instance* player = it != sub->values.end() ? vm.instance(it->second) : nullptr;
    if (player) {
        if (const pv::io::Value* st = vm.get(player, "DrinkerStatus")) {
            if (pv::io::Instance* status = vm.instance(*st))
                return int(intValue(vm, status, "AlcoholCurrent", 0));
        }
    }
    // Some native paths keep the player status directly on the subsystem.
    if (const pv::io::Value* st = vm.get(sub, "PlayerStatus")) {
        if (pv::io::Instance* status = vm.instance(*st))
            return int(intValue(vm, status, "AlcoholCurrent", 0));
    }
    return 0;
}

struct DirectorState {
    bool inMain = false;
    int level = -1;
    int alcohol = -1;
};

struct DirectorHooks {
    std::set<pv::vm::Machine*> installed;
    std::map<pv::vm::Machine*, DirectorState> state;
};
DirectorHooks& directorHooks() {
    static DirectorHooks hooks;
    return hooks;
}

void audioDirectorTick(pv::vm::Machine& vm) {
    pv::watchdog::Scope audioScope("audio/tick");
    DirectorState& st = directorHooks().state[&vm];
    bool inMain = false;
    if (pv::io::Instance* main = vm.wrap(std::string("BCS_MainGameSubsystem"))) {
        auto it = main->values.find("bIsGamePhase");
        inMain = it != main->values.end() && pv::vm::truth(it->second);
    }
    if (inMain) {
        if (!st.inMain) {
            // OnStartGamePhase: the search script's Event BGM (if not kept) has ended.
            mixer().clearBgm(1, -1.0, "chobi");
        }
        std::string path;
        int level = 0, alcohol = 0;
        if (selectBattleBgm(vm, path, &level, &alcohol) &&
            (!st.inMain || level != st.level || alcohol != st.alcohol)) {
            if (refreshBattleBgm(vm, nullptr)) {
                if (vm.trace)
                    vm.trace("audio bgm layer 0 set " + path + " level " + std::to_string(level) +
                             " alcohol " + std::to_string(alcohol));
                st.level = level;
                st.alcohol = alcohol;
            }
        }
    } else if (st.inMain) {
        // Left the battle: the battle Base BGM goes away; search scripts drive layer 1.
        mixer().clearBgm(0, -1.0, "");
        if (vm.trace) vm.trace("audio bgm layer 0 clear");
        st.level = -1;
        st.alcohol = -1;
    }
    st.inMain = inMain;
}

}  // namespace

void installAudioDirector(pv::vm::Machine& vm) {
    DirectorHooks& hooks = directorHooks();
    if (!hooks.installed.insert(&vm).second) return;
    vm.tickers.push_back([&vm](double) { audioDirectorTick(vm); });
}

bool setChallengeBgmLevel(pv::vm::Machine& vm, int level) {
    // BCS_PlayerProgressSubsystem.SetChallengeBGMGameLevel, x64 0x144E12770.
    pv::io::Instance* progress = progressOf(vm);
    pv::io::Instance* rule = ruleOf(vm);
    if (!progress || !rule) return false;
    const int maxLevel = maxGameLevel(vm, rule);
    if (maxLevel <= 1) return false;
    const int current = intValue(vm, progress, "CurrentGameLevel", 1);
    if (current != maxLevel) return false;
    if (level < 1 || level > maxLevel) return false;
    const int old = intValue(vm, progress, "ChallengeBGMGameLevel", 0);
    if (old == level) return true;
    progress->values["ChallengeBGMGameLevel"] = pv::vm::makeInt(level);
    if (const pv::io::Value* dirty = vm.get(progress, "OnDirtyStateChanged"); dirty &&
        dirty->kind != pv::io::Kind::unknown)
        vm.broadcast(*dirty);
    return true;
}

int challengeBgmLevel(pv::vm::Machine& vm) {
    // BCS_PlayerProgressSubsystem.GetChallengeBGMGameLevel, x64 0x144E0A4D0.
    pv::io::Instance* progress = progressOf(vm);
    pv::io::Instance* rule = ruleOf(vm);
    if (!progress || !rule) return 0;
    const int maxLevel = maxGameLevel(vm, rule);
    if (maxLevel <= 1) return 0;
    const int current = intValue(vm, progress, "CurrentGameLevel", 1);
    if (current != maxLevel) return 0;
    const int stored = intValue(vm, progress, "ChallengeBGMGameLevel", 0);
    if (stored < 1 || stored > maxLevel) return 0;
    return stored;
}

bool selectBattleBgm(pv::vm::Machine& vm, std::string& path, int* levelUsed, int* alcoholUsed) {
    path.clear();
    pv::io::Instance* progress = progressOf(vm);
    pv::io::Instance* rule = ruleOf(vm);
    if (!progress || !rule) return false;
    const int maxLevel = maxGameLevel(vm, rule);
    int level = intValue(vm, progress, "CurrentGameLevel", 1);
    if (level < 1) level = 1;
    if (level > maxLevel) level = maxLevel;
    const int challenge = challengeBgmLevel(vm);
    if (challenge >= 1 && challenge <= maxLevel) level = challenge;
    // IsChallengeLevel4Battle (0x144E0C2C0): the music of the Fam of level 4.
    if (level == maxLevel && maxLevel > 4 && intValue(vm, progress, "bChallengeBattleUsesLevel4", 0) &&
        intValue(vm, progress, "ChallengeBattleRound", 0) == intValue(vm, progress, "CurrentLevelWinCount", 0) + 1) level = 4;
    const pv::io::Value* levels = vm.get(rule, "GameLevelDatas");
    if (!levels || levels->items.empty()) return false;
    const std::size_t idx = std::size_t(std::max(0, std::min<int>(level - 1, int(levels->items.size()) - 1)));
    pv::io::Instance* levelData = vm.instance(levels->items[idx]);
    if (!levelData) return false;
    const pv::io::Value* entries = vm.get(levelData, "BattleBGMByAlcohol");
    if (!entries || entries->items.empty()) return false;
    const int alcohol = playerAlcohol(vm);
    int chosen = -1;
    int chosenMin = -1000000;
    int fallback = -1;
    int fallbackMin = 1000000;
    for (std::size_t i = 0; i < entries->items.size(); ++i) {
        const pv::io::Value& e = entries->items[i];
        const pv::io::Value* minV = e.field("MinAlcohol");
        const int minAlc = minV ? int(pv::vm::number(*minV)) : 0;
        if (minAlc < fallbackMin) { fallbackMin = minAlc; fallback = int(i); }
        if (minAlc <= alcohol && minAlc > chosenMin) { chosenMin = minAlc; chosen = int(i); }
    }
    if (chosen < 0) chosen = fallback;
    if (chosen < 0) return false;
    const pv::io::Value& e = entries->items[std::size_t(chosen)];
    const pv::io::Value* sound = e.field("Sound");
    std::string raw = sound ? rawPathOf(*sound) : std::string();
    if (raw.empty() && !e.s.empty()) raw = rawPathOf(e);
    if (raw.empty()) return false;
    path = assetKey(raw);
    if (path.empty()) return false;
    if (levelUsed) *levelUsed = level;
    if (alcoholUsed) *alcoholUsed = alcohol;
    return true;
}

bool refreshBattleBgm(pv::vm::Machine& vm, const pv::io::Value* params) {
    std::string path;
    int level = 0, alcohol = 0;
    if (!selectBattleBgm(vm, path, &level, &alcohol)) return false;
    float fadeIn = 1.0f, fadeOut = 1.0f, volume = 1.0f;
    bool keep = false;
    if (params && params->kind == pv::io::Kind::structure) {
        if (const pv::io::Value* v = params->field("FadeInTime")) fadeIn = float(pv::vm::number(*v));
        if (const pv::io::Value* v = params->field("FadeOutTime")) fadeOut = float(pv::vm::number(*v));
        if (const pv::io::Value* v = params->field("bKeepPlaybackPosition")) keep = pv::vm::truth(*v);
        if (const pv::io::Value* v = params->field("VolumeMultiplier")) volume = float(pv::vm::number(*v));
    }
    if (!mixer().entry(path)) {
        if (mixer().available() && vm.trace) vm.trace("audio missing " + path);
        return false;
    }
    mixer().setBgm(0, path, fadeIn, fadeOut, keep, volume, "director");
    if (vm.trace) vm.trace("audio play " + path);
    return true;
}

std::string valueOwnerKey(const pv::io::Value& v) {
    if (v.instance) {
        char buf[40];
        std::snprintf(buf, sizeof(buf), "@%p", static_cast<void*>(v.instance));
        return buf;
    }
    if (v.object >= 0) return "obj:" + std::to_string(v.object);
    if (!v.s.empty()) return v.s;
    return {};
}

namespace {
std::string strProp(const pv::io::Value* v) {
    if (!v) return {};
    if (v->kind == pv::io::Kind::name || v->kind == pv::io::Kind::str ||
        v->kind == pv::io::Kind::text)
        return v->s == "None" ? std::string() : v->s;
    return {};
}
}  // namespace

bool chobiCommand(pv::vm::Machine& vm, const std::string& cls, int cmd) {
    const pv::io::Objects& o = vm.objects;
    auto prop = [&](const char* n) { return o.property(cmd, n); };
    auto num = [&](const char* n, double other) {
        const pv::io::Value* v = prop(n);
        return v ? pv::vm::number(*v) : other;
    };
    auto flag = [&](const char* n, bool other) {
        const pv::io::Value* v = prop(n);
        return v ? pv::vm::truth(*v) : other;
    };
    auto trace = [&](const std::string& s) { if (vm.trace) vm.trace(s); };
    auto resolveProp = [&](const char* propName, std::string& path, float& cueVolume,
                           bool& cueLoop) -> bool {
        const pv::io::Value* s = prop(propName);
        std::string why;
        cueVolume = 1.0f;
        cueLoop = false;
        if (!s || !soundResolve(vm, *s, path, why, nullptr, &cueVolume, &cueLoop)) {
            if (mixer().available())
                trace(std::string("audio missing ") +
                      (s ? (why.empty() ? std::string("unknown") : why) : std::string(propName)));
            return false;
        }
        if (!mixer().entry(path)) {
            if (mixer().available()) trace("audio missing " + path);
            return false;
        }
        return true;
    };
    if (cls == "BCS_ChobiCommand_PlaySE") {
        // BCS_ChobiCommand_PlaySE (x64 0x144D651D0): Sound, Volume=1, Name, Loop=false,
        // FadeInTime=0, bKeepAfterScriptEnd=false.
        std::string path;
        float cueVol = 1.0f;
        bool cueLoop = false;
        if (!resolveProp("Sound", path, cueVol, cueLoop)) return true;
        trace("audio play " + path);
        const float vol = float(num("Volume", 1.0)) * cueVol;
        const bool loop = flag("Loop", false) || cueLoop;
        const double fade = num("FadeInTime", 0.0);
        const std::string name = strProp(prop("Name"));
        const Category cat = categoryOfKey(path);
        mixer().playAsset(path, cat, vol, loop, fade, name, {});
        return true;
    }
    if (cls == "BCS_ChobiCommand_PlayBGM") {
        // BCS_ChobiCommand_PlayBGM (x64 0x144D64C20): SetBGM(layer=1 Event), FadeInTime=1,
        // FadeOutTime=1, bKeepAfterScriptEnd=false -> Requester=script instance.
        std::string path;
        float cueVol = 1.0f;
        bool cueLoop = false;
        if (!resolveProp("Sound", path, cueVol, cueLoop)) return true;
        trace("audio play " + path);
        const double fadeIn = num("FadeInTime", 1.0);
        const double fadeOut = num("FadeOutTime", 1.0);
        const bool keep = flag("bKeepAfterScriptEnd", false);
        mixer().setBgm(1, path, float(fadeIn), float(fadeOut), false, cueVol,
                       keep ? std::string() : std::string("chobi"));
        trace("audio bgm layer 1 set " + path);
        return true;
    }
    if (cls == "BCS_ChobiCommand_StopBGM") {
        // BCS_ChobiCommand_StopBGM (x64 0x144D65B20): ClearBGM(layer=1, FadeOutTime=1, requester=null).
        const double fade = num("FadeOutTime", 1.0);
        mixer().clearBgm(1, fade, {});
        trace("audio stop BGM");
        trace("audio bgm layer 1 clear");
        return true;
    }
    if (cls == "BCS_ChobiCommand_StopSE") {
        // BCS_ChobiCommand_StopSE (x64 0x144D65BA0): Name, FadeOutTime=0.5.
        const double fade = num("FadeOutTime", 0.5);
        const std::string name = strProp(prop("Name"));
        if (name.empty()) mixer().stopAllNamed(fade);
        else mixer().stopNamed(name, fade);
        trace("audio stop SE" + (name.empty() ? std::string() : " " + name));
        return true;
    }
    if (cls == "BCS_ChobiCommand_SetBGMVolume") {
        // BCS_ChobiCommand_SetBGMVolume (x64 0x144D65770): Volume=1, Duration=0.5.
        const float vol = float(num("Volume", 1.0));
        const double dur = num("Duration", 0.5);
        mixer().setBgmVolume(vol, dur);
        trace("audio bgm volume " + std::to_string(vol) + " duration " + std::to_string(dur));
        return true;
    }
    if (cls == "BCS_ChobiCommand_SetChallengeBGMLevel") {
        // BCS_ChobiCommand_SetChallengeBGMLevel (x64 0x144D73FA0): Level -> progress subsystem.
        const int level = int(num("Level", 0));
        const bool ok = setChallengeBgmLevel(vm, level);
        trace("audio challenge bgm level " + std::to_string(level) + (ok ? " set " : " rejected ") +
              std::to_string(challengeBgmLevel(vm)));
        return true;
    }
    return true;
}

namespace { std::string lineAsset; }
// Diagnostics only (R087): with PV_AUDIO_CLOCK=1 and no output the tests move the sounds themselves;
// a larger number lets the sounds run ahead of the game, as when frames of the console are late.
void silentClock(double dt) {
    static const char* const on = std::getenv("PV_AUDIO_CLOCK");
    if (!on) return;
    static std::vector<float> dump;
    static double left = 0;
    static const double speed = std::max(1.0, std::atof(on));
    left += dt * kRate * speed;
    const int frames = int(left);
    left -= frames;
    dump.assign(std::size_t(frames) * 2, 0.0f);
    if (frames > 0) mixer().mix(dump.data(), frames);
}
void dialogueVoice(pv::vm::Machine& vm, int cmd, const std::string& textKey) {
    mixer().stopNamed("@voice", 0.05);
    lineAsset.clear();
    std::string path, why;
    const pv::io::Value* v = vm.objects.property(cmd, "Voice");
    if (!v || !soundPath(vm, *v, path, why)) path = textKey.empty() ? std::string() : "Bacchus/Audio/Voice/" + textKey;
    if (path.empty() || !mixer().entry(path)) return;
    if (vm.trace) vm.trace("audio play " + path);
    mixer().playAsset(path, Category::Voice, 1.0f, false, 0.0, "@voice", {});
    lineAsset = path;
}
void approachVoice(pv::vm::Machine& vm, const pv::io::Value& sound) {
    std::string path, why;
    if (sound.kind == pv::io::Kind::unknown || !soundPath(vm, sound, path, why)) return;
    mixer().stopNamed("@approach", 0.05);
    if (!mixer().entry(path)) return;
    if (vm.trace) vm.trace("audio play " + path);
    mixer().playAsset(path, Category::Voice, 1.0f, false, 0.0, "@approach", {});
}
std::string voiceLine(double& seconds) {
    const double at = lineAsset.empty() ? -1.0 : mixer().voicePosition("@voice");
    seconds = std::max(0.0, at) / kRate;
    return at < 0 ? std::string() : lineAsset;
}

bool voicePlaying() { return mixer().voiceRemaining("@voice") > 0.0; }

double voiceRemaining() { return mixer().voiceRemaining("@voice"); }

double lineLength() {
    const ManifestEntry* e = lineAsset.empty() ? nullptr : mixer().entry(lineAsset);
    return e ? double(e->samples) / kRate : 0.0;
}

void setVoiceEffect(const std::string& profile, double fade) {
    mixer().setVoiceEffect(profile, fade);
}
void clearVoiceEffect(double fade) {
    mixer().clearVoiceEffect(fade);
}

}  // namespace pv::audio


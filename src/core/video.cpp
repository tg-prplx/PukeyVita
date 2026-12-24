// Portable MP4 demultiplexer (R035). No platform headers; see core/video.hpp.
#include "core/video.hpp"
#include "core/memstat.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <set>
#include <utility>

namespace pv::video {
namespace {

constexpr std::uint32_t fourcc(char a, char b, char c, char d) {
    return (std::uint32_t(Byte(a)) << 24) | (std::uint32_t(Byte(b)) << 16) |
           (std::uint32_t(Byte(c)) << 8) | std::uint32_t(Byte(d));
}
constexpr std::uint32_t FOUR_MOOV = fourcc('m', 'o', 'o', 'v');
constexpr std::uint32_t FOUR_MVHD = fourcc('m', 'v', 'h', 'd');
constexpr std::uint32_t FOUR_TRAK = fourcc('t', 'r', 'a', 'k');
constexpr std::uint32_t FOUR_TKHD = fourcc('t', 'k', 'h', 'd');
constexpr std::uint32_t FOUR_MDIA = fourcc('m', 'd', 'i', 'a');
constexpr std::uint32_t FOUR_MDHD = fourcc('m', 'd', 'h', 'd');
constexpr std::uint32_t FOUR_HDLR = fourcc('h', 'd', 'l', 'r');
constexpr std::uint32_t FOUR_MINf = fourcc('m', 'i', 'n', 'f');
constexpr std::uint32_t FOUR_STBL = fourcc('s', 't', 'b', 'l');
constexpr std::uint32_t FOUR_STSD = fourcc('s', 't', 's', 'd');
constexpr std::uint32_t FOUR_STTS = fourcc('s', 't', 't', 's');
constexpr std::uint32_t FOUR_CTTS = fourcc('c', 't', 't', 's');
constexpr std::uint32_t FOUR_STSC = fourcc('s', 't', 's', 'c');
constexpr std::uint32_t FOUR_STSZ = fourcc('s', 't', 's', 'z');
constexpr std::uint32_t FOUR_STCO = fourcc('s', 't', 'c', 'o');
constexpr std::uint32_t FOUR_CO64 = fourcc('c', 'o', '6', '4');
constexpr std::uint32_t FOUR_STSS = fourcc('s', 't', 's', 's');
constexpr std::uint32_t FOUR_AVCC = fourcc('a', 'v', 'c', 'C');
constexpr std::uint32_t FOUR_HVCC = fourcc('h', 'v', 'c', 'C');
constexpr std::uint32_t FOUR_VPCC = fourcc('v', 'p', 'c', 'C');
constexpr std::uint32_t FOUR_ESDS = fourcc('e', 's', 'd', 's');
constexpr std::uint32_t FOUR_AVC1 = fourcc('a', 'v', 'c', '1');
constexpr std::uint32_t FOUR_AVC3 = fourcc('a', 'v', 'c', '3');
constexpr std::uint32_t FOUR_HVC1 = fourcc('h', 'v', 'c', '1');
constexpr std::uint32_t FOUR_HEV1 = fourcc('h', 'e', 'v', '1');
constexpr std::uint32_t FOUR_VP09 = fourcc('v', 'p', '0', '9');
constexpr std::uint32_t FOUR_MP4A = fourcc('m', 'p', '4', 'a');

std::uint16_t be16(const Byte* p) { return std::uint16_t((std::uint16_t(p[0]) << 8) | p[1]); }
std::uint32_t be32(const Byte* p) {
    return (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) |
           (std::uint32_t(p[2]) << 8) | std::uint32_t(p[3]);
}
std::uint64_t be64(const Byte* p) {
    return (std::uint64_t(be32(p)) << 32) | std::uint64_t(be32(p + 4));
}

struct Box {
    std::uint64_t start = 0;   // relative to the buffer or file
    std::uint64_t size = 0;    // whole box including header
    std::uint32_t type = 0;
    std::uint32_t header = 0;  // 8 or 16
    std::uint64_t payload = 0; // start + header
    std::uint64_t end() const { return start + size; }
};

// Parses one box header inside [pos, limit). Returns false if truncated or invalid.
bool readBox(const Byte* data, std::uint64_t pos, std::uint64_t limit, Box& out) {
    if (pos + 8 > limit) return false;
    const Byte* p = data + pos;
    std::uint64_t size = be32(p);
    out.type = be32(p + 4);
    out.header = 8;
    if (size == 1) {
        if (pos + 16 > limit) return false;
        size = be64(p + 8);
        out.header = 16;
    } else if (size == 0) {
        size = limit - pos;
    }
    if (size < out.header || pos + size > limit) return false;
    out.start = pos;
    out.size = size;
    out.payload = pos + out.header;
    return true;
}

bool nextBox(const Byte* data, std::uint64_t& pos, std::uint64_t limit, Box& out) {
    if (!readBox(data, pos, limit, out)) return false;
    pos = out.end();
    return true;
}

// Reads a child box of type `want` in [begin, end).
bool findChild(const Byte* data, std::uint64_t begin, std::uint64_t end, std::uint32_t want, Box& out) {
    std::uint64_t pos = begin;
    while (pos < end) {
        Box b;
        if (!nextBox(data, pos, end, b)) return false;
        if (b.type == want) { out = b; return true; }
    }
    return false;
}

struct BitReader {
    const std::vector<Byte>& data;
    std::size_t bit = 0;
    bool ok = true;
    explicit BitReader(const std::vector<Byte>& d) : data(d) {}
    std::uint32_t read(unsigned n) {
        std::uint32_t v = 0;
        for (unsigned i = 0; i < n; ++i) {
            if (bit >= data.size() * 8) { ok = false; return 0; }
            v = (v << 1) | ((data[bit >> 3] >> (7 - (bit & 7))) & 1u);
            ++bit;
        }
        return v;
    }
    std::uint32_t ue() {
        unsigned zeros = 0;
        while (read(1) == 0) {
            if (!ok) return 0;
            if (++zeros > 31) { ok = false; return 0; }
        }
        return ((1u << zeros) - 1u) + read(zeros);
    }
    std::int32_t se() {
        const std::uint32_t v = ue();
        if (!ok) return 0;
        return (v & 1u) ? std::int32_t((v + 1) / 2) : -std::int32_t(v / 2);
    }
};

std::vector<Byte> removeEpb(const Byte* src, std::size_t n) {
    std::vector<Byte> out;
    out.reserve(n);
    int zeros = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const Byte c = src[i];
        if (zeros >= 2 && c == 3) {
            zeros = 0;
            continue;
        }
        out.push_back(c);
        if (c == 0) ++zeros;
        else zeros = 0;
    }
    return out;
}

bool profileHasChroma(std::uint32_t profile) {
    switch (profile) {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86:
    case 118: case 128: case 138: case 139: case 134: case 135:
        return true;
    default:
        return false;
    }
}

struct SpsInfo {
    std::uint32_t profile = 0, level = 0;
    std::uint32_t macroblockWidth = 0, macroblockHeight = 0;
    std::uint32_t width = 0, height = 0;
    std::uint32_t maxRefFrames = 0;
    std::uint32_t chromaFormat = 1;
    std::uint32_t bitDepth = 8;
};

// Parses an H.264 SPS NAL (including the NAL header byte).
bool parseSps(const Byte* nal, std::size_t n, SpsInfo& out) {
    if (n < 4) return false;
    const std::vector<Byte> rbsp = removeEpb(nal + 1, n - 1);
    BitReader r(rbsp);
    SpsInfo s;
    s.profile = r.read(8);
    r.read(8); // constraint flags
    s.level = r.read(8);
    r.ue();    // seq_parameter_set_id
    if (profileHasChroma(s.profile)) {
        s.chromaFormat = r.ue();
        if (s.chromaFormat == 3) r.read(1);
        const std::uint32_t luma = r.ue();
        r.ue(); // bit_depth_chroma_minus8
        s.bitDepth = 8 + luma;
        r.read(1); // qpprime_y_zero_transform_bypass_flag
        if (r.read(1)) {
            const std::uint32_t lists = (s.chromaFormat != 3) ? 8 : 12;
            for (std::uint32_t i = 0; i < lists && r.ok; ++i) {
                if (!r.read(1)) continue;
                const std::uint32_t count = (i < 6) ? 16 : 64;
                std::int32_t last = 8, next = 8;
                for (std::uint32_t j = 0; j < count && r.ok; ++j) {
                    if (next != 0) {
                        std::int32_t v = (last + r.se() + 256) % 256;
                        if (v < 0) v += 256;
                        next = v;
                    }
                    last = next ? next : last;
                }
            }
        }
    }
    r.ue(); // log2_max_frame_num_minus4
    const std::uint32_t pocType = r.ue();
    if (pocType == 0) {
        r.ue();
    } else if (pocType == 1) {
        r.read(1);
        r.se();
        r.se();
        const std::uint32_t cycle = r.ue();
        if (cycle > 256) return false;
        for (std::uint32_t i = 0; i < cycle; ++i) r.se();
    }
    s.maxRefFrames = r.ue();
    r.read(1); // gaps_in_frame_num_value_allowed_flag
    const std::uint32_t widthMbs = r.ue() + 1;
    const std::uint32_t heightMap = r.ue() + 1;
    const std::uint32_t frameMbsOnly = r.read(1);
    if (!frameMbsOnly) r.read(1);
    r.read(1); // direct_8x8_inference_flag
    std::uint32_t cropLeft = 0, cropRight = 0, cropTop = 0, cropBottom = 0;
    if (r.read(1)) {
        cropLeft = r.ue();
        cropRight = r.ue();
        cropTop = r.ue();
        cropBottom = r.ue();
    }
    if (!r.ok) return false;
    s.macroblockWidth = widthMbs * 16;
    s.macroblockHeight = (2 - frameMbsOnly) * heightMap * 16;
    std::uint32_t cropUnitX = 1, cropUnitY = 2 - frameMbsOnly;
    if (s.chromaFormat != 0) {
        const std::uint32_t subW = (s.chromaFormat == 3) ? 1 : 2;
        const std::uint32_t subH = (s.chromaFormat == 1) ? 2 : 1;
        cropUnitX = subW;
        cropUnitY = subH * (2 - frameMbsOnly);
    }
    if (s.macroblockWidth <= (cropLeft + cropRight) * cropUnitX ||
        s.macroblockHeight <= (cropTop + cropBottom) * cropUnitY) return false;
    s.width = s.macroblockWidth - (cropLeft + cropRight) * cropUnitX;
    s.height = s.macroblockHeight - (cropTop + cropBottom) * cropUnitY;
    out = s;
    return true;
}

struct AvcConfig {
    std::uint32_t profile = 0, level = 0;
    std::uint8_t lengthSize = 0;
    std::vector<std::vector<Byte>> sps, pps;
};

bool parseAvcConfig(const Byte* p, std::size_t n, AvcConfig& out) {
    if (n < 7) return false;
    out.profile = p[1];
    out.level = p[3];
    out.lengthSize = std::uint8_t((p[4] & 3) + 1);
    std::size_t at = 5;
    const std::uint32_t nsps = p[at++] & 0x1f;
    for (std::uint32_t i = 0; i < nsps; ++i) {
        if (at + 2 > n) return false;
        const std::size_t len = be16(p + at);
        at += 2;
        if (at + len > n || !len) return false;
        out.sps.emplace_back(p + at, p + at + len);
        at += len;
    }
    if (at >= n) return false;
    const std::uint32_t npps = p[at++];
    for (std::uint32_t i = 0; i < npps; ++i) {
        if (at + 2 > n) return false;
        const std::size_t len = be16(p + at);
        at += 2;
        if (at + len > n || !len) return false;
        out.pps.emplace_back(p + at, p + at + len);
        at += len;
    }
    return !out.sps.empty() && !out.pps.empty();
}

// MPEG-4 descriptor header (tag + variable-length size).
bool readDescriptor(const Byte* p, std::size_t n, std::size_t& at, Byte& tag,
                    const Byte*& body, std::size_t& len) {
    if (at >= n) return false;
    tag = p[at++];
    len = 0;
    for (int i = 0; i < 4; ++i) {
        if (at >= n) return false;
        const Byte c = p[at++];
        len = (len << 7) | (c & 0x7fu);
        if (!(c & 0x80)) break;
    }
    if (at + len > n) return false;
    body = p + at;
    at += len;
    return true;
}

void parseEsds(const Byte* p, std::size_t n, AudioTrack& a) {
    if (n < 5) return;
    std::size_t at = 4; // full box version/flags
    Byte tag = 0;
    const Byte* es = nullptr;
    std::size_t esLen = 0;
    if (!readDescriptor(p, n, at, tag, es, esLen) || tag != 0x03 || esLen < 3) return;
    std::size_t q = 3;
    const Byte flags = es[2];
    if (flags & 0x80) q += 2;
    if (flags & 0x40) {
        if (q >= esLen) return;
        q += 1 + es[q];
    }
    if (flags & 0x20) q += 2;
    const Byte* dcd = nullptr;
    std::size_t dcdLen = 0;
    if (!readDescriptor(es, esLen, q, tag, dcd, dcdLen) || tag != 0x04 || dcdLen < 13) return;
    a.objectType = dcd[0];
    if (dcdLen > 13) {
        std::size_t r = 13;
        const Byte* dsi = nullptr;
        std::size_t dsiLen = 0;
        if (readDescriptor(dcd, dcdLen, r, tag, dsi, dsiLen) && tag == 0x05 && dsiLen) {
            a.config.assign(dsi, dsi + dsiLen);
            BitReader br(a.config);
            std::uint32_t aot = br.read(5);
            if (aot == 31) aot = 32 + br.read(6);
            if (aot == 6) { /* reserved */ }
            a.audioObjectType = aot;
            const std::uint32_t sfi = br.read(4);
            a.samplingIndex = sfi;
            if (sfi == 15) {
                const std::uint32_t rate = br.read(24);
                if (a.sampleRate == 0) a.sampleRate = rate;
            } else if (a.sampleRate == 0) {
                static const std::uint32_t kRates[13] = {96000, 88200, 64000, 48000, 44100, 32000,
                                                          24000, 22050, 16000, 12000, 11025, 8000, 7350};
                if (sfi < 13) a.sampleRate = kRates[sfi];
            }
            a.channelConfig = br.read(4);
        }
    }
}

struct RawTable {
    bool hasStsd = false, hasStts = false, hasStsc = false, hasStsz = false, hasChunks = false;
    bool hasCtts = false, hasStss = false;
    std::uint32_t stsdWidth = 0, stsdHeight = 0;
    std::uint32_t entryType = 0;
    std::uint32_t avcProfile = 0, avcLevel = 0;
    std::uint8_t avcLengthSize = 0;
    std::vector<Byte> sps, pps, configAnnexB;
    SpsInfo spsInfo;
    AudioTrack audioFields;
    std::uint32_t sampleDescIndex = 0;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> stts;
    std::vector<std::pair<std::uint32_t, std::int32_t>> ctts;
    std::vector<std::array<std::uint32_t, 3>> stsc;
    std::uint32_t fixedSize = 0, sampleCount = 0;
    std::vector<std::uint32_t> sizes;
    std::vector<std::uint64_t> chunks;
    std::vector<std::uint32_t> syncSamples;
};

bool parseVisualEntry(const Byte* data, const Box& entry, RawTable& t, std::string& err) {
    const std::size_t payloadLen = std::size_t(entry.size - entry.header);
    const Byte* p = data + entry.payload;
    if (payloadLen < 78) { err = "short visual sample entry"; return false; }
    t.stsdWidth = be16(p + 24);
    t.stsdHeight = be16(p + 26);
    const std::uint64_t childBegin = entry.payload + 78;
    const std::uint64_t childEnd = entry.end();
    std::uint64_t pos = childBegin;
    AvcConfig avc;
    bool haveAvc = false;
    bool haveHvc = false, haveVp = false;
    while (pos < childEnd) {
        Box b;
        if (!nextBox(data, pos, childEnd, b)) break;
        if (b.type == FOUR_AVCC) {
            const std::size_t len = std::size_t(b.size - b.header);
            if (!parseAvcConfig(data + b.payload, len, avc)) { err = "bad avcC"; return false; }
            haveAvc = true;
        } else if (b.type == FOUR_HVCC) {
            const std::size_t len = std::size_t(b.size - b.header);
            if (len >= 23) {
                t.avcProfile = data[b.payload + 1];
                t.avcLevel = data[b.payload + 13];
                haveHvc = true;
            }
        } else if (b.type == FOUR_VPCC) {
            const std::size_t len = std::size_t(b.size - b.header);
            if (len >= 6) {
                t.avcProfile = data[b.payload + 4];
                t.avcLevel = data[b.payload + 5];
                haveVp = true;
            }
        }
    }
    if (t.entryType == FOUR_AVC1 || t.entryType == FOUR_AVC3) {
        if (!haveAvc) { err = "avc1 without avcC"; return false; }
        t.avcProfile = avc.profile;
        t.avcLevel = avc.level;
        t.avcLengthSize = avc.lengthSize;
        if (avc.sps.empty() || avc.pps.empty()) { err = "avcC without SPS/PPS"; return false; }
        t.sps = avc.sps.front();
        t.pps = avc.pps.front();
        if (!parseSps(avc.sps.front().data(), avc.sps.front().size(), t.spsInfo)) {
            err = "bad SPS in avcC";
            return false;
        }
        auto append = [&](const std::vector<Byte>& nal) {
            t.configAnnexB.push_back(0);
            t.configAnnexB.push_back(0);
            t.configAnnexB.push_back(0);
            t.configAnnexB.push_back(1);
            t.configAnnexB.insert(t.configAnnexB.end(), nal.begin(), nal.end());
        };
        for (auto& n : avc.sps) append(n);
        for (auto& n : avc.pps) append(n);
    } else if ((t.entryType == FOUR_HVC1 || t.entryType == FOUR_HEV1) && !haveHvc) {
        err = "hevc without hvcC";
        return false;
    } else if (t.entryType == FOUR_VP09 && !haveVp) {
        err = "vp09 without vpcC";
        return false;
    }
    return true;
}

bool parseAudioEntry(const Byte* data, const Box& entry, RawTable& t, std::string& err) {
    const std::size_t payloadLen = std::size_t(entry.size - entry.header);
    const Byte* p = data + entry.payload;
    if (payloadLen < 28) { err = "short audio sample entry"; return false; }
    t.audioFields.channels = be16(p + 16);
    t.audioFields.sampleRate = be32(p + 24) >> 16;
    const std::uint64_t childBegin = entry.payload + 28;
    const std::uint64_t childEnd = entry.end();
    std::uint64_t pos = childBegin;
    while (pos < childEnd) {
        Box b;
        if (!readBox(data, pos, childEnd, b)) break;
        pos = b.end();
        if (b.type == FOUR_ESDS) {
            parseEsds(data + b.payload, std::size_t(b.size - b.header), t.audioFields);
        }
    }
    return true;
}

bool parseStbl(const Byte* data, const Box& stbl, RawTable& t, std::string& err) {
    std::uint64_t pos = stbl.payload;
    const std::uint64_t end = stbl.end();
    while (pos < end) {
        Box b;
        if (!nextBox(data, pos, end, b)) { err = "bad stbl box"; return false; }
        const std::size_t len = std::size_t(b.size - b.header);
        const Byte* p = data + b.payload;
        if (b.type == FOUR_STSD) {
            if (len < 8) { err = "short stsd"; return false; }
            const std::uint32_t count = be32(p + 4);
            if (!count) { err = "empty stsd"; return false; }
            Box entry;
            std::uint64_t epos = b.payload + 8;
            if (!readBox(data, epos, b.end(), entry)) { err = "bad stsd entry"; return false; }
            t.entryType = entry.type;
            if (entry.type == FOUR_AVC1 || entry.type == FOUR_AVC3 || entry.type == FOUR_HVC1 ||
                entry.type == FOUR_HEV1 || entry.type == FOUR_VP09) {
                if (!parseVisualEntry(data, entry, t, err)) return false;
            } else if (entry.type == FOUR_MP4A || entry.type == fourcc('a', 'c', '-', '3') ||
                       entry.type == fourcc('e', 'c', '-', '3')) {
                if (!parseAudioEntry(data, entry, t, err)) return false;
            }
            t.hasStsd = true;
        } else if (b.type == FOUR_STTS) {
            if (len < 8) { err = "short stts"; return false; }
            const std::uint32_t count = be32(p + 4);
            if (len < 8 + std::size_t(count) * 8) { err = "short stts entries"; return false; }
            t.stts.clear();
            t.stts.reserve(count);
            for (std::uint32_t i = 0; i < count; ++i) {
                t.stts.push_back({be32(p + 8 + std::size_t(i) * 8), be32(p + 12 + std::size_t(i) * 8)});
            }
            t.hasStts = true;
        } else if (b.type == FOUR_CTTS) {
            if (len < 8) { err = "short ctts"; return false; }
            const std::uint32_t version = p[0];
            const std::uint32_t count = be32(p + 4);
            if (len < 8 + std::size_t(count) * 8) { err = "short ctts entries"; return false; }
            t.ctts.clear();
            t.ctts.reserve(count);
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::uint32_t cnt = be32(p + 8 + std::size_t(i) * 8);
                const std::uint32_t raw = be32(p + 12 + std::size_t(i) * 8);
                const std::int32_t off = (version == 1) ? std::int32_t(raw) : std::int32_t(raw & 0x7fffffffu);
                t.ctts.push_back({cnt, off});
            }
            t.hasCtts = true;
        } else if (b.type == FOUR_STSZ) {
            if (len < 12) { err = "short stsz"; return false; }
            t.fixedSize = be32(p + 4);
            t.sampleCount = be32(p + 8);
            if (t.sampleCount > 2'000'000u) { err = "too many samples"; return false; }
            if (t.fixedSize) {
                t.sizes.assign(t.sampleCount, t.fixedSize);
            } else {
                if (len < 12 + std::size_t(t.sampleCount) * 4) { err = "short stsz entries"; return false; }
                t.sizes.resize(t.sampleCount);
                for (std::uint32_t i = 0; i < t.sampleCount; ++i)
                    t.sizes[i] = be32(p + 12 + std::size_t(i) * 4);
            }
            t.hasStsz = true;
        } else if (b.type == FOUR_STSC) {
            if (len < 8) { err = "short stsc"; return false; }
            const std::uint32_t count = be32(p + 4);
            if (len < 8 + std::size_t(count) * 12) { err = "short stsc entries"; return false; }
            t.stsc.clear();
            t.stsc.reserve(count);
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::size_t at = 8 + std::size_t(i) * 12;
                t.stsc.push_back({be32(p + at), be32(p + at + 4), be32(p + at + 8)});
            }
            t.hasStsc = true;
        } else if (b.type == FOUR_STCO || b.type == FOUR_CO64) {
            if (len < 8) { err = "short stco"; return false; }
            const std::uint32_t count = be32(p + 4);
            const std::size_t elem = (b.type == FOUR_CO64) ? 8 : 4;
            if (len < 8 + std::size_t(count) * elem) { err = "short chunk offsets"; return false; }
            t.chunks.resize(count);
            for (std::uint32_t i = 0; i < count; ++i) {
                t.chunks[i] = (elem == 8) ? be64(p + 8 + std::size_t(i) * 8)
                                          : std::uint64_t(be32(p + 8 + std::size_t(i) * 4));
            }
            t.hasChunks = true;
        } else if (b.type == FOUR_STSS) {
            if (len < 8) { err = "short stss"; return false; }
            const std::uint32_t count = be32(p + 4);
            if (len < 8 + std::size_t(count) * 4) { err = "short stss entries"; return false; }
            t.syncSamples.resize(count);
            for (std::uint32_t i = 0; i < count; ++i) t.syncSamples[i] = be32(p + 8 + std::size_t(i) * 4);
            t.hasStss = true;
        }
    }
    return true;
}

bool expandSamples(const RawTable& t, std::uint32_t timescale, std::vector<Sample>& out,
                   std::string& err) {
    const std::uint32_t n = t.sampleCount;
    if (!t.hasStts) { err = "missing stts"; return false; }
    if (!t.hasStsc && n) { err = "missing stsc"; return false; }
    if (!t.hasChunks && n) { err = "missing stco/co64"; return false; }
    std::vector<std::int64_t> dts(n);
    std::vector<std::uint32_t> dur(n);
    std::uint32_t at = 0;
    std::int64_t clock = 0;
    for (auto& e : t.stts) {
        for (std::uint32_t k = 0; k < e.first; ++k) {
            if (at >= n) { err = "stts has more samples than stsz"; return false; }
            dts[at] = clock;
            dur[at] = e.second;
            clock += e.second;
            ++at;
        }
    }
    if (at != n) { err = "stts has fewer samples than stsz"; return false; }
    std::vector<std::int32_t> cts(n, 0);
    if (t.hasCtts) {
        std::uint32_t idx = 0;
        for (auto& e : t.ctts) {
            for (std::uint32_t k = 0; k < e.first && idx < n; ++k) cts[idx++] = e.second;
        }
    }
    std::vector<Byte> key(n, t.hasStss ? 0 : 1);
    if (t.hasStss) {
        for (std::uint32_t s : t.syncSamples) if (s >= 1 && s <= n) key[s - 1] = 1;
    }
    out.clear();
    out.reserve(n);
    std::uint32_t si = 0;
    for (std::size_t ci = 1; ci <= t.chunks.size(); ++ci) {
        const std::array<std::uint32_t, 3>* entry = nullptr;
        for (auto& e : t.stsc) {
            if (e[0] <= ci) entry = &e;
            else break;
        }
        if (!entry) { err = "stsc has no entry for chunk"; return false; }
        std::uint64_t offset = t.chunks[ci - 1];
        for (std::uint32_t k = 0; k < entry->at(1) && si < n; ++k) {
            Sample s;
            s.offset = offset;
            s.size = t.sizes[si];
            if (s.offset > std::numeric_limits<std::uint64_t>::max() - s.size) {
                err = "sample offset overflow";
                return false;
            }
            s.dts = dts[si];
            s.pts = dts[si] + cts[si];
            s.time = timescale ? double(s.pts) / double(timescale) : 0.0;
            s.dtsSeconds = timescale ? double(s.dts) / double(timescale) : 0.0;
            s.duration = timescale ? double(dur[si]) / double(timescale) : 0.0;
            s.key = key[si] != 0;
            out.push_back(s);
            offset += s.size;
            ++si;
        }
    }
    if (si != n) { err = "chunk map covers fewer samples than stsz"; return false; }
    return true;
}

bool expandVideoSamples(const RawTable& t, std::uint32_t timescale, std::uint64_t durationTicks,
                        std::vector<Sample>& out, VideoTrack& vt, std::string& err) {
    if (!expandSamples(t, timescale, out, err)) return false;
    const std::uint32_t n = t.sampleCount;
    vt.sampleCount = n;
    vt.keyframes = 0;
    for (auto& s : out) if (s.key) ++vt.keyframes;
    if (timescale && durationTicks) vt.fps = double(n) * double(timescale) / double(durationTicks);
    return true;
}

} // namespace

bool Mp4::fail(const std::string& message) {
    lastError = message;
    return false;
}

bool Mp4::parseAvcc(const std::vector<Byte>& avcc, std::vector<Byte>& sps,
                    std::vector<Byte>& pps, std::uint8_t& lengthSize,
                    std::uint32_t& profile, std::uint32_t& level) {
    AvcConfig c;
    if (!parseAvcConfig(avcc.data(), avcc.size(), c)) return false;
    sps = c.sps.front();
    pps = c.pps.front();
    lengthSize = c.lengthSize;
    profile = c.profile;
    level = c.level;
    return true;
}

bool Mp4::open(const Input& source) {
    const Input src = source;
    *this = Mp4{};
    if (!src.read || !src.size) return fail("empty input");
    if (src.size < 16) return fail("short file");
    in = src;
    // Locate moov at top level.
    std::uint64_t pos = 0;
    std::vector<Byte> moov;
    std::uint64_t moovRead = 0;
    while (pos + 8 <= src.size) {
        Byte header[16]{};
        const std::uint32_t want = 16;
        const std::uint32_t take = (src.size - pos < want) ? std::uint32_t(src.size - pos) : want;
        if (!src.range(pos, header, take)) return fail("read error in top-level box header");
        std::uint64_t size = be32(header);
        const std::uint32_t type = be32(header + 4);
        std::uint32_t h = 8;
        if (size == 1) {
            if (take < 16) return fail("short largesize box");
            size = be64(header + 8);
            h = 16;
        } else if (size == 0) {
            size = src.size - pos;
        }
        if (size < h || size > src.size - pos) return fail("invalid top-level box size");
        if (type == FOUR_MOOV) {
            if (size > 64u * 1024u * 1024u) return fail("moov too large");
            moov.resize(std::size_t(size));
            pv::memstat::trackVector(moov.data(), pv::memstat::Cat::video, moov.capacity(), 1, "moov");
            if (!src.range(pos, moov.data(), std::uint32_t(size))) return fail("read moov failed");
            moovRead = h;
            break;
        }
        pos += size;
    }
    if (moov.empty()) return fail("no moov box");
    Box root;
    root.start = 0;
    root.size = moov.size();
    root.type = FOUR_MOOV;
    root.header = std::uint32_t(moovRead);
    root.payload = moovRead;
    if (root.payload > root.size) return fail("bad moov header");

    Box mvhd;
    if (findChild(moov.data(), root.payload, root.size, FOUR_MVHD, mvhd)) {
        const std::size_t len = std::size_t(mvhd.size - mvhd.header);
        const Byte* p = moov.data() + mvhd.payload;
        if (len >= 20) {
            if (p[0] == 1 && len >= 32) {
                mvhdTimescale = be32(p + 20);
                mvhdDurationTicks = be64(p + 24);
            } else {
                mvhdTimescale = be32(p + 12);
                mvhdDurationTicks = be32(p + 16);
            }
            if (mvhdTimescale) movieDuration = double(mvhdDurationTicks) / double(mvhdTimescale);
        }
    }
    // Tracks: parse every trak, keep first video and first audio.
    std::uint64_t tpos = root.payload;
    while (tpos < root.size) {
        Box box;
        if (!nextBox(moov.data(), tpos, root.size, box)) return fail("bad moov child box");
        if (box.type != FOUR_TRAK) continue;
        Box mdia, tkhd, mdhd, hdlr, minf, stbl;
        if (!findChild(moov.data(), box.payload, box.end(), FOUR_MDIA, mdia)) continue;
        if (!findChild(moov.data(), mdia.payload, mdia.end(), FOUR_MDHD, mdhd)) continue;
        if (!findChild(moov.data(), mdia.payload, mdia.end(), FOUR_HDLR, hdlr)) continue;
        if (!findChild(moov.data(), mdia.payload, mdia.end(), FOUR_MINf, minf)) continue;
        if (!findChild(moov.data(), minf.payload, minf.end(), FOUR_STBL, stbl)) continue;
        const Byte* hp = moov.data() + hdlr.payload;
        const std::size_t hlen = std::size_t(hdlr.size - hdlr.header);
        if (hlen < 12) continue;
        const char handler0 = char(hp[8]), handler1 = char(hp[9]), handler2 = char(hp[10]), handler3 = char(hp[11]);
        // Handler type 'vide' or 'soun'.
        const bool isVideo = handler0 == 'v' && handler1 == 'i' && handler2 == 'd' && handler3 == 'e';
        const bool isAudio = handler0 == 's' && handler1 == 'o' && handler2 == 'u' && handler3 == 'n';
        if (!isVideo && !isAudio) continue;
        if ((isVideo && hasVideoTrack) || (isAudio && audio.present)) continue;
        RawTable table;
        if (!parseStbl(moov.data(), stbl, table, lastError)) return false;
        if (!table.hasStsd) return fail("missing stsd");
        std::uint32_t timescale = 0;
        std::uint64_t durationTicks = 0;
        const Byte* mp = moov.data() + mdhd.payload;
        const std::size_t mlen = std::size_t(mdhd.size - mdhd.header);
        if (mlen >= 20) {
            if (mp[0] == 1 && mlen >= 32) {
                timescale = be32(mp + 20);
                durationTicks = be64(mp + 24);
            } else {
                timescale = be32(mp + 12);
                durationTicks = be32(mp + 16);
            }
        }
        std::uint32_t trackId = 0;
        std::uint32_t tkWidth = 0, tkHeight = 0;
        if (findChild(moov.data(), box.payload, box.end(), FOUR_TKHD, tkhd)) {
            const Byte* tp = moov.data() + tkhd.payload;
            const std::size_t tlen = std::size_t(tkhd.size - tkhd.header);
            if (tlen >= 84) {
                if (tp[0] == 1) {
                    if (tlen >= 96) {
                        trackId = be32(tp + 20);
                        tkWidth = be32(tp + 88) >> 16;
                        tkHeight = be32(tp + 92) >> 16;
                    }
                } else {
                    trackId = be32(tp + 12);
                    tkWidth = be32(tp + 76) >> 16;
                    tkHeight = be32(tp + 80) >> 16;
                }
            }
        }
        if (isVideo) {
            hasVideoTrack = true;
            vt = VideoTrack{};
            vt.trackId = trackId;
            vt.timescale = timescale;
            vt.durationTicks = durationTicks;
            vt.duration = timescale ? double(durationTicks) / double(timescale) : 0.0;
            vt.width = tkWidth ? tkWidth : table.stsdWidth;
            vt.height = tkHeight ? tkHeight : table.stsdHeight;
            vt.profile = table.avcProfile;
            vt.level = table.avcLevel;
            vt.lengthSize = table.avcLengthSize;
            vt.maxRefFrames = table.spsInfo.maxRefFrames;
            vt.spsWidth = table.spsInfo.width;
            vt.spsHeight = table.spsInfo.height;
            vt.macroblockWidth = table.spsInfo.macroblockWidth;
            vt.macroblockHeight = table.spsInfo.macroblockHeight;
            vt.sps = table.sps;
            vt.pps = table.pps;
            vt.configAnnexB = table.configAnnexB;
            if (table.entryType == FOUR_AVC1 || table.entryType == FOUR_AVC3) {
                vt.codec = Codec::h264;
                vt.codecName = table.entryType == FOUR_AVC1 ? "avc1" : "avc3";
            } else if (table.entryType == FOUR_HVC1 || table.entryType == FOUR_HEV1) {
                vt.codec = Codec::hevc;
                vt.codecName = table.entryType == FOUR_HVC1 ? "hvc1" : "hev1";
            } else if (table.entryType == FOUR_VP09) {
                vt.codec = Codec::vp9;
                vt.codecName = "vp09";
            } else {
                vt.codec = Codec::other;
                const char c0 = char(table.entryType >> 24), c1 = char(table.entryType >> 16),
                           c2 = char(table.entryType >> 8), c3 = char(table.entryType);
                vt.codecName = std::string{c0, c1, c2, c3};
            }
            if (!expandVideoSamples(table, timescale, durationTicks, videoSamples, vt, lastError))
                return false;
        } else {
            audio.present = true;
            audio.trackId = trackId;
            audio.timescale = timescale;
            audio.durationTicks = durationTicks;
            audio.duration = timescale ? double(durationTicks) / double(timescale) : 0.0;
            audio.sampleCount = table.sampleCount;
            audio.channels = table.audioFields.channels;
            audio.sampleRate = table.audioFields.sampleRate;
            audio.objectType = table.audioFields.objectType;
            audio.audioObjectType = table.audioFields.audioObjectType;
            audio.samplingIndex = table.audioFields.samplingIndex;
            audio.channelConfig = table.audioFields.channelConfig;
            audio.config = table.audioFields.config;
            const char c0 = char(table.entryType >> 24), c1 = char(table.entryType >> 16),
                       c2 = char(table.entryType >> 8), c3 = char(table.entryType);
            audio.codecName = std::string{c0, c1, c2, c3};
            if (!expandSamples(table, timescale, audioTrackSamples, lastError)) return false;
        }
    }
    pv::memstat::trackVector(videoSamples.data(), pv::memstat::Cat::video,
                             videoSamples.capacity() * sizeof(Sample), videoSamples.size(), "mp4_samples");
    pv::memstat::trackVector(audioTrackSamples.data(), pv::memstat::Cat::video,
                             audioTrackSamples.capacity() * sizeof(Sample), audioTrackSamples.size(), "mp4_audio_samples");
    pv::memstat::trackVector(vt.sps.data(), pv::memstat::Cat::video, vt.sps.capacity(), 0, "mp4_config");
    pv::memstat::trackVector(vt.pps.data(), pv::memstat::Cat::video, vt.pps.capacity(), 0, "mp4_config");
    pv::memstat::trackVector(vt.configAnnexB.data(), pv::memstat::Cat::video, vt.configAnnexB.capacity(), 0, "mp4_config");
    pv::memstat::trackVector(audio.config.data(), pv::memstat::Cat::video, audio.config.capacity(), 0, "mp4_config");
    opened = true;
    return true;
}

std::size_t Mp4::sampleAt(double seconds) const {
    if (videoSamples.empty()) return 0;
    std::size_t lo = 0, hi = videoSamples.size();
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (videoSamples[mid].time <= seconds) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return 0;
    return lo - 1;
}

bool Mp4::readSample(std::size_t index, std::vector<Byte>& out) const {
    if (index >= videoSamples.size()) return false;
    const Sample& s = videoSamples[index];
    if (s.offset > in.size || s.size > in.size - s.offset) return false;
    out.resize(s.size);
    if (!s.size) return true;
    return in.range(s.offset, out.data(), s.size);
}

std::size_t Mp4::audioSampleAt(double seconds) const {
    if (audioTrackSamples.empty()) return 0;
    std::size_t lo = 0, hi = audioTrackSamples.size();
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        if (audioTrackSamples[mid].time <= seconds) lo = mid + 1;
        else hi = mid;
    }
    return lo ? lo - 1 : 0;
}

bool Mp4::readAudioSample(std::size_t index, std::vector<Byte>& out) const {
    if (index >= audioTrackSamples.size()) return false;
    const Sample& s = audioTrackSamples[index];
    if (s.offset > in.size || s.size > in.size - s.offset) return false;
    out.resize(s.size);
    if (!s.size) return true;
    return in.range(s.offset, out.data(), s.size);
}

bool Mp4::audioAdts(std::vector<Byte>& out, const std::atomic<bool>* cancel) const {
    out.clear();
    if (!audio.present || audioTrackSamples.empty()) return false;
    if (audio.codecName != "mp4a" || audio.objectType != 0x40) return false;
    const std::uint32_t aot = audio.audioObjectType ? audio.audioObjectType : 2;
    if (aot < 1 || aot > 4) return false;            // ADTS profile field only has 4 values
    const std::uint32_t profile = aot - 1;
    static const std::uint32_t kRates[13] = {96000, 88200, 64000, 48000, 44100, 32000,
                                              24000, 22050, 16000, 12000, 11025, 8000, 7350};
    std::uint32_t sfi = 3;
    bool haveSfi = false;
    if (!audio.config.empty() && audio.samplingIndex < 13) {
        sfi = audio.samplingIndex;
        haveSfi = true;
    }
    if (!haveSfi) {
        sfi = 3;
        for (std::uint32_t i = 0; i < 13; ++i)
            if (kRates[i] == audio.sampleRate) { sfi = i; break; }
    }
    std::uint32_t chCfg = 2;
    if (!audio.config.empty() && audio.channelConfig >= 1 && audio.channelConfig <= 7)
        chCfg = audio.channelConfig;
    else if (audio.channels >= 1 && audio.channels <= 7)
        chCfg = audio.channels;
    std::uint64_t total = 0;
    for (const auto& s : audioTrackSamples) total += 7 + std::uint64_t(s.size);
    out.reserve(std::size_t(total));
    std::vector<Byte> raw;
    for (const auto& s : audioTrackSamples) {
        if (cancel && (std::size_t(&s - audioTrackSamples.data()) & 63u) == 0 &&
            cancel->load(std::memory_order_relaxed)) {
            lastError = "audioAdts cancelled";
            return false;
        }
        const std::uint64_t frameLen = 7 + s.size;
        if (frameLen > 0x1fff) return false;
        if (!readAudioSample(std::size_t(&s - audioTrackSamples.data()), raw)) return false;
        Byte h[7];
        h[0] = 0xFF;
        h[1] = 0xF1;                                 // MPEG-4, layer 0, protection_absent
        h[2] = Byte(((profile & 3) << 6) | ((sfi & 0xF) << 2) | ((chCfg >> 2) & 1));
        h[3] = Byte(((chCfg & 3) << 6) | ((frameLen >> 11) & 3));
        h[4] = Byte((frameLen >> 3) & 0xFF);
        h[5] = Byte(((frameLen & 7) << 5) | 0x1F);
        h[6] = 0xFC;
        out.insert(out.end(), h, h + 7);
        out.insert(out.end(), raw.begin(), raw.end());
    }
    return true;
}

bool Mp4::packet(std::size_t index, Packet& out, bool withCodecConfig) const {
    if (index >= videoSamples.size()) return false;
    const Sample& s = videoSamples[index];
    out = Packet{};
    out.time = s.time;
    out.dts = s.dtsSeconds;
    out.duration = s.duration;
    out.key = s.key;
    if (vt.codec != Codec::h264) {
        lastError = "packet(): not H.264";
        return false;
    }
    if (vt.lengthSize < 1 || vt.lengthSize > 4) {
        lastError = "packet(): bad NAL length size";
        return false;
    }
    std::vector<Byte> raw;
    if (!readSample(index, raw)) {
        lastError = "packet(): sample read failed";
        return false;
    }
    // First inspect NAL types to avoid duplicate SPS/PPS on key frames.
    bool hasSps = false, hasPps = false;
    {
        std::size_t at = 0;
        while (at + vt.lengthSize <= raw.size()) {
            std::uint32_t len = 0;
            for (std::uint8_t k = 0; k < vt.lengthSize; ++k) len = (len << 8) | raw[at + k];
            at += vt.lengthSize;
            if (len > raw.size() - at) { lastError = "packet(): bad NAL length"; return false; }
            if (len) {
                const std::uint32_t nalType = raw[at] & 0x1fu;
                if (nalType == 7) hasSps = true;
                if (nalType == 8) hasPps = true;
            }
            at += len;
        }
        if (at != raw.size()) { lastError = "packet(): trailing bytes"; return false; }
    }
    if (withCodecConfig && s.key && !(hasSps && hasPps)) {
        out.annexB.insert(out.annexB.end(), vt.configAnnexB.begin(), vt.configAnnexB.end());
        // Count NAL units in configAnnexB by scanning start codes.
        for (std::size_t at = 0; at + 4 <= vt.configAnnexB.size(); ++at) {
            if (vt.configAnnexB[at] == 0 && vt.configAnnexB[at + 1] == 0 &&
                vt.configAnnexB[at + 2] == 0 && vt.configAnnexB[at + 3] == 1) {
                ++out.nals;
                at += 3;
            }
        }
    }
    std::size_t at = 0;
    while (at + vt.lengthSize <= raw.size()) {
        std::uint32_t len = 0;
        for (std::uint8_t k = 0; k < vt.lengthSize; ++k) len = (len << 8) | raw[at + k];
        at += vt.lengthSize;
        if (len > raw.size() - at) { lastError = "packet(): bad NAL length"; return false; }
        if (len) {
            out.annexB.push_back(0);
            out.annexB.push_back(0);
            out.annexB.push_back(0);
            out.annexB.push_back(1);
            out.annexB.insert(out.annexB.end(), raw.begin() + std::ptrdiff_t(at),
                              raw.begin() + std::ptrdiff_t(at + len));
            ++out.nals;
        }
        at += len;
    }
    return true;
}

namespace {

std::function<void(const std::string&)>& traceSink() {
    static std::function<void(const std::string&)> sink;
    return sink;
}

} // namespace

void setTrace(std::function<void(const std::string&)> sink) {
    traceSink() = std::move(sink);
}

void trace(const std::string& message) {
    const auto& sink = traceSink();
    if (sink) sink(message);
}

const std::string& overrideDir() {
    static const std::string dir = [] {
#ifdef __vita__
        return std::string("ux0:data/PukeyVita/video/");
#else
        const char* env = std::getenv("PV_VIDEO_DIR");
        if (!env || !*env) return std::string();
        std::string d(env);
        for (char& c : d) if (c == '\\') c = '/';
        while (d.size() > 1 && d.back() == '/') d.pop_back();
        if (!d.empty() && d.back() != '/') d.push_back('/');
        return d;
#endif
    }();
    return dir;
}

bool findOverride(const std::string& pakPath, std::string& path, std::string* relative) {
    const std::string& dir = overrideDir();
    if (dir.empty()) return false;
    static const char prefix[] = "PUKEY_GODDESS_SHOT_TRICK/Content/";
    constexpr std::size_t prefixLen = sizeof(prefix) - 1;
    if (pakPath.size() <= prefixLen || pakPath.compare(0, prefixLen, prefix) != 0) return false;
    const std::string rel = pakPath.substr(prefixLen);
    const std::string candidate = dir + rel;
    std::FILE* f = std::fopen(candidate.c_str(), "rb");
    if (!f) return false;
    std::fclose(f);
    path = candidate;
    if (relative) *relative = rel;
    static std::set<std::string> traced;
    if (traced.insert(pakPath).second) trace("video override " + rel);
    return true;
}

FileSource::~FileSource() { close(); }

bool FileSource::open(const std::string& path) {
    close();
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::setvbuf(f, nullptr, _IONBF, 0);      // whole requests to the card, not 1 KB pieces (R080)
    if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
    const long n = std::ftell(f);
    if (n < 0) { std::fclose(f); return false; }
    if (std::fseek(f, 0, SEEK_SET) != 0) { std::fclose(f); return false; }
    file_ = f;
    size_ = std::uint64_t(n);
    pos_ = 0;
    buf_.resize(256 * 1024);                 // R074: large sequential reads from the card
    bufStart_ = 0;
    bufLen_ = 0;
    return true;
}

void FileSource::close() {
    if (file_) { std::fclose(file_); file_ = nullptr; }
    size_ = pos_ = 0;
    bufStart_ = 0;
    bufLen_ = 0;
}

bool FileSource::fillBuffer(std::uint64_t offset) {
    if (!file_) return false;
    if (offset != pos_) {
        if (offset > 0x7fffffffull) return false;
        if (std::fseek(file_, long(offset), SEEK_SET) != 0) {
            bufLen_ = 0;
            return false;
        }
        pos_ = offset;
    }
    if (buf_.empty()) buf_.resize(std::max<std::uint32_t>(4096u, bufferBytes));
    const std::size_t got = std::fread(buf_.data(), 1, buf_.size(), file_);
    bufStart_ = offset;
    bufLen_ = std::uint32_t(got);
    pos_ += got;
    std::clearerr(file_);
    return got > 0;
}

bool FileSource::read(std::uint64_t offset, Byte* dst, std::uint32_t len) {
    if (!file_) return false;
    if (offset > size_ || len > size_ - offset) return false;
    if (offset > 0x7fffffffull) return false; // fseek takes a 32-bit long on Vita and Windows
    if (!len) return true;
    if (len <= buf_.size()) {
        const std::uint64_t end = offset + len;
        if (bufLen_ == 0 || offset < bufStart_ || end > bufStart_ + bufLen_) {
            // Refill at offset; for sequential continuation keep reading from the file's
            // current position when the cache merely ended (avoids an extra seek).
            if (!fillBuffer(offset)) return false;
        }
        if (end > bufStart_ + bufLen_) return false;
        std::memcpy(dst, buf_.data() + (offset - bufStart_), len);
        return true;
    }
    if (offset != pos_) {
        if (std::fseek(file_, long(offset), SEEK_SET) != 0) return false;
        pos_ = offset;
    }
    if (std::fread(dst, 1, len, file_) != len) return false;
    pos_ += len;
    return true;
}

bool FileSource::readThunk(void* context, std::uint64_t offset, Byte* dst, std::uint32_t len) {
    return static_cast<FileSource*>(context)->read(offset, dst, len);
}

Input FileSource::input() {
    Input in;
    in.context = this;
    in.read = &FileSource::readThunk;
    in.size = size_;
    return in;
}

} // namespace pv::video

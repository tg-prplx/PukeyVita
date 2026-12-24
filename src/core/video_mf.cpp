// Windows Media Foundation decoder for pv::video::Decoder (R035).
// Opens an MP4 through an Input callback (PAK ranges or memory) without loading the whole
// file, reads video samples sequentially, keeps one RGBA frame and optionally downscales it.
// No Media Foundation headers are visible outside this file.
#include "core/video.hpp"
#include "core/memstat.hpp"
#include "core/watchdog.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#include <objbase.h>
#include <propidl.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>

namespace pv::video {
namespace {

class MFDecoder;
long long gMfAccounted = 0;
long long gMfBaseExternal = 0;
int gMfCount = 0;
std::vector<MFDecoder*> gMfLive;
void pollMf();
long long privateBytesNow() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(),
                              reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
        return 0;
    return static_cast<long long>(pmc.PrivateUsage);
}
void publishMf() {
    pv::memstat::setSub(pv::memstat::Cat::video, "mf_decoder", gMfAccounted, gMfCount);
}

template <class T>
struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    Com(Com&& other) noexcept : p(other.p) { other.p = nullptr; }
    Com& operator=(Com&& other) noexcept {
        if (this != std::addressof(other)) { reset(); p = other.p; other.p = nullptr; }
        return *this;
    }
    ~Com() { reset(); }
    T* operator->() const { return p; }
    T** operator&() { return &p; }
    void reset() { if (p) { p->Release(); p = nullptr; } }
    explicit operator bool() const { return p != nullptr; }
};

std::string hrText(const char* where, HRESULT hr) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%s failed (hr=0x%08lx)", where, static_cast<unsigned long>(hr));
    return buf;
}

bool memRead(void* context, std::uint64_t offset, Byte* dst, std::uint32_t len) {
    const auto* bytes = static_cast<const std::vector<Byte>*>(context);
    if (!bytes || offset > bytes->size() || len > bytes->size() - offset) return false;
    if (len) std::memcpy(dst, bytes->data() + offset, len);
    return true;
}

// Read-only IStream over Input ranges: Media Foundation wraps it into an IMFByteStream, so
// movies in the owner's PAK are read by range without copying them into memory.
class RangeIStream : public IStream {
public:
    explicit RangeIStream(const Input& in) : in_(in) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IStream) {
            *out = this;
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(InterlockedIncrement(&ref_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG r = InterlockedDecrement(&ref_);
        if (!r) delete this;
        return ULONG(r);
    }
    HRESULT STDMETHODCALLTYPE Read(void* pv, ULONG cb, ULONG* read) override {
        if (!pv && cb) return STG_E_INVALIDPOINTER;
        const std::uint64_t available = (pos_ < in_.size) ? (in_.size - pos_) : 0;
        const ULONG n = ULONG(std::min<std::uint64_t>(cb, available));
        if (n && !in_.range(pos_, static_cast<Byte*>(pv), n)) {
            if (read) *read = 0;
            return E_FAIL;
        }
        pos_ += n;
        if (read) *read = n;
        return (n == cb) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG*) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* newPos) override {
        LONGLONG base = 0;
        if (origin == STREAM_SEEK_SET) base = 0;
        else if (origin == STREAM_SEEK_CUR) base = LONGLONG(pos_);
        else if (origin == STREAM_SEEK_END) base = LONGLONG(in_.size);
        else return STG_E_INVALIDFUNCTION;
        const LONGLONG target = base + move.QuadPart;
        if (target < 0) return STG_E_INVALIDFUNCTION;
        pos_ = std::uint64_t(std::min<LONGLONG>(target, LONGLONG(in_.size)));
        if (newPos) newPos->QuadPart = pos_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Revert() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Stat(STATSTG* stat, DWORD) override {
        if (!stat) return STG_E_INVALIDPOINTER;
        *stat = STATSTG{};
        stat->type = STGTY_STREAM;
        stat->cbSize.QuadPart = in_.size;
        stat->grfMode = STGM_READ;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(IStream** out) override {
        if (out) *out = nullptr;
        return E_NOTIMPL;
    }

private:
    Input in_{};
    std::uint64_t pos_ = 0;
    LONG ref_ = 1;
};

inline int clamp8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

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

// Converts a decoded sample to RGBA (BT.709 limited for NV12, BGRX for RGB32), cropping
// macroblock padding to the movie aperture (srcW x srcH) and box-downscaling to outW x outH.
bool convertSample(IMFSample* sample, std::uint32_t codedW, std::uint32_t codedH,
                   std::uint32_t srcW, std::uint32_t srcH, std::uint32_t outW, std::uint32_t outH,
                   LONG strideAttr, const GUID& subtype, std::vector<Byte>& rgba,
                   std::string& detail) {
    Com<IMFMediaBuffer> buffer;
    HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
    if (FAILED(hr)) { detail = hrText("ConvertToContiguousBuffer", hr); return false; }
    BYTE* data = nullptr;
    DWORD maxLen = 0, curLen = 0;
    hr = buffer->Lock(&data, &maxLen, &curLen);
    if (FAILED(hr)) { detail = hrText("IMFMediaBuffer::Lock", hr); return false; }
    if (srcW > codedW) srcW = codedW;
    if (srcH > codedH) srcH = codedH;
    if (!srcW || !srcH) { buffer->Unlock(); detail = "empty source size"; return false; }
    if (!outW || !outH) { outW = srcW; outH = srcH; }
    bool ok = false;
    rgba.assign(std::size_t(outW) * outH * 4, 255);
    if (subtype == MFVideoFormat_RGB32) {
        LONG stride = strideAttr;
        LONG absStride = stride < 0 ? -stride : stride;
        const LONG rowBytes = LONG(codedW * 4);
        if (absStride < rowBytes || std::uint64_t(absStride) * codedH > curLen) {
            // Some outputs report a display-width default stride while the buffer is allocated
            // for the coded (macroblock aligned) frame. Recover the coded row size.
            const LONG fallback = rowBytes;
            if (std::uint64_t(fallback) * codedH <= curLen) {
                stride = fallback;
                absStride = fallback;
            }
        }
        if (absStride < rowBytes || std::uint64_t(absStride) * codedH > curLen) {
            detail = "RGB32 buffer too small (coded " + std::to_string(codedW) + "x" +
                     std::to_string(codedH) + ", stride " + std::to_string(stride) + ", len " +
                     std::to_string(curLen) + ")";
        } else {
            for (std::uint32_t y = 0; y < outH; ++y) {
                const std::uint32_t sy = (outH == srcH)
                    ? y
                    : std::min<std::uint32_t>(srcH - 1,
                        std::uint32_t((std::uint64_t(y) * 2 + 1) * srcH / (2 * outH)));
                const BYTE* row = data + (stride >= 0
                    ? std::int64_t(sy) * stride
                    : std::int64_t(codedH - 1 - sy) * absStride);
                Byte* dst = rgba.data() + std::size_t(y) * outW * 4;
                for (std::uint32_t x = 0; x < outW; ++x) {
                    const std::uint32_t sx = (outW == srcW)
                        ? x
                        : std::min<std::uint32_t>(srcW - 1,
                            std::uint32_t((std::uint64_t(x) * 2 + 1) * srcW / (2 * outW)));
                    dst[x * 4 + 0] = row[sx * 4 + 2]; // R (MF RGB32 is BGRX in memory)
                    dst[x * 4 + 1] = row[sx * 4 + 1]; // G
                    dst[x * 4 + 2] = row[sx * 4 + 0]; // B
                    dst[x * 4 + 3] = 255;
                }
            }
            ok = true;
        }
    } else if (subtype == MFVideoFormat_NV12) {
        LONG stride = strideAttr;
        auto fits = [&](LONG s) {
            return s >= LONG(codedW) && std::uint64_t(s) * codedH * 3 / 2 <= curLen;
        };
        if (!fits(stride)) {
            const LONG aligned = LONG((codedW + 15) / 16 * 16);
            if (fits(LONG(codedW))) stride = LONG(codedW);
            else if (fits(aligned)) stride = aligned;
        }
        const std::uint64_t needed = std::uint64_t(stride) * codedH * 3 / 2;
        if (stride < LONG(codedW) || needed > curLen) {
            detail = "NV12 buffer too small (coded " + std::to_string(codedW) + "x" +
                     std::to_string(codedH) + ", stride " + std::to_string(stride) + ", attr " +
                     std::to_string(strideAttr) + ", len " + std::to_string(curLen) + ")";
        } else {
            const BYTE* yPlane = data;
            const BYTE* uvPlane = data + std::size_t(stride) * codedH;
            auto pixel = [&](const BYTE* yRow, const BYTE* uvRow, std::uint32_t x, Byte* dst) {
                // BT.709 limited range (the clips carry no VUI colour description; the source
                // chroma-key green is encoded as BT.709 limited and decodes to pure green).
                const int yy = std::max(0, int(yRow[x]) - 16);
                const int u = int(uvRow[(x / 2) * 2]) - 128;
                const int v = int(uvRow[(x / 2) * 2 + 1]) - 128;
                const int yv = (298 * yy + 128) >> 8;
                const int r = yv + ((459 * v + 128) >> 8);
                const int g = yv - ((55 * u + 128) >> 8) - ((136 * v + 128) >> 8);
                const int b = yv + ((541 * u + 128) >> 8);
                dst[0] = Byte(clamp8(r));
                dst[1] = Byte(clamp8(g));
                dst[2] = Byte(clamp8(b));
                dst[3] = 255;
            };
            if (outW == srcW && outH == srcH) {
                for (std::uint32_t y = 0; y < outH; ++y) {
                    Byte* dst = rgba.data() + std::size_t(y) * outW * 4;
                    const BYTE* yRow = yPlane + std::size_t(y) * stride;
                    const BYTE* uvRow = uvPlane + std::size_t(y / 2) * stride;
                    for (std::uint32_t x = 0; x < outW; ++x) pixel(yRow, uvRow, x, dst + x * 4);
                }
            } else {
                for (std::uint32_t y = 0; y < outH; ++y) {
                    const std::uint32_t sy0 = std::uint32_t(std::uint64_t(y) * srcH / outH);
                    const std::uint32_t sy1 = std::min<std::uint32_t>(srcH, std::max<std::uint32_t>(
                        sy0 + 1, std::uint32_t((std::uint64_t(y) + 1) * srcH / outH)));
                    const std::uint32_t cy = std::min<std::uint32_t>(srcH - 1, (sy0 + sy1) / 2);
                    const BYTE* uvRow = uvPlane + std::size_t(cy / 2) * stride;
                    Byte* dst = rgba.data() + std::size_t(y) * outW * 4;
                    for (std::uint32_t x = 0; x < outW; ++x) {
                        const std::uint32_t sx0 = std::uint32_t(std::uint64_t(x) * srcW / outW);
                        const std::uint32_t sx1 = std::min<std::uint32_t>(srcW, std::max<std::uint32_t>(
                            sx0 + 1, std::uint32_t((std::uint64_t(x) + 1) * srcW / outW)));
                        std::uint32_t sum = 0, count = 0;
                        for (std::uint32_t sy = sy0; sy < sy1; ++sy) {
                            const BYTE* yRow = yPlane + std::size_t(sy) * stride;
                            for (std::uint32_t sx = sx0; sx < sx1; ++sx) { sum += yRow[sx]; ++count; }
                        }
                        const Byte yValue = Byte(count ? (sum + count / 2) / count : 0);
                        const std::uint32_t cx = std::min<std::uint32_t>(srcW - 1, (sx0 + sx1) / 2);
                        // Feed the averaged luma and the chroma at the box centre through BT.709.
                        Byte* d = dst + x * 4;
                        const int yy = std::max(0, int(yValue) - 16);
                        const int u = int(uvRow[(cx / 2) * 2]) - 128;
                        const int v = int(uvRow[(cx / 2) * 2 + 1]) - 128;
                        const int yv = (298 * yy + 128) >> 8;
                        d[0] = Byte(clamp8(yv + ((459 * v + 128) >> 8)));
                        d[1] = Byte(clamp8(yv - ((55 * u + 128) >> 8) - ((136 * v + 128) >> 8)));
                        d[2] = Byte(clamp8(yv + ((541 * u + 128) >> 8)));
                        d[3] = 255;
                    }
                }
            }
            ok = true;
        }
    } else {
        detail = "unsupported MF subtype";
    }
    buffer->Unlock();
    return ok;
}

class MFDecoder final : public Decoder {
public:
    ~MFDecoder() override { close(); }

    bool open(const Input& source, std::uint32_t maxWidth, std::uint32_t maxHeight) override {
        owned.clear();
        return openSource(source, maxWidth, maxHeight);
    }
    bool open(const std::vector<Byte>& bytes, std::uint32_t maxWidth, std::uint32_t maxHeight) override {
        owned = bytes;
        pv::memstat::trackVector(owned.data(), pv::memstat::Cat::video, owned.capacity(), 1, "input");
        Input source;
        source.context = &owned;
        source.read = &memRead;
        source.size = owned.size();
        return openSource(source, maxWidth, maxHeight);
    }

    // External decoder memory of Media Foundation (its DLL heap, not our operator new):
    // process private usage minus our own heap high-water mark since the decoder opened.
    void syncExternal() {
        if (gMfCount <= 0) return;
        pv::watchdog::Scope syncScope("video/mf-sync");
        const long long ext = privateBytesNow() - pv::memstat::snapshot().heapPeak - gMfBaseExternal;
        if (ext > gMfAccounted) {
            gMfAccounted = ext;
            publishMf();
        }
    }

    bool frame(double seconds) override {
        syncExternal();
        if (!opened || !reader) {
            if (lastError.empty()) lastError = "decoder is not open";
            return false;
        }
        const double t = std::max(0.0, seconds);
        const double eps = 1.0 / 240.0 + 1e-4;
        const double seekJump = 1.0; // far forward jumps skip decoding intermediate frames
        bool needSeek = false;
        if (!haveFrame) {
            if (t > 0.2) needSeek = true; // first request: seek near the keyframe before t
        } else if (t < framePts - eps) {
            needSeek = true;              // rewind or loop wrap
        } else if (!eof && t > framePts + seekJump) {
            needSeek = true;
        }
        if (needSeek) {
            pv::watchdog::Scope seekScope("video/mf-seek");
            if (!seek(t)) return false;
        }
        if (eof && haveFrame) return true;

        // Read forward to the last sample <= t, but convert only that sample to RGBA. Intermediate
        // samples after a seek are decoded by Media Foundation but not colour-converted.
        Com<IMFSample> chosen;
        double chosenPts = 0.0;
        bool hasChosen = false;
        {
        pv::watchdog::Scope readScope("video/mf-read");
        for (int guard = 0; guard < 200000; ++guard) {
            if (!pending) {
                Com<IMFSample> sample;
                double pts = 0.0;
                bool end = false;
                if (!readNext(sample, pts, end)) return false;
                if (end) { eof = true; break; }
                pending = std::move(sample);
                pendingPts = pts;
            }
            if (pendingPts > t + eps) {
                if (!haveFrame && !hasChosen) {
                    // Request before the first sample: show the first frame.
                    chosen = std::move(pending);
                    chosenPts = pendingPts;
                    hasChosen = true;
                    pending.reset();
                }
                break;
            }
            chosen = std::move(pending);
            chosenPts = pendingPts;
            hasChosen = true;
            pending.reset();
        }
        }
        syncExternal();
        if (hasChosen) {
            std::vector<Byte> candidate;
            std::string why;
            {
                pv::watchdog::Scope convertScope("video/mf-convert");
                if (!convertSample(chosen.p, codedW, codedH, srcW, srcH, outW, outH, stride, actualSubtype,
                                   candidate, why)) {
                    lastError = why;
                    return false;
                }
            }
            rgba_.swap(candidate);
            pv::memstat::trackVector(rgba_.data(), pv::memstat::Cat::video, rgba_.capacity(), 1, "frame");
            framePts = chosenPts;
            haveFrame = true;
        }
        if (!haveFrame) {
            if (lastError.empty()) lastError = "no decoded frame";
            return false;
        }
        syncExternal();
        return true;
    }

    bool isOpen() const override { return opened; }
    const std::vector<Byte>& rgba() const override { return rgba_; }
    std::uint32_t width() const override { return outW; }
    std::uint32_t height() const override { return outH; }
    std::uint32_t videoWidth() const override { return displayW; }
    std::uint32_t videoHeight() const override { return displayH; }
    double duration() const override { return movie.duration(); }
    double frameTime() const override { return framePts; }
    const std::string& error() const override { return lastError; }

    void close() {
        syncExternal();
        if (mfCounted_) {
            --gMfCount;
            gMfLive.erase(std::remove(gMfLive.begin(), gMfLive.end(), this), gMfLive.end());
            if (gMfCount <= 0) { gMfCount = 0; gMfAccounted = 0; }
            mfCounted_ = false;
        }
        publishMf();
        reader.reset();
        byteStream.reset();
        istream.reset();
        pending.reset();
        rgba_.clear();
        owned.clear();
        movie = Mp4{};
        in = Input{};
        opened = false;
        haveFrame = false;
        eof = false;
        framePts = pendingPts = 0.0;
        codedW = codedH = srcW = srcH = outW = outH = displayW = displayH = 0;
        stride = 0;
        actualSubtype = GUID_NULL;
        if (mfStarted) { MFShutdown(); mfStarted = false; }
        if (coInitialized) { CoUninitialize(); coInitialized = false; }
    }

private:
    bool openSource(const Input& source, std::uint32_t maxWidth, std::uint32_t maxHeight) {
        close();
        lastError.clear();
        if (gMfCount == 0) {
            gMfBaseExternal = privateBytesNow() - pv::memstat::snapshot().heapPeak;
            gMfAccounted = 0;
        }
        if (!source.read || !source.size) { lastError = "empty input"; return false; }
        in = source;
        if (!movie.open(in)) { lastError = movie.error(); return false; }
        if (!movie.hasVideo()) { lastError = "no video track"; return false; }
        const VideoTrack& vt = movie.video();
        displayW = vt.width ? vt.width : vt.spsWidth;
        displayH = vt.height ? vt.height : vt.spsHeight;
        if (!displayW || !displayH) { lastError = "video has no dimensions"; return false; }
        fitSize(displayW, displayH, maxWidth, maxHeight, outW, outH);

        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        coInitialized = SUCCEEDED(co);
        const HRESULT startup = MFStartup(MF_VERSION);
        if (FAILED(startup)) {
            lastError = hrText("MFStartup", startup);
            close();
            return false;
        }
        mfStarted = true;
        const bool preferRgb = std::getenv("PV_VIDEO_RGB32") != nullptr;
        std::string nvError, rgbError;
        bool ok = false;
        if (preferRgb) ok = tryOpen(MFVideoFormat_RGB32, rgbError);
        if (!ok) ok = tryOpen(MFVideoFormat_NV12, nvError);
        if (!ok && !preferRgb) ok = tryOpen(MFVideoFormat_RGB32, rgbError);
        if (!ok) {
            lastError = "NV12: " + nvError + "; RGB32: " + rgbError;
            close();
            return false;
        }
        opened = true;
        haveFrame = false;
        eof = false;
        framePts = pendingPts = 0.0;
        if (!mfCounted_) {
            mfCounted_ = true;
            ++gMfCount;
            gMfLive.push_back(this);
            pv::memstat::setExternalPoll(&pollMf);
        }
        syncExternal();
        publishMf();
        return true;
    }

    bool tryOpen(const GUID& wanted, std::string& detail) {
        Com<IStream> stream;
        stream.p = new RangeIStream(in);
        Com<IMFByteStream> bs;
        HRESULT hr = MFCreateMFByteStreamOnStream(stream.p, &bs);
        if (FAILED(hr)) { detail = hrText("MFCreateMFByteStreamOnStream", hr); return false; }
        Com<IMFAttributes> attrs;
        hr = MFCreateAttributes(&attrs, 1);
        if (FAILED(hr)) { detail = hrText("MFCreateAttributes", hr); return false; }
        hr = attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        if (FAILED(hr)) { detail = hrText("SetUINT32(video processing)", hr); return false; }
        // Prefer a hardware decoder when one is available; Source Reader falls back to software.
        attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        Com<IMFSourceReader> newReader;
        hr = MFCreateSourceReaderFromByteStream(bs.p, attrs.p, &newReader);
        if (FAILED(hr)) { detail = hrText("MFCreateSourceReaderFromByteStream", hr); return false; }
        hr = newReader->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (FAILED(hr)) { detail = hrText("SetStreamSelection(all)", hr); return false; }
        hr = newReader->SetStreamSelection(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);
        if (FAILED(hr)) { detail = hrText("SetStreamSelection(video)", hr); return false; }
        Com<IMFMediaType> wantType;
        hr = MFCreateMediaType(&wantType);
        if (FAILED(hr)) { detail = hrText("MFCreateMediaType", hr); return false; }
        wantType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        wantType->SetGUID(MF_MT_SUBTYPE, wanted);
        hr = newReader->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, wantType.p);
        if (FAILED(hr)) { detail = hrText("SetCurrentMediaType", hr); return false; }
        if (!refreshType(newReader.p, detail)) return false;

        // Commit only after the reader is fully configured.
        reader = std::move(newReader);
        byteStream = std::move(bs);
        istream = std::move(stream);
        actualSubtype = wanted;
        return true;
    }

    bool refreshType(IMFSourceReader* source, std::string& detail) {
        Com<IMFMediaType> current;
        HRESULT hr = source->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &current);
        if (FAILED(hr)) { detail = hrText("GetCurrentMediaType", hr); return false; }
        UINT32 w = 0, h = 0;
        hr = MFGetAttributeSize(current.p, MF_MT_FRAME_SIZE, &w, &h);
        if (FAILED(hr) || !w || !h) { detail = "no frame size on MF media type"; return false; }
        UINT32 strideU = 0;
        current->GetUINT32(MF_MT_DEFAULT_STRIDE, &strideU);
        GUID actual = GUID_NULL;
        current->GetGUID(MF_MT_SUBTYPE, &actual);
        codedW = w;
        codedH = h;
        srcW = std::min(displayW, codedW);
        srcH = std::min(displayH, codedH);
        stride = static_cast<LONG>(strideU);
        if (actual != GUID_NULL) actualSubtype = actual;
        return true;
    }

    bool readNext(Com<IMFSample>& out, double& pts, bool& end) {
        end = false;
        for (int guard = 0; guard < 1000; ++guard) {
            DWORD flags = 0, actualIndex = 0;
            LONGLONG timestamp = 0;
            Com<IMFSample> sample;
            HRESULT hr = reader->ReadSample(DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &actualIndex,
                                            &flags, &timestamp, &sample.p);
            if (FAILED(hr)) { lastError = hrText("ReadSample", hr); return false; }
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                std::string why;
                refreshType(reader.p, why);
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { end = true; return true; }
            if (!sample) continue;
            out = std::move(sample);
            pts = double(timestamp) / 10000000.0;
            if (pts < 0.0) pts = 0.0;
            return true;
        }
        lastError = "ReadSample returned no samples";
        return false;
    }

    bool seek(double seconds) {
        double pos = std::max(0.0, seconds);
        if (!movie.samples().empty()) pos = std::min(pos, movie.samples().back().time);
        PROPVARIANT var;
        PropVariantInit(&var);
        var.vt = VT_I8;
        var.hVal.QuadPart = static_cast<LONGLONG>(std::llround(pos * 10000000.0));
        const HRESULT hr = reader->SetCurrentPosition(GUID_NULL, var);
        PropVariantClear(&var);
        if (FAILED(hr)) { lastError = hrText("SetCurrentPosition", hr); return false; }
        pending.reset();
        eof = false;
        haveFrame = false;
        framePts = pendingPts = 0.0;
        return true;
    }

    Input in{};
    std::vector<Byte> owned;
    Mp4 movie;
    Com<IStream> istream;
    Com<IMFByteStream> byteStream;
    Com<IMFSourceReader> reader;
    Com<IMFSample> pending;
    bool opened = false;
    bool coInitialized = false;
    bool mfStarted = false;
    bool haveFrame = false;
    bool mfCounted_ = false;
    bool eof = false;
    std::uint32_t codedW = 0, codedH = 0;
    std::uint32_t srcW = 0, srcH = 0;
    std::uint32_t outW = 0, outH = 0;
    std::uint32_t displayW = 0, displayH = 0;
    LONG stride = 0;
    GUID actualSubtype = GUID_NULL;
    std::vector<Byte> rgba_;
    double framePts = 0.0;
    double pendingPts = 0.0;
    std::string lastError;
};

void pollMf() {
    for (MFDecoder* d : gMfLive) if (d) d->syncExternal();
}

} // namespace

std::unique_ptr<Decoder> createDecoder() { return std::make_unique<MFDecoder>(); }

} // namespace pv::video

#else

namespace pv::video {
std::unique_ptr<Decoder> createDecoder() { return nullptr; }
} // namespace pv::video

#endif

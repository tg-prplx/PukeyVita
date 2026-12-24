// Windows audio backend (R038): Media Foundation AAC-LC ADTS decoder and waveOut output thread.
// No Media Foundation headers are visible outside this file.
#include "core/audio.hpp"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>
#include <objbase.h>
#include <propvarutil.h>
#include <propkey.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>

namespace pv::audio {
namespace {

template <class T>
struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() { reset(); }
    T* operator->() const { return p; }
    T** operator&() { return &p; }
    void reset() { if (p) { p->Release(); p = nullptr; } }
    explicit operator bool() const { return p != nullptr; }
};

void mfStartOnce() {
    static std::once_flag once;
    std::call_once(once, [] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);   // RPC_E_CHANGED_MODE is fine
        MFStartup(MF_VERSION, MFSTARTUP_LITE);
    });
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(std::size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), w.data(), n);
    return w;
}

bool makePcmType(int channels, int rate, IMFMediaType** out) {
    IMFMediaType* t = nullptr;
    if (FAILED(MFCreateMediaType(&t))) return false;
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    t->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    t->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, UINT32(channels));
    t->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, UINT32(rate));
    t->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    t->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, UINT32(channels * 2));
    t->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, UINT32(channels * 2 * rate));
    t->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, 1);
    *out = t;
    return true;
}

bool resampleLinear(const std::vector<std::int16_t>& in, int channels, int srcRate, int dstRate,
                    std::vector<std::int16_t>& out) {
    if (srcRate == dstRate) { out = in; return true; }
    if (srcRate <= 0 || channels <= 0) return false;
    const std::size_t inFrames = in.size() / std::size_t(channels);
    const std::size_t outFrames =
        std::size_t(std::llround(double(inFrames) * double(dstRate) / double(srcRate)));
    out.assign(outFrames * std::size_t(channels), 0);
    for (std::size_t i = 0; i < outFrames; ++i) {
        const double pos = double(i) * double(srcRate) / double(dstRate);
        const std::size_t i0 = std::min(inFrames ? inFrames - 1 : 0, std::size_t(pos));
        const std::size_t i1 = std::min(inFrames ? inFrames - 1 : 0, i0 + 1);
        const double frac = pos - double(i0);
        for (int c = 0; c < channels; ++c) {
            const double a = inFrames ? double(in[i0 * std::size_t(channels) + std::size_t(c)]) : 0.0;
            const double b = inFrames ? double(in[i1 * std::size_t(channels) + std::size_t(c)]) : 0.0;
            out[i * std::size_t(channels) + std::size_t(c)] = std::int16_t(std::llround(a + (b - a) * frac));
        }
    }
    return true;
}

std::size_t adtsFrameLength(const std::uint8_t* p, std::size_t left) {
    if (left < 7) return 0;
    if (p[0] != 0xFF || (p[1] & 0xF0) != 0xF0) return 0;
    const bool protectionAbsent = (p[1] & 1) != 0;
    const std::size_t header = protectionAbsent ? 7 : 9;
    const std::size_t len = ((std::size_t(p[3]) & 3) << 11) | (std::size_t(p[4]) << 3) |
                            (std::size_t(p[5]) >> 5);
    if (len < header || len > left) return 0;
    return len;
}

bool finishDecoded(Decoded& out, int delay, std::uint64_t expectedSamples) {
    const std::size_t ch = std::size_t(out.channels);
    if (!ch) return false;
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

}  // namespace

bool decodeAacFile(const std::string& file, int delay, std::uint64_t expectedSamples, Decoded& out) {
    mfStartOnce();
    const std::wstring url = widen(file);
    if (url.empty()) return false;
    Com<IMFSourceReader> reader;
    HRESULT hr = MFCreateSourceReaderFromURL(url.c_str(), nullptr, &reader);
    if (FAILED(hr) || !reader) return false;
    // Find the native audio type (channels, rate), then request PCM 16-bit at 48 kHz.
    Com<IMFMediaType> native;
    int channels = 0, rate = 0;
    const DWORD firstAudio = DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
    if (SUCCEEDED(reader->GetNativeMediaType(firstAudio, 0, &native)) && native) {
        UINT32 ch = 0, sr = 0;
        native->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
        native->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
        channels = int(ch);
        rate = int(sr);
    }
    if (channels <= 0 || channels > 2) channels = 2;
    if (rate <= 0) rate = 48000;
    Com<IMFMediaType> pcmType;
    makePcmType(channels, 48000, &pcmType);
    hr = reader->SetCurrentMediaType(firstAudio, nullptr, pcmType.p);
    if (FAILED(hr)) {
        // Device decoder may only accept its native rate; ask for that and resample.
        makePcmType(channels, rate, &pcmType);
        hr = reader->SetCurrentMediaType(firstAudio, nullptr, pcmType.p);
        if (FAILED(hr)) return false;
    }
    Com<IMFMediaType> actual;
    if (SUCCEEDED(reader->GetCurrentMediaType(firstAudio, &actual)) && actual) {
        UINT32 ch = 0, sr = 0;
        actual->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
        actual->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
        if (ch >= 1 && ch <= 2) channels = int(ch);
        if (sr > 0) rate = int(sr);
    }
    std::vector<std::uint8_t> bytes;
    while (true) {
        DWORD flags = 0;
        LONGLONG timestamp = 0;
        Com<IMFSample> sample;
        hr = reader->ReadSample(firstAudio, 0, nullptr, &flags, &timestamp, &sample);
        if (FAILED(hr)) return false;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (flags & MF_SOURCE_READERF_STREAMTICK) continue;
        if (!sample) continue;
        Com<IMFMediaBuffer> buffer;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || !buffer) return false;
        BYTE* data = nullptr;
        DWORD len = 0;
        if (FAILED(buffer->Lock(&data, nullptr, &len))) return false;
        if (data && len > 0) bytes.insert(bytes.end(), data, data + len);
        buffer->Unlock();
    }
    const std::size_t n = bytes.size() / 2;
    std::vector<std::int16_t> pcm(n);
    if (n) std::memcpy(pcm.data(), bytes.data(), n * 2);
    std::vector<std::int16_t> resampled;
    if (rate != kRate) {
        if (!resampleLinear(pcm, channels, rate, kRate, resampled)) return false;
        pcm.swap(resampled);
    }
    out.channels = channels;
    out.rate = kRate;
    out.pcm.swap(pcm);
    return finishDecoded(out, delay, expectedSamples);
}

bool decodeAacAdts(const std::uint8_t* data, std::size_t size, int channels, int sampleRate,
                   const std::vector<std::uint8_t>& asc, int delay,
                   std::uint64_t expectedSamples, Decoded& out) {
    if (!data || size < 7) return false;
    mfStartOnce();
    if (channels <= 0 || channels > 2) channels = 2;
    if (sampleRate <= 0) sampleRate = kRate;
    Com<IMFTransform> mft;
    HRESULT hr = CoCreateInstance(CLSID_MSAACDecMFT, nullptr, CLSCTX_INPROC_SERVER,
                                  __uuidof(IMFTransform), reinterpret_cast<void**>(&mft.p));
    if (FAILED(hr) || !mft) return false;
    {
        // The decoder MFT only accepts its template type (raw AAC units, 12-byte info blob).
        Com<IMFMediaType> in;
        if (FAILED(mft->GetInputAvailableType(0, 0, &in)) || !in) return false;
        in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, UINT32(channels));
        in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, UINT32(sampleRate));
        in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        in->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);   // raw AAC access units
        // MF_MT_USER_DATA: HEAACWAVEINFO without WAVEFORMATEX (12 bytes) + AudioSpecificConfig.
        std::vector<std::uint8_t> blob(12 + asc.size(), 0);
        blob[0] = 0;                                // wPayloadType: raw
        blob[1] = 0;
        blob[2] = 0x29;                             // wAudioProfileLevelIndication: AAC profile
        blob[3] = 0;
        if (!asc.empty()) std::memcpy(blob.data() + 12, asc.data(), asc.size());
        in->SetBlob(MF_MT_USER_DATA, blob.data(), UINT32(blob.size()));
        hr = mft->SetInputType(0, in.p, 0);
        if (FAILED(hr)) {
            in.reset();
            hr = mft->GetInputAvailableType(0, 0, &in);
            if (SUCCEEDED(hr) && in) {
                in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, UINT32(channels));
                in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, UINT32(sampleRate));
                hr = mft->SetInputType(0, in.p, 0);
            }
        }
        if (FAILED(hr)) return false;
    }
    auto makePcm = [&](IMFMediaType* t) {
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        t->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        t->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, UINT32(channels));
        t->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, UINT32(kRate));
        t->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        t->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, UINT32(channels * 2));
        t->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, UINT32(channels * 2 * kRate));
    };
    hr = E_FAIL;
    {
        Com<IMFMediaType> want;
        if (SUCCEEDED(MFCreateMediaType(&want)) && want) {
            makePcm(want.p);
            hr = mft->SetOutputType(0, want.p, 0);
        }
    }
    if (FAILED(hr)) {
        for (DWORD i = 0;; ++i) {
            Com<IMFMediaType> avail;
            if (FAILED(mft->GetOutputAvailableType(0, i, &avail)) || !avail) break;
            GUID sub{};
            avail->GetGUID(MF_MT_SUBTYPE, &sub);
            if (sub == MFAudioFormat_PCM) {
                hr = mft->SetOutputType(0, avail.p, 0);
                if (SUCCEEDED(hr)) break;
            }
        }
    }
    if (FAILED(hr)) return false;
    int outChannels = channels, outRate = kRate, outBits = 16;
    {
        Com<IMFMediaType> cur;
        if (SUCCEEDED(mft->GetOutputCurrentType(0, &cur)) && cur) {
            UINT32 v = 0;
            if (SUCCEEDED(cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &v)) && v >= 1 && v <= 2)
                outChannels = int(v);
            if (SUCCEEDED(cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &v)) && v > 0)
                outRate = int(v);
            if (SUCCEEDED(cur->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &v)) && v)
                outBits = int(v);
        }
    }
    if (outBits != 16) return false;
    MFT_OUTPUT_STREAM_INFO streamInfo{};
    if (FAILED(mft->GetOutputStreamInfo(0, &streamInfo))) return false;
    const bool providesSamples = (streamInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
    const DWORD outCapacity = std::max<DWORD>(streamInfo.cbSize, 65536);
    if (FAILED(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0))) return false;
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    std::vector<std::int16_t> pcm;
    auto drain = [&]() -> bool {
        while (true) {
            Com<IMFSample> supplied;
            MFT_OUTPUT_DATA_BUFFER outBuf{};
            if (!providesSamples) {
                Com<IMFMediaBuffer> ob;
                if (FAILED(MFCreateMemoryBuffer(outCapacity, &ob)) || !ob) return false;
                if (FAILED(MFCreateSample(&supplied)) || !supplied) return false;
                supplied->AddBuffer(ob.p);
                outBuf.pSample = supplied.p;
            }
            DWORD status = 0;
            HRESULT r = mft->ProcessOutput(0, 1, &outBuf, &status);
            if (r == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
            if (r == MF_E_TRANSFORM_STREAM_CHANGE) {
                Com<IMFMediaType> want;
                if (FAILED(MFCreateMediaType(&want)) || !want) return false;
                makePcm(want.p);
                if (FAILED(mft->SetOutputType(0, want.p, 0))) return false;
                if (outBuf.pEvents) outBuf.pEvents->Release();
                continue;
            }
            Com<IMFSample> os;
            if (providesSamples) {
                os.p = outBuf.pSample;
            } else {
                os.p = supplied.p;
                supplied.p = nullptr;   // keep our reference until the buffer is read
            }
            if (outBuf.pEvents) outBuf.pEvents->Release();
            if (FAILED(r)) return false;
            if (!os) continue;
            Com<IMFMediaBuffer> buf;
            if (FAILED(os->ConvertToContiguousBuffer(&buf)) || !buf) return false;
            BYTE* p = nullptr;
            DWORD len = 0;
            if (FAILED(buf->Lock(&p, nullptr, &len))) return false;
            if (p && len >= 2) {
                const std::size_t n = std::size_t(len / 2);
                const std::size_t base = pcm.size();
                pcm.resize(base + n);
                std::memcpy(pcm.data() + base, p, n * 2);
            }
            buf->Unlock();
        }
    };
    std::size_t pos = 0;
    LONGLONG stamp = 0;
    while (pos + 7 <= size) {
        const std::size_t len = adtsFrameLength(data + pos, size - pos);
        if (!len) return false;
        const std::size_t header = (data[pos + 1] & 1) ? 7 : 9;
        const std::size_t payload = len - header;
        Com<IMFMediaBuffer> mb;
        if (FAILED(MFCreateMemoryBuffer(UINT32(payload), &mb)) || !mb) return false;
        BYTE* dst = nullptr;
        if (FAILED(mb->Lock(&dst, nullptr, nullptr))) return false;
        if (payload) std::memcpy(dst, data + pos + header, payload);
        mb->Unlock();
        mb->SetCurrentLength(UINT32(payload));
        Com<IMFSample> sample;
        if (FAILED(MFCreateSample(&sample)) || !sample) return false;
        sample->AddBuffer(mb.p);
        sample->SetSampleTime(stamp);
        sample->SetSampleDuration(1024);
        HRESULT r = mft->ProcessInput(0, sample.p, 0);
        if (r == MF_E_NOTACCEPTING) {
            if (!drain()) return false;
            r = mft->ProcessInput(0, sample.p, 0);
        }
        if (FAILED(r)) return false;
        if (!drain()) return false;
        pos += len;
        stamp += 1024;
    }
    if (pos != size) return false;
    mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    if (!drain()) return false;
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    std::vector<std::int16_t> resampled;
    if (outRate != kRate) {
        if (!resampleLinear(pcm, outChannels, outRate, kRate, resampled)) return false;
        pcm.swap(resampled);
    }
    out = Decoded{};
    out.channels = outChannels;
    out.rate = kRate;
    out.pcm.swap(pcm);
    return finishDecoded(out, delay, expectedSamples);
}

// ---- waveOut output thread ----
namespace {
constexpr int kOutFrames = 1920;      // 40 ms at 48 kHz
constexpr int kOutBuffers = 4;

struct WaveOut {
    HWAVEOUT h = nullptr;
    HANDLE evt = nullptr;
    WAVEHDR hdr[kOutBuffers]{};
    std::int16_t buf[kOutBuffers][kOutFrames * 2]{};
    float mix[kOutFrames * 2]{};
    std::atomic<bool> started{false};
    bool ok = false;

    void fill(int i) {
        if (audioOff()) {
            std::memset(buf[i], 0, sizeof(buf[i]));
            return;
        }
        mixer().mix(mix, kOutFrames);
        for (int f = 0; f < kOutFrames * 2; ++f) {
            float v = mix[f] * 32767.0f;
            if (v > 32767.0f) v = 32767.0f;
            if (v < -32768.0f) v = -32768.0f;
            buf[i][f] = std::int16_t(std::lrint(v));
        }
    }
};

WaveOut& output() {
    static WaveOut o;
    return o;
}

void outputThread(WaveOut* o) {
    for (int i = 0; i < kOutBuffers; ++i) {
        o->fill(i);
        std::memset(&o->hdr[i], 0, sizeof(WAVEHDR));
        o->hdr[i].lpData = reinterpret_cast<LPSTR>(o->buf[i]);
        o->hdr[i].dwBufferLength = DWORD(sizeof(o->buf[i]));
        waveOutPrepareHeader(o->h, &o->hdr[i], sizeof(WAVEHDR));
        waveOutWrite(o->h, &o->hdr[i], sizeof(WAVEHDR));
    }
    while (o->ok) {
        WaitForSingleObject(o->evt, 200);
        for (int i = 0; i < kOutBuffers; ++i) {
            if (o->hdr[i].dwFlags & WHDR_DONE) {
                waveOutUnprepareHeader(o->h, &o->hdr[i], sizeof(WAVEHDR));
                o->fill(i);
                std::memset(&o->hdr[i], 0, sizeof(WAVEHDR));
                o->hdr[i].lpData = reinterpret_cast<LPSTR>(o->buf[i]);
                o->hdr[i].dwBufferLength = DWORD(sizeof(o->buf[i]));
                waveOutPrepareHeader(o->h, &o->hdr[i], sizeof(WAVEHDR));
                waveOutWrite(o->h, &o->hdr[i], sizeof(WAVEHDR));
            }
        }
    }
}
}  // namespace

void startOutput() {
    if (audioOff()) return;
    WaveOut& o = output();
    if (o.started.exchange(true)) return;
    o.evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    WAVEFORMATEX fmt{};
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 2;
    fmt.nSamplesPerSec = kRate;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 4;
    fmt.nAvgBytesPerSec = kRate * 4;
    fmt.cbSize = 0;
    MMRESULT r = waveOutOpen(&o.h, WAVE_MAPPER, &fmt, reinterpret_cast<DWORD_PTR>(o.evt), 0, CALLBACK_EVENT);
    if (r != MMSYSERR_NOERROR) {
        o.ok = false;
        if (o.evt) { CloseHandle(o.evt); o.evt = nullptr; }
        return;
    }
    o.ok = true;
    std::thread([&o] { outputThread(&o); }).detach();
}

}  // namespace pv::audio
#else
namespace pv::audio {
bool decodeAacFile(const std::string&, int, std::uint64_t, Decoded&) { return false; }
void startOutput() {}
}  // namespace pv::audio
#endif

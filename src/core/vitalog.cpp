#ifdef __vita__
#include "core/vitalog.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace pv::vlog {
namespace {
constexpr int kLines = 96;
constexpr int kText = 1000;        // slow.log lines carry a whole stage list
struct Entry {
    const char* file;
    char text[kText];
};
Entry gQueue[kLines];
int gHead = 0, gCount = 0, gLost = 0;
SpinLock gLock;                    // guards the queue
SpinLock gIo;                      // one writer at a time
std::atomic<bool> gStarted{false};
constexpr int kFiles = 12;
char gOpened[kFiles][24];          // names of the files already truncated in this session
int gOpenedCount = 0;
char gBatch[16 * 1024];

bool firstUse(const char* file) {
    for (int i = 0; i < gOpenedCount; ++i)
        if (!std::strcmp(gOpened[i], file)) return false;
    if (gOpenedCount < kFiles) {
        std::strncpy(gOpened[gOpenedCount], file, sizeof(gOpened[0]) - 1);
        ++gOpenedCount;
    }
    return true;
}

// Takes consecutive lines of one file; returns that file or null when the queue is empty.
const char* take(std::size_t& bytes) {
    SpinGuard lk(gLock);
    bytes = 0;
    if (!gCount) return nullptr;
    const char* file = gQueue[gHead].file;
    if (gLost) {
        bytes += std::size_t(std::snprintf(gBatch, 64, "(%d lines lost)\n", gLost));
        gLost = 0;
    }
    while (gCount && !std::strcmp(gQueue[gHead].file, file)) {
        const std::size_t n = std::strlen(gQueue[gHead].text);
        if (bytes + n + 1 > sizeof(gBatch)) break;
        std::memcpy(gBatch + bytes, gQueue[gHead].text, n);
        bytes += n;
        gBatch[bytes++] = '\n';
        gHead = (gHead + 1) % kLines;
        --gCount;
    }
    return file;
}

int writer(SceSize, void*) {
    for (;;) {
        flush();
        sceKernelDelayThread(400000);
    }
    return 0;
}
}  // namespace

void flush() {
    SpinGuard io(gIo);
    std::size_t bytes = 0;
    while (const char* file = take(bytes)) {
        char path[96];
        std::snprintf(path, sizeof(path), "ux0:data/PukeyVita/%s", file);
        if (std::FILE* f = std::fopen(path, firstUse(file) ? "wb" : "ab")) {
            std::fwrite(gBatch, 1, bytes, f);
            std::fclose(f);
        }
    }
}

void post(const char* file, const std::string& line) {
    {
        SpinGuard lk(gLock);
        if (gCount == kLines) {
            gHead = (gHead + 1) % kLines;
            --gCount;
            ++gLost;
        }
        Entry& e = gQueue[(gHead + gCount) % kLines];
        e.file = file;
        const std::size_t n = std::min<std::size_t>(line.size(), kText - 1);
        std::memcpy(e.text, line.data(), n);
        e.text[n] = '\0';
        ++gCount;
    }
    if (!gStarted.exchange(true)) {
        // Below the main thread (0xA0): writing never competes with a frame.
        const SceUID th = sceKernelCreateThread("pv_log", writer, 0xB0, 0x4000, 0, 0, nullptr);
        if (th >= 0) sceKernelStartThread(th, 0, nullptr);
    }
}
}  // namespace pv::vlog
#endif

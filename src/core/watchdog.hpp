#pragma once
// Watchdog for freezes/hangs and slow frames (task M). Header-only so the core build
// needs no new translation unit or CMake entry; platform mains only start it with
// their log paths. Stages/counters are recorded by core code unconditionally.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>
#ifdef __vita__
#include <malloc.h>
#include <psp2/kernel/sysmem.h>
#include "core/vitalog.hpp"
#endif

namespace pv::watchdog {
namespace detail {

#ifdef __vita__
using Lock = SpinLock;
#else
using Lock = std::mutex;
#endif

constexpr int kMaxStages = 64;
constexpr std::uint64_t kHangNs = 3000000000ull;
constexpr double kSlowMs = 100.0;
constexpr int kMaxSlowLines = 60;          // per map: a slow boot must not hide the round (R078)
constexpr long long kSummaryNs = 10000000000ll;   // period of the stage summary (perf.log)

struct StageEntry {
    const char* name = nullptr;
    long long ns = 0;
};

struct FrameState {
    bool open = false;
    bool updateDone = false;
    const char* kind = "";
    unsigned long long seq = 0;
    long long startNs = 0;
    int stageCount = 0;
    StageEntry stages[kMaxStages]{};
};

struct Timing {
    FrameState frame;
};

inline Timing& timing() {
    thread_local Timing t;
    return t;
}

inline long long nowNs() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

inline void timestamp(char* out, std::size_t size) {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    std::strftime(out, size, "%Y-%m-%d %H:%M:%S", &tm);
}

struct Context {
    std::atomic<unsigned> seq{0};
    char package[160]{};
    char widget[160]{};
    char vmOwner[120]{};
    char vmFunction[160]{};
};

struct ProfileStage {
    const char* name = nullptr;
    unsigned long long count = 0;
    long long totalNs = 0, maxNs = 0;
};

struct Profile {
    bool enabled = false;
    unsigned long long frames = 0, drawn = 0;
    long long frameTotalNs = 0, frameMaxNs = 0;
    int count = 0;
    ProfileStage stages[48]{};
};

struct State {
    std::atomic<bool> running{false};
    std::atomic<bool> stop{false};
    std::thread thread;
    Lock ioMutex;
    std::string hangPath;
    std::string slowPath;
    std::string summaryPath;
    int slowLines = 0;
    std::atomic<int> mainThread{0};           // Vita: only this thread records stages
    long long summaryAt = 0;
    long long startedNs = 0;                  // start(): perf.log counts its time from here
    std::atomic<unsigned long long> frames{0};
    std::atomic<const char*> stage{"idle"};
    std::atomic<long long> lastFrameNs{0};
    std::atomic<long long> slowNs{static_cast<long long>(kSlowMs * 1e6)};
    Profile profile;
    Profile summary;                          // stages since the last perf.log line
    Context ctx;
};

inline State& state() {
    static State* s = new State;
    return *s;
}

// The static Vita link has one thread_local block for all threads (emutls without pthreads):
// a stage recorded by a decoder thread would land in the frame of the main thread.
inline bool onMain() {
#ifdef __vita__
    const int id = state().mainThread.load(std::memory_order_relaxed);
    return !id || id == sceKernelGetThreadId();
#else
    return true;
#endif
}

inline void copyText(char* dst, std::size_t cap, const char* src) {
    if (!cap) return;
    if (!src) src = "";
    const std::size_t n = std::min(std::strlen(src), cap - 1);
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

inline void publishPackage(const char* package) {
    auto& ctx = state().ctx;
    static thread_local char last[sizeof(ctx.package)]{};
    const char* v = package ? package : "";
    if (!std::strcmp(last, v)) return;
    copyText(last, sizeof(last), v);
    state().slowLines = 0;
    ctx.seq.fetch_add(1, std::memory_order_acq_rel);
    copyText(ctx.package, sizeof(ctx.package), v);
    ctx.seq.fetch_add(1, std::memory_order_acq_rel);
}

inline void publishWidget(const char* cls, const char* name) {
    auto& ctx = state().ctx;
    // Called for every widget measured, arranged and painted, always by the main thread.
    char value[sizeof(ctx.widget)];
    std::size_t n = 0;
    auto put = [&](const char* s) { while (s && *s && n + 1 < sizeof(value)) value[n++] = *s++; };
    if (name && *name) { put(name); put(" ["); put(cls); put("]"); }
    else put(cls);
    value[n++] = 0;
    if (!std::memcmp(ctx.widget, value, n)) return;
    ctx.seq.fetch_add(1, std::memory_order_acq_rel);
    std::memcpy(ctx.widget, value, n);
    ctx.seq.fetch_add(1, std::memory_order_acq_rel);
}

inline void publishVm(const char* owner, const char* function) {
    auto& ctx = state().ctx;
    static thread_local const char* lastOwner = nullptr;
    static thread_local const char* lastFunction = nullptr;
    owner = owner ? owner : "";
    function = function ? function : "";
    if (owner == lastOwner && function == lastFunction) return;
    lastOwner = owner;
    lastFunction = function;
    ctx.seq.fetch_add(1, std::memory_order_acq_rel);
    copyText(ctx.vmOwner, sizeof(ctx.vmOwner), owner);
    copyText(ctx.vmFunction, sizeof(ctx.vmFunction), function);
    ctx.seq.fetch_add(1, std::memory_order_acq_rel);
}

struct Snapshot {
    std::string package, widget, vmOwner, vmFunction;
};

inline Snapshot snapshot() {
    auto& ctx = state().ctx;
    Snapshot out;
    for (int attempt = 0; attempt < 1000; ++attempt) {
        const unsigned s1 = ctx.seq.load(std::memory_order_acquire);
        if (s1 & 1u) {
            std::this_thread::yield();
            continue;
        }
        char p[sizeof(ctx.package)], w[sizeof(ctx.widget)], o[sizeof(ctx.vmOwner)], f[sizeof(ctx.vmFunction)];
        std::memcpy(p, ctx.package, sizeof(p));
        std::memcpy(w, ctx.widget, sizeof(w));
        std::memcpy(o, ctx.vmOwner, sizeof(o));
        std::memcpy(f, ctx.vmFunction, sizeof(f));
        const unsigned s2 = ctx.seq.load(std::memory_order_acquire);
        if (s1 == s2) {
            p[sizeof(p) - 1] = w[sizeof(w) - 1] = 0;
            o[sizeof(o) - 1] = f[sizeof(f) - 1] = 0;
            out.package = p;
            out.widget = w;
            out.vmOwner = o;
            out.vmFunction = f;
            return out;
        }
    }
    return out;
}

// One line of a diagnostics file. On Vita the writer thread of vitalog does the file work.
inline void append(const std::string& path, const std::string& line) {
#ifdef __vita__
    const auto slash = path.rfind('/');
    pv::vlog::post(path.c_str() + (slash == std::string::npos ? 0 : slash + 1), line);
#else
    std::lock_guard<detail::Lock> lk(state().ioMutex);
    if (std::FILE* f = std::fopen(path.c_str(), "a")) {
        std::fprintf(f, "%s\n", line.c_str());
        std::fclose(f);
    }
#endif
}

inline void writeHang(double staleMs, unsigned long long frame) {
    auto& st = state();
    if (st.hangPath.empty()) return;
    char ts[32];
    timestamp(ts, sizeof(ts));
    const Snapshot ctx = snapshot();
    const char* stage = st.stage.load(std::memory_order_relaxed);
    char line[900];
    std::snprintf(line, sizeof(line), "%s HANG %.0f ms frame=%llu stage=%s pkg=%s widget=%s vm=%s.%s",
                  ts, staleMs, frame, stage ? stage : "?", ctx.package.c_str(),
                  ctx.widget.c_str(), ctx.vmOwner.c_str(), ctx.vmFunction.c_str());
    append(st.hangPath, line);
}

inline void watchLoop() {
    auto& st = state();
    unsigned long long last = st.frames.load(std::memory_order_relaxed);
    long long lastChange = nowNs();
    long long lastReport = 0;
    while (!st.stop.load(std::memory_order_relaxed)) {
#ifdef __vita__
        sceKernelDelayThread(100000);
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
#endif
        if (st.stop.load(std::memory_order_relaxed)) break;
        const unsigned long long current = st.frames.load(std::memory_order_relaxed);
        const long long now = nowNs();
        if (current != last) {
            last = current;
            lastChange = now;
            lastReport = 0;
            continue;
        }
        const std::uint64_t stale = static_cast<std::uint64_t>(std::max(0LL, now - lastChange));
        if (stale >= kHangNs && (lastReport == 0 || static_cast<std::uint64_t>(now - lastReport) >= kHangNs)) {
            writeHang(double(stale) / 1e6, current);
            lastReport = now;
        }
    }
    st.running.store(false, std::memory_order_release);
}

inline void addStage(const char* name, long long ns) {
    if (!name || ns <= 0) return;
    FrameState& f = timing().frame;
    if (!f.open) return;
    for (int i = 0; i < f.stageCount; ++i) {
        if (f.stages[i].name == name) {
            f.stages[i].ns += ns;
            return;
        }
    }
    if (f.stageCount < kMaxStages) f.stages[f.stageCount++] = {name, ns};
}

inline void newFrame(const char* kind) {
    auto& st = state();
    FrameState& f = timing().frame;
    f = FrameState{};
    f.open = true;
    f.kind = kind;
    f.startNs = nowNs();
    f.seq = st.frames.fetch_add(1, std::memory_order_relaxed) + 1;
}

inline void addTo(Profile& p, const char* name, long long ns) {
    int k = 0;
    for (; k < p.count; ++k) if (p.stages[k].name == name) break;
    if (k == p.count) {
        if (p.count >= 48) return;
        p.stages[p.count++] = {name, 0, 0, 0};
    }
    ProfileStage& s = p.stages[k];
    ++s.count;
    s.totalNs += ns;
    if (ns > s.maxNs) s.maxNs = ns;
}
inline void accumulate(Profile& p, const FrameState& f, long long totalNs) {
    ++p.frames;
    p.frameTotalNs += totalNs;
    if (totalNs > p.frameMaxNs) p.frameMaxNs = totalNs;
    for (int i = 0; i < f.stageCount; ++i)
        if (f.stages[i].name && f.stages[i].ns > 0) addTo(p, f.stages[i].name, f.stages[i].ns);
}

// perf.log: every ten seconds the average and worst frame and the average cost of each stage
// over all frames of the period, so a console session shows what its scenes cost (R078).
inline void writeSummary(long long endNs) {
    auto& st = state();
    if (st.summaryPath.empty()) return;
    if (!st.summaryAt) st.summaryAt = endNs + kSummaryNs;
    if (endNs < st.summaryAt || !st.summary.frames) return;
    const double span = double(endNs - st.summaryAt + kSummaryNs) / 1e9;
    st.summaryAt = endNs + kSummaryNs;
    Profile& p = st.summary;
    std::sort(p.stages, p.stages + p.count,
              [](const ProfileStage& a, const ProfileStage& b) { return a.totalNs > b.totalNs; });
    const double n = double(p.frames) * 1e6;
    char part[160];
    std::snprintf(part, sizeof(part), "%.0fs frames=%llu drawn=%llu fps=%.1f avg=%.1f max=%.0f pkg=", double(endNs - st.startedNs) / 1e9,
                  p.frames, p.drawn, double(p.frames) / span, double(p.frameTotalNs) / n, double(p.frameMaxNs) / 1e6);
    std::string line = part;
    line += st.ctx.package;
    for (int i = 0; i < p.count && line.size() < 860; ++i) {
        const ProfileStage& s = p.stages[i];
        if (double(s.totalNs) / n < 0.1 && double(s.maxNs) < 2e7) continue;
        std::snprintf(part, sizeof(part), " %s=%.1f/%.0f", s.name, double(s.totalNs) / n, double(s.maxNs) / 1e6);
        line += part;
    }
#ifdef __vita__
    // R081: memory the system can still give (main and video) and the use of the C heap, in MB.
    SceKernelFreeMemorySizeInfo mem{};
    mem.size = sizeof(mem);
    if (sceKernelGetFreeMemorySize(&mem) >= 0) {
        const struct mallinfo heap = mallinfo();
        std::snprintf(part, sizeof(part), " free=%.0f/%.0f heap=%.0f/%.0f", mem.size_user / 1048576.0, mem.size_cdram / 1048576.0,
                      double(heap.uordblks) / 1048576.0, double(heap.arena) / 1048576.0);
        line += part;
    }
#endif
    append(st.summaryPath, line);
    p = Profile{};
}

inline void flushProfile(FrameState& f, long long endNs) {
    auto& st = state();
    if (!f.updateDone) return;
    const long long totalNs = std::max(0LL, endNs - f.startNs);
    if (st.profile.enabled) accumulate(st.profile, f, totalNs);
    if (!st.summaryPath.empty()) {
        accumulate(st.summary, f, totalNs);
        writeSummary(endNs);
    }
}

inline void flushSlow(FrameState& f, long long endNs) {
    if (!f.open) return;
    const long long end = endNs;
    flushProfile(f, end);
    const double totalMs = double(std::max(0LL, endNs - f.startNs)) / 1e6;
    auto& st = state();
    if (std::max(0LL, endNs - f.startNs) <= st.slowNs.load(std::memory_order_relaxed)) return;
    if (st.slowPath.empty()) return;
    char ts[32];
    timestamp(ts, sizeof(ts));
    const Snapshot ctx = snapshot();
    if (st.slowLines >= kMaxSlowLines) return;
    char part[128];
    std::snprintf(part, sizeof(part), "%s SLOW frame=%llu kind=%s total=%.1fms", ts, f.seq, f.kind, totalMs);
    std::string line = part;
    line += " pkg=" + ctx.package + " widget=" + ctx.widget + " vm=" + ctx.vmOwner + "." + ctx.vmFunction + " stages=";
    bool first = true;
    for (int i = 0; i < f.stageCount; ++i) {
        if (!f.stages[i].name || f.stages[i].ns < 100000) continue;
        std::snprintf(part, sizeof(part), "%s%s=%.1f", first ? "" : ",", f.stages[i].name,
                      double(f.stages[i].ns) / 1e6);
        line += part;
        first = false;
    }
    if (first) line += "-";
    append(st.slowPath, line);
    ++st.slowLines;
}

}  // namespace detail

// Output paths are parameters (PC: next to the EXE; Vita: ux0:data/PukeyVita/...). Empty
// disables that log. Safe to call once; later calls are ignored.
inline void start(const std::string& hangPath, const std::string& slowPath,
                  const std::string& summaryPath = {}) {
    auto& st = detail::state();
    if (st.running.exchange(true, std::memory_order_acq_rel)) return;
    {
        std::lock_guard<detail::Lock> lk(st.ioMutex);
        st.hangPath = hangPath;
        st.slowPath = slowPath;
        st.summaryPath = summaryPath;
        st.slowLines = 0;
        st.startedNs = detail::nowNs();
#ifdef __vita__
        st.mainThread.store(sceKernelGetThreadId(), std::memory_order_relaxed);
#else
        for (const std::string* path : {&slowPath, &summaryPath})
            if (!path->empty()) if (std::FILE* f = std::fopen(path->c_str(), "w")) std::fclose(f);
#endif
    }
    st.stop.store(false, std::memory_order_release);
    st.lastFrameNs.store(detail::nowNs(), std::memory_order_relaxed);
#ifndef __vita__
    st.thread = std::thread(detail::watchLoop);
    st.thread.detach();
#endif   // Vita: std::thread aborts; vita.cpp starts a kernel thread running runLoop().
}

// Body of the watchdog thread for platforms that create it themselves (Vita).
inline void runLoop() { detail::watchLoop(); }

inline void stop() {
    auto& st = detail::state();
    st.stop.store(true, std::memory_order_release);
}

// Diagnostics (PC profiling): threshold of the slow-frame log and per-stage averages/maxima.
inline void setSlowThresholdMs(double ms) {
    detail::state().slowNs.store(static_cast<long long>(ms * 1e6), std::memory_order_relaxed);
}
inline void profileReset() {
    auto& st = detail::state();
    st.profile = detail::Profile{};
}
inline void profileSetEnabled(bool on) {
    detail::state().profile.enabled = on;
}
inline bool profileWrite(const std::string& path) {
    const auto& st = detail::state();
    const auto& p = st.profile;
    std::FILE* out = std::fopen(path.c_str(), "w");
    if (!out) return false;
    const unsigned long long n = p.frames ? p.frames : 1;
    std::fprintf(out, "frames %llu\n", p.frames);
    std::fprintf(out, "frame avg %.3f max %.3f\n", double(p.frameTotalNs) / 1e6 / double(n), double(p.frameMaxNs) / 1e6);
    for (int i = 0; i < p.count; ++i) {
        const auto& s = p.stages[i];
        const unsigned long long c = s.count ? s.count : 1;
        std::fprintf(out, "%s count %llu avg %.3f max %.3f\n", s.name ? s.name : "?",
                     s.count, double(s.totalNs) / 1e6 / double(c), double(s.maxNs) / 1e6);
    }
    std::fclose(out);
    return true;
}

inline bool running() { return detail::state().running.load(std::memory_order_acquire); }

// Current stage label; Scope restores the previous label when nested stages end.
inline void setStage(const char* name) { detail::state().stage.store(name ? name : "idle", std::memory_order_relaxed); }
inline const char* stage() { return detail::state().stage.load(std::memory_order_relaxed); }

struct Scope {
    const char* previous = nullptr;
    const char* name = nullptr;               // null: not the main thread, nothing is recorded
    long long began = 0;
    explicit Scope(const char* n) {
        if (!detail::onMain()) return;
        name = n ? n : "?";
        // One writer: a plain load and store instead of an exchange.
        previous = detail::state().stage.load(std::memory_order_relaxed);
        detail::state().stage.store(name, std::memory_order_relaxed);
        began = detail::nowNs();
    }
    ~Scope() {
        if (!name) return;
        detail::addStage(name, detail::nowNs() - began);
        detail::state().stage.store(previous, std::memory_order_relaxed);
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};

inline void setPackage(const char* package) { detail::publishPackage(package); }
inline void setWidget(const char* cls, const char* name) { detail::publishWidget(cls, name); }
inline void setVmCall(const char* owner, const char* function) { detail::publishVm(owner, function); }

// Frame lifecycle: update opens a frame and leaves it pending until render (update+render
// becomes one measured frame). An update without a following render is flushed as its own
// update-only frame when the next update starts (check_ui/headless loops).
inline void beginUpdate() {
    detail::FrameState& f = detail::timing().frame;
    if (f.open) detail::flushSlow(f, detail::nowNs());
    detail::newFrame("update");
}
inline void endUpdate() {
    detail::FrameState& f = detail::timing().frame;
    if (!f.open) return;
    f.updateDone = true;
}
inline void beginRender() {
    detail::FrameState& f = detail::timing().frame;
    if (f.open && f.updateDone) return; // same frame as the preceding update
    if (f.open) detail::flushSlow(f, detail::nowNs());
    detail::newFrame("render");
}
// Time of the main thread between two frames (waiting for the GPU and the display): perf.log
// lists it with the stages, the frame time does not include it (R080).
inline void addWait(const char* name, long long ns) {
    auto& st = detail::state();
    if (!st.summaryPath.empty() && detail::onMain() && ns > 0) detail::addTo(st.summary, name, ns);
}
inline void endRender() {
    detail::FrameState& f = detail::timing().frame;
    if (!f.open) return;
    ++detail::state().summary.drawn;
    detail::flushSlow(f, detail::nowNs());
    f = detail::FrameState{};
}

}  // namespace pv::watchdog

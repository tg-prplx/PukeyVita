#include "core/memstat.hpp"
#include "core/objects.hpp"
#include "core/umg.hpp"
#include "core/gfx.hpp"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#ifdef __vita__
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <malloc.h>
extern "C" unsigned int _newlib_heap_size_user;     // vita.cpp
#endif
#include <new>
#ifdef _WIN32
#include <malloc.h>
#endif
#include <set>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#endif

namespace pv::memstat {
namespace {

constexpr int kCats = int(Cat::count);
const char* const kNames[kCats] = {
    "paks", "objects", "vm", "vmstr", "textures", "meshes", "fonts", "glyphs",
    "umg", "audio", "video", "gfx", "caches"
};

struct Counter {
    long long cur = 0, peak = 0;
    long long items = 0, peakItems = 0;
};
Counter gCat[kCats];

constexpr int kSubs = 512;
struct SubCounter {
    int cat = -1;
    char name[96]{};
    long long cur = 0, peak = 0, items = 0, peakItems = 0;
};
SubCounter gSubs[kSubs];
int gSubCount = 0;

// Fixed allocation table (no heap use inside operator delete). Entries are tagged only by
// hooks in allowed source files; all other pointers miss the table quickly.
constexpr int kSlots = 8192;
struct AllocEntry {
    void* ptr = nullptr;
    unsigned int bytes = 0;
    unsigned int items = 0;
    unsigned short cat = 0;
    unsigned short sub = 0xffffu;
};
AllocEntry gAllocs[kSlots];            // open addressing; ptr null = empty
constexpr int kMaxTracked = kSlots * 3 / 4;
std::atomic<int> gTracked{0};
#ifdef __vita__
std::atomic<bool> gTracking{false};
#else
std::atomic<bool> gTracking{true};
#endif
std::atomic_flag gLock = ATOMIC_FLAG_INIT;
std::atomic<long long> gHeapLive{0}, gHeapPeak{0}, gHeapAddedTotal{0}, gHeapRemovedTotal{0};
ExternalPoll gExternalPoll = nullptr;
void heapAdded(std::size_t n) {
#ifdef __vita__
    (void)n;                           // frees are not counted there, so neither are allocations
    return;
#endif
    gHeapAddedTotal.fetch_add(static_cast<long long>(n));
    const long long v = gHeapLive.fetch_add(static_cast<long long>(n)) + static_cast<long long>(n);
    long long peak = gHeapPeak.load();
    while (v > peak && !gHeapPeak.compare_exchange_weak(peak, v)) {}
}
void heapRemoved(void* p, std::size_t known = 0) {
#ifdef _WIN32
    if (p) {
        const std::size_t n = known ? known : _msize(p);
        gHeapRemovedTotal.fetch_add(static_cast<long long>(n));
        gHeapLive.fetch_sub(static_cast<long long>(n));
    }
#else
    (void)p; (void)known;
#endif
}

struct Lock {
    Lock() {
        while (gLock.test_and_set(std::memory_order_acquire)) {
#ifdef __vita__
            sceKernelDelayThread(20);  // the holder may be a thread of lower priority on this core
#endif
        }
    }
    ~Lock() { gLock.clear(std::memory_order_release); }
};

void adjustCat(int c, long long db, long long di) {
    if (c < 0 || c >= kCats) return;
    Counter& s = gCat[c];
    s.cur += db; if (s.cur < 0) s.cur = 0;
    s.items += di; if (s.items < 0) s.items = 0;
    if (s.cur > s.peak) s.peak = s.cur;
    if (s.items > s.peakItems) s.peakItems = s.items;
}
void adjustSub(int idx, long long db, long long di) {
    if (idx < 0 || idx >= gSubCount) return;
    SubCounter& s = gSubs[idx];
    s.cur += db; if (s.cur < 0) s.cur = 0;
    s.items += di; if (s.items < 0) s.items = 0;
    if (s.cur > s.peak) s.peak = s.cur;
    if (s.items > s.peakItems) s.peakItems = s.items;
}
int internSub(int cat, const char* name) {
    if (!name || !*name) return -1;
    for (int i = 0; i < gSubCount; ++i)
        if (gSubs[i].cat == cat && std::strcmp(gSubs[i].name, name) == 0) return i;
    if (gSubCount >= kSubs) return -1;
    SubCounter& s = gSubs[gSubCount];
    s.cat = cat;
    // Manual copy: snprintf pulls newlib stdio/reent/TLS into the bare ARM emulation test
    // (R043: __getreent -> sceKernelGetTLSAddr stub, not mapped in Unicorn).
    int n = 0;
    for (; n + 1 < int(sizeof(s.name)) && name[n]; ++n) s.name[n] = name[n];
    s.name[n] = '\0';
    return gSubCount++;
}
std::size_t slotOf(void* p) {
    const std::uintptr_t v = reinterpret_cast<std::uintptr_t>(p);
    std::uint64_t h = std::uint64_t(v >> 4) * 11400714819323198485ull;
    return std::size_t((h ^ (h >> 32)) & (kSlots - 1));
}
AllocEntry* findEntry(void* p) {
    if (!p) return nullptr;
    std::size_t i = slotOf(p);
    for (int probe = 0; probe < kSlots; ++probe) {
        AllocEntry& e = gAllocs[(i + probe) & (kSlots - 1)];
        if (!e.ptr) return nullptr;
        if (e.ptr == p) return &e;
    }
    return nullptr;
}
// Closes the probe chain behind the removed entry. Tombstones never became empty again, so
// lookups of untracked pointers (almost every delete) grew towards a scan of the whole table.
void removeEntry(AllocEntry* e) {
    std::size_t hole = std::size_t(e - gAllocs);
    for (std::size_t i = (hole + 1) & (kSlots - 1); gAllocs[i].ptr; i = (i + 1) & (kSlots - 1)) {
        const std::size_t home = slotOf(gAllocs[i].ptr);
        if (((i - home) & (kSlots - 1)) < ((i - hole) & (kSlots - 1))) continue;
        gAllocs[hole] = gAllocs[i];
        hole = i;
    }
    gAllocs[hole] = AllocEntry{};
    gTracked.fetch_sub(1, std::memory_order_relaxed);
}
void untrackLocked(void* p) {
    AllocEntry* e = findEntry(p);
    if (!e) return;
    adjustCat(e->cat, -static_cast<long long>(e->bytes), -static_cast<long long>(e->items));
    if (e->sub != 0xffffu) adjustSub(e->sub, -static_cast<long long>(e->bytes), -static_cast<long long>(e->items));
    removeEntry(e);
}

void adjustValue(const pv::io::Value& v, long long& bytes, long long& strings,
                 std::vector<const pv::io::Instance*>& found) {
    if (v.s.capacity() >= 16) strings += static_cast<long long>(v.s.capacity() + 1);
    if (v.name.capacity() >= 16) strings += static_cast<long long>(v.name.capacity() + 1);
    if (v.type.capacity() >= 16) strings += static_cast<long long>(v.type.capacity() + 1);
    bytes += static_cast<long long>(v.items.capacity() * sizeof(pv::io::Value));
    if (v.instance) found.push_back(v.instance);
    for (const auto& item : v.items) adjustValue(item, bytes, strings, found);
}
void adjustMap(const pv::io::ValueMap& map, long long& bytes, long long& strings,
               std::vector<const pv::io::Instance*>& found) {
    // Approximate libstdc++/MSVC red-black node: key+value pair plus three pointers/colour.
    for (const auto& kv : map) {
        bytes += static_cast<long long>(sizeof(kv) + 32);
        if (kv.first.capacity() >= 16) strings += static_cast<long long>(kv.first.capacity() + 1);
        adjustValue(kv.second, bytes, strings, found);
    }
}
void adjustObject(const pv::io::Object& ob, long long& bytes, long long& strings,
                  std::vector<const pv::io::Instance*>& found) {
    if (ob.package.capacity() >= 16) strings += static_cast<long long>(ob.package.capacity() + 1);
    if (ob.name.capacity() >= 16) strings += static_cast<long long>(ob.name.capacity() + 1);
    if (ob.cls.capacity() >= 16) strings += static_cast<long long>(ob.cls.capacity() + 1);
    if (ob.archetypePath.capacity() >= 16) strings += static_cast<long long>(ob.archetypePath.capacity() + 1);
    bytes += static_cast<long long>(ob.props.capacity() * sizeof(pv::io::Value));
    for (const auto& v : ob.props) adjustValue(v, bytes, strings, found);
}

struct DynamicTotals {
    long long objBytes = 0, objItems = 0;
    long long vmBytes = 0, vmStrings = 0, vmItems = 0;
    long long umgBytes = 0, umgItems = 0;
};

void measureWidget(const pv::ui::Widget& w, DynamicTotals& t,
                   std::set<const void*>& widgets, std::vector<const pv::io::Instance*>& pending) {
    if (!widgets.insert(&w).second) return;
    t.umgItems++;
    t.umgBytes += static_cast<long long>(sizeof(pv::ui::Widget));
    const std::string* names[] = {&w.native, &w.cls};
    for (const auto* s : names)
        if (s->capacity() >= 16) t.umgBytes += static_cast<long long>(s->capacity() + 1);
    long long wstr = 0;
    adjustMap(w.values, t.umgBytes, wstr, pending);
    adjustMap(w.frame, t.umgBytes, wstr, pending);
    adjustMap(w.slotInstance.values, t.umgBytes, wstr, pending);
    adjustMap(w.slotInstance.frame, t.umgBytes, wstr, pending);
    t.umgBytes += wstr;
    if (w.slotInstance.cls.capacity() >= 16) t.umgBytes += static_cast<long long>(w.slotInstance.cls.capacity() + 1);
    t.umgBytes += static_cast<long long>(w.children.capacity() * sizeof(std::unique_ptr<pv::ui::Widget>));
    for (const auto& c : w.children) if (c) measureWidget(*c, t, widgets, pending);
    if (w.tree) measureWidget(*w.tree, t, widgets, pending);
}

#ifdef _WIN32
void processMemory(long long& working, long long& peakWorking, long long& privateBytes,
                   long long& peakPrivate) {
    working = peakWorking = privateBytes = peakPrivate = 0;
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc))) {
        working = static_cast<long long>(pmc.WorkingSetSize);
        peakWorking = static_cast<long long>(pmc.PeakWorkingSetSize);
        privateBytes = static_cast<long long>(pmc.PrivateUsage);
        peakPrivate = static_cast<long long>(pmc.PeakPagefileUsage);
    }
}
#else
void processMemory(long long& working, long long& peakWorking, long long& privateBytes,
                   long long& peakPrivate) {
    working = peakWorking = privateBytes = peakPrivate = 0;
}
#endif

} // namespace

const char* name(Cat c) {
    const int i = int(c);
    return i >= 0 && i < kCats ? kNames[i] : "?";
}

void add(Cat c, long long bytes, long long items) {
    Lock lk;
    adjustCat(int(c), bytes, items);
}

void set(Cat c, long long bytes, long long items) {
    Lock lk;
    Counter& s = gCat[int(c)];
    s.cur = std::max<long long>(0, bytes);
    s.items = std::max<long long>(0, items);
    if (s.cur > s.peak) s.peak = s.cur;
    if (s.items > s.peakItems) s.peakItems = s.items;
}

void setSub(Cat c, const char* sub, long long bytes, long long items) {
    Lock lk;
    const int ci = int(c);
    const int si = internSub(ci, sub);
    if (si < 0) return;
    SubCounter& s = gSubs[si];
    const long long db = std::max<long long>(0, bytes) - s.cur;
    const long long di = std::max<long long>(0, items) - s.items;
    adjustCat(ci, db, di);
    adjustSub(si, db, di);
}

void trackVector(void* data, Cat c, std::size_t capacityBytes, long long items, const char* sub) {
    void* base = data;
#if defined(_MSC_VER) && defined(_WIN32)
    if (data && capacityBytes >= 4096) {
        const std::uintptr_t q = reinterpret_cast<std::uintptr_t>(data);
        const std::uintptr_t p = *reinterpret_cast<const std::uintptr_t*>(q - 8);
        if (q > p && q - p >= 8 && q - p <= 40) base = reinterpret_cast<void*>(p);
    }
#endif
    track(base, c, capacityBytes, items, sub);
}

void track(void* ptr, Cat c, std::size_t bytes, long long items, const char* sub) {
    if (!ptr || bytes == 0 || !gTracking.load(std::memory_order_relaxed)) return;
    Lock lk;
    const int ci = int(c);
    const int si = internSub(ci, sub);
    const unsigned int b32 = static_cast<unsigned int>(std::min<std::size_t>(bytes, 0xffffffffu));
    const unsigned int i32 = static_cast<unsigned int>(std::clamp<long long>(items, 0, 0xffffffffll));
    if (AllocEntry* e = findEntry(ptr)) {
        adjustCat(e->cat, -static_cast<long long>(e->bytes), -static_cast<long long>(e->items));
        if (e->sub != 0xffffu) adjustSub(e->sub, -static_cast<long long>(e->bytes), -static_cast<long long>(e->items));
        e->cat = static_cast<unsigned short>(ci);
        e->sub = si < 0 ? 0xffffu : static_cast<unsigned short>(si);
        e->bytes = b32;
        e->items = i32;
        adjustCat(ci, b32, i32);
        if (si >= 0) adjustSub(si, b32, i32);
        return;
    }
    if (gTracked.load(std::memory_order_relaxed) >= kMaxTracked) return;   // leave untracked
    std::size_t insertAt = slotOf(ptr);
    while (gAllocs[insertAt].ptr) insertAt = (insertAt + 1) & (kSlots - 1);
    gTracked.fetch_add(1, std::memory_order_relaxed);
    AllocEntry& e = gAllocs[insertAt];
    e.ptr = ptr;
    e.cat = static_cast<unsigned short>(ci);
    e.sub = si < 0 ? 0xffffu : static_cast<unsigned short>(si);
    e.bytes = b32;
    e.items = i32;
    adjustCat(ci, b32, i32);
    if (si >= 0) adjustSub(si, b32, i32);
}

void untrack(void* ptr) {
    if (!ptr || !gTracked.load(std::memory_order_relaxed)) return;
    Lock lk;
    untrackLocked(ptr);
}

void onFree(void* ptr) {
    if (!ptr || !gTracked.load(std::memory_order_relaxed)) return;
    Lock lk;
    untrackLocked(ptr);
}

void trackGfxFrame(const pv::gfx::Frame& frame) {
    if (!gTracking.load(std::memory_order_relaxed)) return;
    trackVector(const_cast<pv::gfx::Command*>(frame.commands.data()), Cat::gfx,
                frame.commands.capacity() * sizeof(pv::gfx::Command),
                static_cast<long long>(frame.commands.size()), "commands");
    for (const auto& cmd : frame.commands) {
        if (cmd.kind != pv::gfx::CmdKind::Draw) continue;
        const pv::gfx::Draw3D& d = cmd.draw;
        if (!d.vertices.empty())
            trackVector(const_cast<pv::gfx::Vertex3D*>(d.vertices.data()), Cat::gfx,
                        d.vertices.capacity() * sizeof(pv::gfx::Vertex3D),
                        static_cast<long long>(d.vertices.size()), "sprite_vertices");
        if (!d.indices.empty())
            trackVector(const_cast<std::uint32_t*>(d.indices.data()), Cat::gfx,
                        d.indices.capacity() * sizeof(std::uint32_t),
                        static_cast<long long>(d.indices.size()), "sprite_indices");
    }
}

void sampleDynamic(const pv::io::Objects* objects, const pv::ui::Screen* screen,
                   const pv::io::Instance* const* extraRoots, int extraCount) {
    if (gExternalPoll) gExternalPoll();
    DynamicTotals t;
    std::vector<const pv::io::Instance*> pending;
    std::set<const void*> widgets, instances;
    if (objects) {
        t.objItems = static_cast<long long>(objects->all.size());
        t.objBytes = static_cast<long long>(objects->all.capacity() * sizeof(pv::io::Object));
        for (const auto& ob : objects->all) adjustObject(ob, t.objBytes, t.objBytes, pending);
        for (const auto& kv : objects->tables) {
            t.objBytes += static_cast<long long>(sizeof(kv) + 32);
            if (kv.first.capacity() >= 16) t.objBytes += static_cast<long long>(kv.first.capacity() + 1);
            const auto& pt = kv.second;
            t.objBytes += static_cast<long long>(pt.names.capacity() * sizeof(std::string));
            for (const auto& s : pt.names) if (s.capacity() >= 16) t.objBytes += static_cast<long long>(s.capacity() + 1);
            t.objBytes += static_cast<long long>(pt.imports.capacity() * sizeof(pv::io::Objects::ImportRef));
            for (const auto& im : pt.imports) if (im.path.capacity() >= 16) t.objBytes += static_cast<long long>(im.path.capacity() + 1);
        }
    }
    if (screen) {
        t.umgBytes += static_cast<long long>((screen->created.capacity() + screen->viewport.capacity()) *
                                             sizeof(std::unique_ptr<pv::ui::Widget>));
        t.umgBytes += static_cast<long long>(screen->proxies.capacity() *
                                             sizeof(std::unique_ptr<pv::io::Instance>));
        for (const auto& w : screen->created) if (w) measureWidget(*w, t, widgets, pending);
        for (const auto& vp : screen->viewport) if (vp.second) measureWidget(*vp.second, t, widgets, pending);
        for (const auto& p : screen->proxies) if (p) pending.push_back(p.get());
    }
    if (extraRoots) for (int i = 0; i < extraCount; ++i) if (extraRoots[i]) pending.push_back(extraRoots[i]);
    // Widgets are Instances too: mark their addresses so the VM pass skips them.
    for (const void* wp : widgets) instances.insert(wp);
    // Resolve pending instance values until closure.
    for (std::size_t q = 0; q < pending.size(); ++q) {
        const pv::io::Instance* inst = pending[q];
        if (!inst) continue;
        if (instances.count(inst)) continue;
        const void* addr = static_cast<const void*>(inst);
        if (widgets.count(addr)) {
            measureWidget(*static_cast<const pv::ui::Widget*>(addr), t, widgets, pending);
            instances.insert(addr);
            continue;
        }
        instances.insert(inst);
        std::vector<const pv::io::Instance*> nested;
        t.vmItems++;
        t.vmBytes += static_cast<long long>(sizeof(pv::io::Instance));
        if (inst->cls.capacity() >= 16) t.vmStrings += static_cast<long long>(inst->cls.capacity() + 1);
        adjustMap(inst->values, t.vmBytes, t.vmStrings, nested);
        adjustMap(inst->frame, t.vmBytes, t.vmStrings, nested);
        for (auto* n : nested) pending.push_back(n);
    }
    set(Cat::objects, t.objBytes, t.objItems);
    set(Cat::vm, t.vmBytes, t.vmItems);
    set(Cat::vmStrings, t.vmStrings, 0);
    set(Cat::umg, t.umgBytes, t.umgItems);
}

void trace(double t, bool subcategories) {
    if (gExternalPoll) gExternalPoll();
    static const Cat order[] = {
        Cat::paks, Cat::objects, Cat::vm, Cat::vmStrings, Cat::textures, Cat::meshes,
        Cat::fonts, Cat::glyphs, Cat::umg, Cat::audio, Cat::video, Cat::gfx, Cat::caches
    };
    Counter cats[kCats];
    SubCounter subs[kSubs];
    int subCount = 0;
    {
        Lock lk;
        for (int i = 0; i < kCats; ++i) cats[i] = gCat[i];
        subCount = gSubCount;
        for (int i = 0; i < subCount; ++i) subs[i] = gSubs[i];
    }
    for (Cat c : order) {
        const int ci = int(c);
        std::printf("mem %.3f %s %lld/%lld\n", t, kNames[ci], cats[ci].cur, cats[ci].peak);
    }
    const int counts[] = {int(Cat::textures), int(Cat::glyphs), int(Cat::umg), int(Cat::vm)};
    for (int ci : counts)
        std::printf("mem %.3f %s.n %lld/%lld\n", t, kNames[ci], cats[ci].items, cats[ci].peakItems);
    if (subcategories) {
        for (int i = 0; i < subCount; ++i) {
            const SubCounter& s = subs[i];
            if (s.cur == 0 && s.peak == 0) continue;
            std::printf("mem %.3f %s:%s %lld/%lld\n", t, kNames[s.cat], s.name, s.cur, s.peak);
        }
    }
    std::fflush(stdout);
}

void setExternalPoll(ExternalPoll poll) { gExternalPoll = poll; }
void finish(double t) {
    if (gExternalPoll) gExternalPoll();
    long long ws = 0, pws = 0, priv = 0, ppriv = 0;
    processMemory(ws, pws, priv, ppriv);
    trace(t, true);
    long long sum = 0, peak = 0;
    {
        Lock lk;
        for (int i = 0; i < kCats; ++i) { sum += gCat[i].cur; peak += gCat[i].peak; }
    }
    std::printf("mem %.3f process.private %lld/%lld\n", t, priv, ppriv);
    std::printf("mem %.3f process.working %lld/%lld\n", t, ws, pws);
    std::printf("mem %.3f categories.total %lld/%lld\n", t, sum, peak);
    std::printf("mem %.3f heap.total %lld/%lld\n", t, gHeapLive.load(), gHeapPeak.load());
    std::printf("mem %.3f heap.churn %lld/%lld\n", t, gHeapAddedTotal.load(), gHeapRemovedTotal.load());
    if (priv > 0)
        std::printf("mem %.3f coverage.pct %.1f/%.1f\n", t, 100.0 * double(sum) / double(priv),
                    ppriv > 0 ? 100.0 * double(peak) / double(ppriv) : 0.0);
    std::fflush(stdout);
}

Snapshot snapshot() {
    Snapshot s;
    {
        Lock lk;
        for (int i = 0; i < kCats; ++i) {
            s.bytes[i] = gCat[i].cur;
            s.peakBytes[i] = gCat[i].peak;
            s.items[i] = gCat[i].items;
            s.peakItems[i] = gCat[i].peakItems;
        }
    }
    s.heapLive = gHeapLive.load();
    s.heapPeak = gHeapPeak.load();
    s.heapAdded = gHeapAddedTotal.load();
    s.heapRemoved = gHeapRemovedTotal.load();
    return s;
}

long long freeMain() {
#ifdef __vita__
    SceKernelFreeMemorySizeInfo info{};
    info.size = sizeof(info);
    if (sceKernelGetFreeMemorySize(&info) >= 0 && info.size_user > 0) return info.size_user;
#endif
    return -1;
}
long long freeHeap() {
#ifdef __vita__
    return (long long)_newlib_heap_size_user - (long long)mallinfo().uordblks;
#else
    return -1;
#endif
}

void setTracking(bool on) { gTracking.store(on, std::memory_order_relaxed); }

void reset() {
    Lock lk;
    for (int i = 0; i < kCats; ++i) gCat[i] = Counter{};
    for (int i = 0; i < kSubs; ++i) gSubs[i] = SubCounter{};
    gSubCount = 0;
    for (auto& e : gAllocs) e = AllocEntry{};
    gTracked.store(0, std::memory_order_relaxed);
}

} // namespace pv::memstat

// Global allocation replacement: every standard container allocation goes through malloc/free,
// and delete releases category accounting for tracked buffers. Replacing both new and delete
// is required for MSVC to use these definitions consistently.
namespace {
#ifdef __vita__
// R063: the newlib heap is limited; large buffers (decoded BGM/video PCM, video frames)
// live in their own main-memory memblocks and return to the system on delete.
struct VitaAllocHeader {
    std::uint32_t magic = 0;
    std::int32_t uid = -1;
};
constexpr std::uint32_t kVitaHeapMagic = 0x50564841u;  // "PVHA"
constexpr std::uint32_t kVitaBlockMagic = 0x50564d42u; // "PVMB"
// R064: 256 KiB, so the 384 KiB streaming audio ring (2 s stereo at 48 kHz) stays out of the
// tight newlib heap like the old multi-MB decoded PCM buffers.
constexpr std::size_t kVitaBlockThreshold = 256u * 1024u;

void* allocBytesTry(std::size_t n) noexcept {
    if (n == 0) n = 1;
    if (n > SIZE_MAX - sizeof(VitaAllocHeader) - 0x1000u) return nullptr;
    if (n >= kVitaBlockThreshold) {
        const std::size_t total = (n + sizeof(VitaAllocHeader) + 0xfffu) & ~std::size_t(0xfffu);
        const SceUID uid = sceKernelAllocMemBlock("pv_heap", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,
                                                  static_cast<SceSize>(total), nullptr);
        if (uid >= 0) {
            void* base = nullptr;
            if (sceKernelGetMemBlockBase(uid, &base) == 0 && base) {
                auto* h = static_cast<VitaAllocHeader*>(base);
                h->magic = kVitaBlockMagic;
                h->uid = static_cast<std::int32_t>(uid);
                pv::memstat::heapAdded(n);
                return static_cast<unsigned char*>(base) + sizeof(VitaAllocHeader);
            }
            sceKernelFreeMemBlock(uid);
        }
    }
    auto* h = static_cast<VitaAllocHeader*>(std::malloc(n + sizeof(VitaAllocHeader)));
    if (!h) return nullptr;
    h->magic = kVitaHeapMagic;
    h->uid = -1;
    pv::memstat::heapAdded(n);
    return reinterpret_cast<unsigned char*>(h) + sizeof(VitaAllocHeader);
}
void freeBytes(void* p) noexcept {
    if (!p) return;
    auto* h = reinterpret_cast<VitaAllocHeader*>(
        reinterpret_cast<unsigned char*>(p) - sizeof(VitaAllocHeader));
    if (h->magic == kVitaBlockMagic) {
        sceKernelFreeMemBlock(static_cast<SceUID>(h->uid));
        return;
    }
    if (h->magic == kVitaHeapMagic) {
        std::free(h);
        return;
    }
    std::free(p);
}
#else
void* allocBytesTry(std::size_t n) noexcept {
    if (n == 0) n = 1;
    void* p = std::malloc(n);
    if (p) pv::memstat::heapAdded(n);
    return p;
}
void freeBytes(void* p) noexcept { std::free(p); }
#endif
void* allocBytes(std::size_t n) {
    void* p = allocBytesTry(n);
    if (!p) throw std::bad_alloc();
    return p;
}
void* allocBytesNoThrow(std::size_t n) noexcept { return allocBytesTry(n); }
} // namespace
void* operator new(std::size_t n) { return allocBytes(n); }
void* operator new[](std::size_t n) { return allocBytes(n); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return allocBytesNoThrow(n); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return allocBytesNoThrow(n); }
void operator delete(void* p) noexcept {
    pv::memstat::onFree(p);
    pv::memstat::heapRemoved(p);
    freeBytes(p);
}
void operator delete(void* p, std::size_t n) noexcept {
    pv::memstat::onFree(p);
    pv::memstat::heapRemoved(p, n);
    freeBytes(p);
}
void operator delete[](void* p) noexcept {
    pv::memstat::onFree(p);
    pv::memstat::heapRemoved(p);
    freeBytes(p);
}
void operator delete[](void* p, std::size_t n) noexcept {
    pv::memstat::onFree(p);
    pv::memstat::heapRemoved(p, n);
    freeBytes(p);
}
void operator delete(void* p, const std::nothrow_t&) noexcept {
    pv::memstat::onFree(p);
    pv::memstat::heapRemoved(p);
    freeBytes(p);
}
void operator delete[](void* p, const std::nothrow_t&) noexcept {
    pv::memstat::onFree(p);
    pv::memstat::heapRemoved(p);
    freeBytes(p);
}

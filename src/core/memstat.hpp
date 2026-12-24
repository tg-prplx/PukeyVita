#pragma once
// Memory accounting for the engine (R040). Categories of resident allocations, current and
// peak, plus a PC process total (GetProcessMemoryInfo) to check category coverage.
// Hooks live at the large-buffer allocations (paks, textures, meshes, fonts, audio, video,
// gfx, caches); VM instances/strings and UMG widgets are sampled from the live object trees.
#include <cstddef>

namespace pv::io { class Objects; struct Instance; }
namespace pv::ui { class Screen; }
namespace pv::gfx { struct Frame; }

namespace pv::memstat {

enum class Cat {
    paks = 0,
    objects,
    vm,
    vmStrings,
    textures,
    meshes,
    fonts,
    glyphs,
    umg,
    audio,
    video,
    gfx,
    caches,
    count
};

const char* name(Cat c);

// Explicit adjustment (signed, bytes). Counts are optional item deltas.
void add(Cat c, long long bytes, long long items = 0);
// Set current value (used by live-tree sampling).
void set(Cat c, long long bytes, long long items = 0);
// Named sub-counter; its bytes are included into the base category.
void setSub(Cat c, const char* sub, long long bytes, long long items = 0);
// Track an allocation until operator delete (or untrack) frees it. Idempotent per pointer:
// retracking the same pointer updates bytes/category without double counting. sub is an
// optional package/kind tag (textures per package, meshes vertices/indices).
void track(void* ptr, Cat c, std::size_t bytes, long long items = 0, const char* sub = nullptr);
// Same for std::vector data pointers (MSVC over-aligns allocations >=4096 bytes with a
// stored base pointer, so the tracked key is the original operator new block).
void trackVector(void* data, Cat c, std::size_t capacityBytes, long long items = 0,
                 const char* sub = nullptr);
void untrack(void* ptr);
void onFree(void* ptr);          // called from global operator delete

// Recompute live-tree categories (objects/export values, VM instances+strings, UMG widgets).
void sampleDynamic(const pv::io::Objects* objects, const pv::ui::Screen* screen,
                   const pv::io::Instance* const* extraRoots = nullptr, int extraCount = 0);
// Track command/vertex buffers of a gfx frame (called by the CPU backend and Scope).
void trackGfxFrame(const pv::gfx::Frame& frame);

// Trace lines: "mem <t> <category> <cur>/<peak>" (bytes; counts as <category>.n).
void trace(double t, bool subcategories = true);
// Final trace plus process totals (Windows GetProcessMemoryInfo) and coverage percentage.
void finish(double t);
// Snapshot for tests/tools; returns bytes and items by category.
struct Snapshot {
    long long bytes[int(Cat::count)]{};
    long long peakBytes[int(Cat::count)]{};
    long long items[int(Cat::count)]{};
    long long peakItems[int(Cat::count)]{};
    long long heapLive = 0, heapPeak = 0;
    long long heapAdded = 0, heapRemoved = 0;
};
Snapshot snapshot();
// R081: main memory the console can still give to large blocks, -1 when unknown (always on the PC).
long long freeMain();
// R085: what is left of the heap of the application (newlib), -1 when unknown (always on the PC).
long long freeHeap();
// Tracking of tagged buffers; on by default on the PC and off on the console, where every
// operator delete paid for a lock and a table probe (R078).
void setTracking(bool on);
void reset();
// External-memory poll (e.g. Media Foundation decoder memory on PC) called before snapshots.
using ExternalPoll = void(*)();
void setExternalPoll(ExternalPoll poll);

} // namespace pv::memstat

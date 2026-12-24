#pragma once
#include <cstdint>

namespace pv {
constexpr int width = 960, height = 544, hz = 60;
constexpr unsigned max_steps = 4;
constexpr int samples = 120;

struct Input {
    int dx = 0, dy = 0; // -1, 0, 1
    bool pause = false, reset = false, back = false;
};

struct Timing {
    unsigned median = 0, p95 = 0, peak = 0;
};
struct VideoBuffer {
    std::uint32_t* base = nullptr;
    int pitch = 0, x = 0, y = 0;
    bool abgr = false;
};
struct Engine {
    int x = 340, y = 282;
    unsigned ticks = 0, dropped = 0, gaps = 0, phase = 0;
    unsigned frame_us[samples]{};
    int cursor = 0, filled = 0;
    int ram_mib = -1, cdram_mib = -1;
    Timing timing() const;
    bool paused = false;
    Input previous{};
    void advance(std::uint64_t elapsed_us, Input input);
};

enum class Layout { abgr, argb };
// A caller supplies at least height rows of pitch pixels each.
bool draw(const Engine& engine, std::uint32_t* pixels, int pitch, Layout layout, VideoBuffer* cache = nullptr);
}

#include "core/engine.hpp"
#include <algorithm>

namespace pv {
Timing Engine::timing() const {
    if (!filled) return {};
    unsigned sorted[samples];
    std::copy_n(frame_us, filled, sorted);
    std::sort(sorted, sorted + filled);
    return {(sorted[(filled-1)/2]+sorted[filled/2])/2,
            sorted[(95*filled-1)/100], sorted[filled-1]};
}

void Engine::advance(std::uint64_t elapsed_us, Input input) {
    if (input.reset && !previous.reset) {
        *this = Engine{};
        previous = input;
        return;
    }
    if (input.pause && !previous.pause) paused = !paused;
    previous = input;
    if (elapsed_us > 250000) {
        ++gaps; // Resume or breakpoint. Never replay a long interruption.
        phase = 0;
        return;
    }
    if (filled < samples) ++filled;
    frame_us[cursor] = static_cast<unsigned>(elapsed_us);
    cursor = (cursor + 1) % samples;
    if (paused) {
        phase = 0;
        return;
    }
    // Integer accumulator avoids rounding 1/60 s to 16 or 17 ms.
    phase += static_cast<unsigned>(elapsed_us) * hz;
    const unsigned due = phase / 1000000;
    phase %= 1000000;
    const unsigned count = std::min(due, max_steps);
    dropped += due - count;
    for (unsigned i = 0; i < count; ++i) {
        x = std::clamp(x + input.dx * 4, 62, 618);
        y = std::clamp(y + input.dy * 4, 138, 426);
        ++ticks;
    }
}
}

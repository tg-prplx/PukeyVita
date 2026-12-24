#pragma once
#include "core/engine.hpp"
#include <cstddef>

namespace pv {
struct Node {
    unsigned art = 0;
    char line[97]{}, labels[2][65]{};
    int target[2]{};
};
struct Script {
    Node nodes[10]{};
    int count = 0;
    bool parse(const char* body, std::size_t length);
    bool load(const char* path);
};
enum class Screen { menu, scene, probe, error, quit };
struct Player {
    Engine engine{};
    Script script{};
    Input last{};
    Screen screen = Screen::menu;
    int selected = 0, node = 0;
    unsigned revision = 1;
    void advance(std::uint64_t elapsed, Input input);
    void show(Screen next);
};
struct Surface {
    VideoBuffer probe{};
    unsigned revision = 0;
    std::uint32_t* pointer = nullptr;
    Layout layout{};
    int stride = 0;
};
bool render(const Player& app, std::uint32_t* dst, int pitch, Layout layout, Surface& surface);
}

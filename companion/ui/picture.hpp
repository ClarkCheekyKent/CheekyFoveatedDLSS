#pragma once
#include <cstdint>
#include <vector>

namespace cheeky::companion::ui {
// A square image in memory: premultiplied BGRA, top row first.
struct Picture {
    std::uint32_t size{};
    std::vector<std::uint32_t> pixels;
};
}

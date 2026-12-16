#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

namespace cheeky::companion::ui {
inline constexpr int wear_size = 384;
// One seamless tile of wear, always the same: fine grain, worn patches of
// specks, a few larger chips and hairline cracks.
inline std::vector<std::uint8_t> wear_tile() {
    constexpr int size = wear_size;
    std::mt19937 random(1977);
    const auto unit = [&] { return (random() >> 8) / 16777216.F; };
    // Smooth noise on a wrapping grid, 0 to 1: where the print is worn most.
    constexpr int cells = 8;
    float grid[cells][cells];
    for (auto& row : grid) for (auto& cell : row) cell = unit();
    const auto worn = [&](int x, int y) {
        const float gx = x * static_cast<float>(cells) / size, gy = y * static_cast<float>(cells) / size;
        const int x0 = static_cast<int>(gx), y0 = static_cast<int>(gy), x1 = (x0 + 1) % cells, y1 = (y0 + 1) % cells;
        const auto ease = [](float v) { return v * v * (3 - 2 * v); };
        const float fx = ease(gx - x0), fy = ease(gy - y0);
        return std::lerp(std::lerp(grid[y0][x0], grid[y0][x1], fx), std::lerp(grid[y1][x0], grid[y1][x1], fx), fy);
    };
    std::vector<float> ink(size * size);
    const auto put = [&](int x, int y, float value) { auto& p = ink[((y % size + size) % size) * size + (x % size + size) % size]; p = std::max(p, value); };
    for (int y = 0; y < size; ++y) for (int x = 0; x < size; ++x) {
        const float wear = worn(x, y);
        put(x, y, unit() * .16F);
        if (unit() < .004F + .05F * wear * wear * wear) put(x, y, .35F + unit() * .5F);
    }
    for (int i = 0; i < 70; ++i) { // Chips
        const int x = static_cast<int>(unit() * size), y = static_cast<int>(unit() * size), r = 1 + static_cast<int>(unit() * 2.4F);
        if (worn(x, y) < .45F) continue;
        for (int dy = -r; dy <= r; ++dy) for (int dx = -r; dx <= r; ++dx) if (dx * dx + dy * dy <= r * r - unit() * r) put(x + dx, y + dy, .85F);
    }
    for (int i = 0; i < 9; ++i) { // Cracks
        float x = unit() * size, y = unit() * size, angle = unit() * 6.28F;
        for (int step = 0, steps = 40 + static_cast<int>(unit() * 90); step < steps; ++step) {
            angle += (unit() - .5F) * .7F;
            x += std::cos(angle); y += std::sin(angle);
            if (unit() > .18F) put(static_cast<int>(std::floor(x)), static_cast<int>(std::floor(y)), .6F);
        }
    }
    std::vector<std::uint8_t> coverage(ink.size());
    for (std::size_t i = 0; i < ink.size(); ++i) coverage[i] = static_cast<std::uint8_t>(std::min(ink[i], 1.F) * 255);
    return coverage;
}
}

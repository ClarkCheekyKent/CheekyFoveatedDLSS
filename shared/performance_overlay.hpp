#pragma once
#include <cstdint>

// The runtime's side of the in-headset performance overlay. The OpenXR layer
// times the game's frames, draws the card and submits it; the runtime supplies
// the settings and the load of the PC.
enum class PerformanceOverlayMode : std::uint32_t { off, compact, full };
inline constexpr float performance_overlay_min_size = 12, performance_overlay_max_size = 45, // Degrees wide.
    performance_overlay_max_side = 35, performance_overlay_max_height = 30;                  // Degrees from straight ahead.

// Settings only: cheap enough for the frame thread.
struct CheekyPerformanceOverlayOptionsV1 {
    std::uint32_t abi{1}, size{sizeof(CheekyPerformanceOverlayOptionsV1)};
    std::uint32_t mode{};
    float degrees{22}, height{-22}, side{};
};
using CheekyPerformanceOverlayOptionsFn = bool(__cdecl*)(CheekyPerformanceOverlayOptionsV1*);

// Takes the runtime's lock, so never call it while holding the layer's.
struct CheekyPerformanceOverlayLoadV1 {
    std::uint32_t abi{1}, size{sizeof(CheekyPerformanceOverlayLoadV1)};
    std::uint32_t cpu_valid{}, gpu_valid{};
    double cpu_total{}, cpu_busiest_core{}, gpu_busy{}; // Percent.
    std::uint64_t vram_used{}, vram_budget{};           // Bytes; 0: unknown.
};
using CheekyPerformanceOverlayLoadFn = bool(__cdecl*)(CheekyPerformanceOverlayLoadV1*);

// Whether DLSS 5 is really processing the picture, not just switched on:
// runtime export CheekyNR_GetRunStateV1. Takes the runtime's lock, as above.
enum class Dlss5RunState : std::uint32_t { off, waiting, running };
using CheekyNrRunStateFn = std::uint32_t(__cdecl*)();

#pragma once
#include <cstddef>
#include <cstdint>

// The runtime's side of the in-headset performance overlay. The OpenXR layer
// times the game's frames, draws the card and submits it; the runtime supplies
// the settings and the load of the PC.
enum class PerformanceOverlayMode : std::uint32_t { off, compact, detailed, full };
inline constexpr float performance_overlay_min_size = 12, performance_overlay_max_size = 45, // Degrees wide.
    performance_overlay_max_side = 35, performance_overlay_max_height = 30;                  // Degrees from straight ahead.

// Settings only: cheap enough for the frame thread.
struct CheekyPerformanceOverlayOptionsV1 {
    std::uint32_t abi{1}, size{sizeof(CheekyPerformanceOverlayOptionsV1)};
    std::uint32_t mode{};
    float degrees{22}, height{-22}, side{};
    std::uint32_t watched{}; // A companion is showing these numbers, even with mode off. Later field.
};
inline constexpr std::size_t performance_overlay_first_options_size = offsetof(CheekyPerformanceOverlayOptionsV1, watched);
using CheekyPerformanceOverlayOptionsFn = bool(__cdecl*)(CheekyPerformanceOverlayOptionsV1*);

// Takes the runtime's lock, so never call it while holding the layer's.
struct CheekyPerformanceOverlayLoadV1 {
    std::uint32_t abi{1}, size{sizeof(CheekyPerformanceOverlayLoadV1)};
    std::uint32_t cpu_valid{}, gpu_valid{};
    double cpu_total{}, cpu_busiest_core{}, gpu_busy{}; // Percent.
    std::uint64_t vram_used{}, vram_budget{};           // The game's, in bytes; 0: unknown.
    // Later fields. The runtime fills as many as the caller's size has room for.
    std::uint64_t vram_total_used{}, vram_capacity{};   // Every program's use, and the graphics card's own memory.
    double gpu_3d{}, gpu_graphics{}, gpu_compute{}, gpu_flow{}, gpu_encode{}, gpu_copy{}; // Percent, by kind of engine.
    // GPU time of one DLSS-SR call by the game, in ms; 0: not used or not measured.
    std::uint64_t sr_calls{};                           // So far. Does not grow: the game is not using DLSS-SR.
    std::uint32_t sr_foveated{}, nr_foveated{};
    double sr_focus_ms{}, sr_periphery_ms{};            // Without foveation, focus is the whole view.
    double sr_periphery_view_ms{};                      // The game's own call for a quad view's wide picture.
    double nr_ms{};                                     // DLSS 5 in the same call; not for the layer's Universal DLSS 5.
    double gpu_game_3d{}, gpu_game_graphics{};          // The game's own part of gpu_3d and gpu_graphics.
};
inline constexpr std::size_t performance_overlay_first_load_size = offsetof(CheekyPerformanceOverlayLoadV1, vram_total_used);
using CheekyPerformanceOverlayLoadFn = bool(__cdecl*)(CheekyPerformanceOverlayLoadV1*);
// The layer's numbers for a companion: one JSON object, see performance_numbers.hpp.
using CheekyPerformancePublishFn = void(__cdecl*)(const char* json, std::size_t length);

// Whether DLSS 5 is really processing the picture, not just switched on:
// runtime export CheekyNR_GetRunStateV1. Takes the runtime's lock, as above.
enum class Dlss5RunState : std::uint32_t { off, waiting, running };
using CheekyNrRunStateFn = std::uint32_t(__cdecl*)();

#pragma once
// What the performance overlay shows, in the headset and in the companion. The
// layer gathers it and, while a companion is watching, hands it to the runtime
// as JSON for the next status.
#include "performance_overlay.hpp"
#include <cstdio>
#include <string>
#include <vector>

namespace cheeky::performance_card {
enum class RunState { off, waiting, running };
// GPU time per game frame for both eyes, in ms. `split`: focus and periphery
// were measured apart; what is left of the total is preparation and flow.
struct Pass {
    std::wstring name;
    double total{}, focus{}, periphery{}, flow{}; // flow: the optical flow in the total.
    bool split{}, focus_only{}; // focus_only: the periphery is left as it is.
};
struct Numbers {
    double game_fps{}, headset_fps{};  // headset_fps is 0 without frame generation.
    double frame_ms{}, low_fps{};      // Average frame time, and the slowest 1% of frames as a rate.
    double budget_ms{};                // Time the headset gives each game frame; 0: unknown.
    double missed{-1};                 // Percent of frames that took longer; -1: unknown.
    std::vector<float> frames;         // Recent frame times in ms, oldest first.
    double cpu_ms{};                   // CPU time of the game's busiest frame thread; 0: unknown.
    CheekyPerformanceOverlayLoadV1 load;
    Dlss5RunState dlss5{};
    RunState frame_gen{};
    bool fg_optiflow_fallback{};       // Status label on the headset card.
    std::vector<Pass> passes;          // Only those in use.
};
inline constexpr std::size_t shown_frames = 150;
// A frame counts as late when it clearly missed its refresh, not for jitter.
inline constexpr double late = 1.3;
// How long the GPU worked on one game frame, for whichever program.
inline double gpu_time(const Numbers& n) { return n.load.gpu_valid ? n.frame_ms * n.load.gpu_busy / 100 : 0; }

inline std::string to_json(const Numbers& n) {
    std::string out;
    const auto add = [&](const char* pattern, auto... values) {
        char text[512]{};
        if (const int length = _snprintf_s(text, sizeof(text), _TRUNCATE, pattern, values...); length > 0) out.append(text, static_cast<std::size_t>(length));
    };
    const auto& load = n.load;
    add("{\"game_fps\":%.2f,\"headset_fps\":%.2f,\"frame_ms\":%.3f,\"low_fps\":%.2f,\"budget_ms\":%.3f,\"missed\":%.2f,\"cpu_ms\":%.3f,\"dlss5\":%u,\"frame_gen\":%u",
        n.game_fps, n.headset_fps, n.frame_ms, n.low_fps, n.budget_ms, n.missed, n.cpu_ms, static_cast<unsigned>(n.dlss5), static_cast<unsigned>(n.frame_gen));
    add(",\"cpu_valid\":%u,\"gpu_valid\":%u,\"cpu_total\":%.1f,\"cpu_busiest_core\":%.1f,\"gpu_busy\":%.1f", load.cpu_valid, load.gpu_valid, load.cpu_total, load.cpu_busiest_core, load.gpu_busy);
    add(",\"vram_used\":%llu,\"vram_total_used\":%llu,\"vram_capacity\":%llu", static_cast<unsigned long long>(load.vram_used),
        static_cast<unsigned long long>(load.vram_total_used), static_cast<unsigned long long>(load.vram_capacity));
    add(",\"gpu_3d\":%.1f,\"gpu_graphics\":%.1f,\"gpu_compute\":%.1f,\"gpu_flow\":%.1f,\"gpu_encode\":%.1f,\"gpu_copy\":%.1f",
        load.gpu_3d, load.gpu_graphics, load.gpu_compute, load.gpu_flow, load.gpu_encode, load.gpu_copy);
    out += ",\"passes\":[";
    for (const auto& pass : n.passes) {
        if (&pass != &n.passes.front()) out += ',';
        out += "{\"name\":\"";
        for (const auto c : pass.name) if (c >= L' ' && c < 127 && c != L'"' && c != L'\\') out += static_cast<char>(c);
        add("\",\"total\":%.3f,\"focus\":%.3f,\"periphery\":%.3f,\"split\":%u,\"focus_only\":%u}", pass.total, pass.focus, pass.periphery, pass.split ? 1U : 0U, pass.focus_only ? 1U : 0U);
    }
    out += "],\"frames\":[";
    for (std::size_t i = 0; i < n.frames.size(); ++i) add(i ? ",%.1f" : "%.1f", n.frames[i]);
    return out + "]}";
}
}

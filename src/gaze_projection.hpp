#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace cheeky::foveated_dlss {
struct GazeProjection {
    // Signed view-space tangents, independent of left/right handed depth.
    float left{}, right{}, up{}, down{};
    bool valid{};
};

// Camera position and right vector from Streamline constants, in engine units.
// Used only to tell the two eyes' cameras apart; never for gaze projection.
struct GazeCameraPose {
    float position[3]{};
    float right[3]{};
    bool valid{};
};

inline GazeCameraPose gaze_camera_pose(const float position[3], const float right[3]) {
    GazeCameraPose pose{};
    for (unsigned i = 0; i < 3; ++i) {
        if (!std::isfinite(position[i]) || !std::isfinite(right[i])) return {};
        pose.position[i] = position[i];
        pose.right[i] = right[i];
    }
    pose.valid = right[0] != 0.F || right[1] != 0.F || right[2] != 0.F;
    return pose;
}

inline bool projection_forward_center(const GazeProjection& p, float& u, float& v) {
    if (!p.valid || !std::isfinite(p.left) || !std::isfinite(p.right) ||
        !std::isfinite(p.up) || !std::isfinite(p.down) ||
        p.left >= 0.F || p.right <= 0.F || p.down >= 0.F || p.up <= 0.F) return false;
    u = -p.left / (p.right - p.left);
    v = p.up / (p.up - p.down);
    return std::isfinite(u) && std::isfinite(v);
}

inline GazeProjection gaze_projection_from_matrix(const float* m) {
    for (unsigned i = 0; i < 16; ++i) if (!std::isfinite(m[i])) return {};
    // Streamline uses row vectors and row-major, unjittered matrices.
    // Accept only conventional perspective projections, not arbitrary transforms.
    for (const auto i : {1, 2, 3, 4, 6, 7, 12, 13, 15})
        if (std::abs(m[i]) > 0.0001F) return {};
    if (m[0] <= 0 || m[5] <= 0 || std::abs(std::abs(m[11]) - 1.F) > 0.0001F) return {};
    const float sign = m[11];
    GazeProjection result{(-1.F - m[8] * sign) / m[0],
        (1.F - m[8] * sign) / m[0], (1.F - m[9] * sign) / m[5],
        (-1.F - m[9] * sign) / m[5], true};
    result.valid = result.left < 0 && result.right > 0 && result.down < 0 && result.up > 0 &&
        std::isfinite(result.left) && std::isfinite(result.right) &&
        std::isfinite(result.up) && std::isfinite(result.down);
    return result;
}

inline bool gaze_projection_matches(const GazeProjection& a, const GazeProjection& b) {
    if (!a.valid || !b.valid) return false;
    const auto close = [](float x, float y) {
        return std::isfinite(x) && std::isfinite(y) &&
            std::abs(x - y) <= 0.001F * (1.F + (std::max)(std::abs(x), std::abs(y)));
    };
    return close(a.left, b.left) && close(a.right, b.right) &&
        close(a.up, b.up) && close(a.down, b.down);
}

struct GazeProjectionMatch { unsigned count{}; unsigned index{UINT32_MAX}; };
inline GazeProjectionMatch match_gaze_projection_eyes(const GazeProjection& camera,
    const std::array<GazeProjection, 2>& eyes) {
    GazeProjectionMatch result{};
    if (!eyes[0].valid || !eyes[1].valid) return result;
    for (unsigned i = 0; i < 2; ++i) if (gaze_projection_matches(camera, eyes[i])) {
        ++result.count; result.index = i;
    }
    return result;
}

class GazeProjectionCache {
    struct Entry { std::uint32_t viewport; std::uintptr_t frame; std::uint64_t time;
        GazeProjection projection; GazeCameraPose pose; };
    std::vector<Entry> entries_;
    const Entry* entry(std::uint32_t viewport, std::uintptr_t frame, std::uint64_t now) const {
        for (const auto& e : entries_)
            if (frame && e.viewport == viewport && e.frame == frame && now >= e.time && now - e.time <= 100)
                return &e;
        return nullptr;
    }
public:
    void record(std::uint32_t viewport, std::uintptr_t frame, std::uint64_t now, GazeProjection projection,
        GazeCameraPose pose = {}) {
        std::erase_if(entries_, [=](const auto& e) { return e.viewport == viewport; });
        if (entries_.size() >= 32) entries_.erase(entries_.begin());
        entries_.push_back({viewport, frame, now, projection, pose});
    }
    GazeProjection find(std::uint32_t viewport, std::uintptr_t frame, std::uint64_t now) const {
        const auto* e = entry(viewport, frame, now);
        return e ? e->projection : GazeProjection{};
    }
    GazeCameraPose find_pose(std::uint32_t viewport, std::uintptr_t frame, std::uint64_t now) const {
        const auto* e = entry(viewport, frame, now);
        return e ? e->pose : GazeCameraPose{};
    }
    void forget(std::uint32_t viewport) {
        std::erase_if(entries_, [=](const auto& e) { return e.viewport == viewport; });
    }
};

struct GazeProjectionContext {
    std::uint64_t view{}; GazeProjection projection{};
    std::uintptr_t frame{}; GazeCameraPose pose{};
};
inline thread_local GazeProjectionContext active_gaze_projection{};
class ScopedGazeProjection {
    GazeProjectionContext previous_;
public:
    ScopedGazeProjection(std::uint64_t view, GazeProjection projection,
        std::uintptr_t frame = 0, GazeCameraPose pose = {}) : previous_(active_gaze_projection) {
        active_gaze_projection = {view, projection, frame, pose};
    }
    ~ScopedGazeProjection() { active_gaze_projection = previous_; }
    ScopedGazeProjection(const ScopedGazeProjection&) = delete;
    ScopedGazeProjection& operator=(const ScopedGazeProjection&) = delete;
};
} // namespace cheeky::foveated_dlss

#pragma once
#include "cheeky_nr_universal.hpp"
#include <algorithm>
#include <cmath>

namespace cheeky {
struct NrWarpAxis {
    float start{}, end{}, work_start{}, floor_density{};
    float near_transition{}, far_transition{}, density_scale{1.f}, far_floor_density{-1.f};
};

inline NrWarpAxis nr_distance_axis(float origin, float extent, float focus, float work, float gaze, float strength, bool native_focus = false) {
    const float start = std::clamp(gaze - origin - .5f * focus, 0.f, extent - focus);
    const float end = start + focus;
    const float unscaled = nr_warp_working_extent(focus, extent, strength);
    const float near_work = start * nr_warp_band_density(strength);
    const float far_span = std::max(0.f, extent - end);
    // At native focus scale, give the core exact 1:1 texel centers. Absorb
    // the subpixel phase correction in the two peripheral bands separately.
    if (native_focus && focus > 0.f) {
        const float snapped = origin + start + std::round(near_work - origin - start);
        const float right_work = work - focus - snapped;
        const auto edge_density = [](float span, float pixels) {
            if (span <= .0001f) return std::abs(pixels) <= .0001f ? 1.f : -1.f;
            return 2.f * pixels / span - 1.f;
        };
        const float near_density = edge_density(start, snapped);
        const float far_density = edge_density(far_span, right_work);
        if (near_density >= .05f && near_density <= 1.f && far_density >= .05f && far_density <= 1.f) {
            return {origin + start, origin + end, snapped, near_density,
                start, far_span, 1.f, far_density};
        }
    }
    return {origin + start, origin + end, near_work, nr_warp_edge_density(strength),
        start, far_span, work / unscaled};
}

inline constexpr char nr_warp_shader[] = R"(
struct Axis {
    float start, end, workStart, floorDensity;
    float nearTransition, farTransition, densityScale, farFloorDensity;
};
// Integral of a density that starts at 1 and falls to floorDensity
// through a smoothstep, then stays constant through the periphery.
float compressed(float distance, float transition, float floorDensity) {
    if (distance >= transition)
        return floorDensity * distance + (1 - floorDensity) * 0.5 * transition;
    float t = distance / transition;
    return floorDensity * distance + (1 - floorDensity) * distance * (1 - t * t * (1 - 0.5 * t));
}

float expanded(float distance, float transition, float floorDensity) {
    if (floorDensity == 1) return distance;
    float threshold = (1 + floorDensity) * 0.5 * transition;
    if (distance >= threshold)
        return transition + (distance - threshold) / floorDensity;
    float low = 0;
    float high = transition;
    [loop]
    for (uint step = 0; step < 16; ++step) {
        float mid = (low + high) * 0.5;
        if (compressed(mid, transition, floorDensity) < distance)
            low = mid;
        else
            high = mid;
    }
    return (low + high) * 0.5;
}

float farDensity(Axis axis) {
    return axis.farFloorDensity < 0 ? axis.floorDensity : axis.farFloorDensity;
}

float forward(float full, Axis axis) {
    if (full < axis.start)
        return (axis.workStart - compressed(axis.start - full, axis.nearTransition, axis.floorDensity)) * axis.densityScale;
    if (full > axis.end)
        return (axis.workStart + axis.end - axis.start + compressed(full - axis.end, axis.farTransition, farDensity(axis))) * axis.densityScale;
    return (axis.workStart + full - axis.start) * axis.densityScale;
}

float inverse(float work, Axis axis) {
    float relative = work / axis.densityScale - axis.workStart;
    float core = axis.end - axis.start;
    if (relative < 0)
        return axis.start - expanded(-relative, axis.nearTransition, axis.floorDensity);
    if (relative > core)
        return axis.end + expanded(relative - core, axis.farTransition, farDensity(axis));
    return axis.start + relative;
}

// Match color's subpixel sample on smooth motion fields. A large jump from
// the nearest vector usually indicates a different surface, so keep the
// nearest surface's motion rather than blending across a disocclusion.
float2 warpMotion(Texture2D<float2> field, float2 position, int2 low, int2 high, float2 pixelScale) {
    const float2 center = field.Load(int3(clamp(int2(floor(position)), low, high), 0));
    if (any(!isfinite(center)) || any(abs(center) >= 1e15)) return center;
    const float2 texel = position - .5;
    const int2 first = int2(floor(texel));
    const float2 fraction = frac(texel);
    const float tolerance = 1 + .03 * length(center * pixelScale);
    float2 sum = 0;
    float weight = 0;
    [unroll] for (int y = 0; y < 2; ++y) {
        [unroll] for (int x = 0; x < 2; ++x) {
            const float2 sampled = field.Load(int3(clamp(first + int2(x,y), low, high),0));
            if (any(!isfinite(sampled)) || any(abs(sampled) >= 1e15)) continue;
            const float2 w = lerp(1 - fraction, fraction, float2(x,y));
            const float difference = length((sampled - center) * pixelScale);
            const float accepted = w.x * w.y * (1 - smoothstep(tolerance, 3 * tolerance, difference));
            sum += sampled * accepted;
            weight += accepted;
        }
    }
    return weight > 0 ? sum / weight : center;
}
)";
}

#pragma once

#include <openxr/openxr.h>
#include "../shared/fov_crop_settings.hpp"

namespace cheeky::fov_crop {

inline bool valid(const XrFovf& fov) {
    constexpr float half_pi = 1.57079632679F;
    return fov.angleLeft > -half_pi && fov.angleRight < half_pi && fov.angleLeft < fov.angleRight &&
        fov.angleDown > -half_pi && fov.angleUp < half_pi && fov.angleDown < fov.angleUp;
}

// Pixel positions are linear in the tangent plane of a perspective view.
// Bounds may extend past [0, 1] to reconstruct the original view from a crop.
inline XrFovf sub_fov(const XrFovf& fov, const Bounds& region) {
    const float left = std::tan(fov.angleLeft), right = std::tan(fov.angleRight);
    const float top = std::tan(fov.angleUp), bottom = std::tan(fov.angleDown);
    const auto angle = [](float from, float to, float position) { return std::atan(from + (to - from) * position); };
    return {angle(left, right, region.left), angle(left, right, region.right),
        angle(top, bottom, region.top), angle(top, bottom, region.bottom)};
}

inline XrFovf full_fov(const XrFovf& fov, const Bounds& region) {
    if (region == Bounds{}) return fov;
    return sub_fov(fov, {-region.left / region.width(), -region.top / region.height(),
        (1 - region.left) / region.width(), (1 - region.top) / region.height()});
}

inline std::uint32_t dimension(std::uint32_t pixels, float retained) {
    return pixels ? std::max(1U, static_cast<std::uint32_t>(std::round(double(pixels) * retained))) : 0;
}

inline bool enabled(const Settings& settings) { return bounds(settings, 0) != Bounds{}; }

inline void locate(const Settings& settings, XrView* views) {
    if (!enabled(settings) || !valid(views[0].fov) || !valid(views[1].fov)) return;
    for (unsigned eye = 0; eye < 2; ++eye) views[eye].fov = sub_fov(views[eye].fov, bounds(settings, eye));
}

inline void recommend(const Settings& settings, XrViewConfigurationView* views) {
    if (!enabled(settings)) return;
    const auto region = bounds(settings, 0); // Mirroring the horizontal edges preserves the retained span.
    for (unsigned eye = 0; eye < 2; ++eye) {
        views[eye].recommendedImageRectWidth = dimension(views[eye].recommendedImageRectWidth, region.width());
        views[eye].recommendedImageRectHeight = dimension(views[eye].recommendedImageRectHeight, region.height());
    }
}

}

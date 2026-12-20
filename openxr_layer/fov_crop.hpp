#pragma once

#include <openxr/openxr.h>
#include "../shared/fov_crop_settings.hpp"
#include <array>
#include <optional>
#include <vector>

namespace cheeky::fov_crop {

inline bool valid(const XrFovf& fov) {
    const auto angle_ok = [](float angle) { return std::abs(angle) < 1.57079632679F; };
    return angle_ok(fov.angleLeft) && angle_ok(fov.angleRight) && angle_ok(fov.angleDown) && angle_ok(fov.angleUp) &&
        fov.angleLeft != fov.angleRight && fov.angleDown != fov.angleUp;
}

// Pixel positions are linear in the tangent plane of a perspective view.
// A reversed OpenXR axis flips the image. Keep the crop on the same physical edge.
inline XrFovf sub_fov(const XrFovf& fov, Bounds region) {
    if (fov.angleLeft > fov.angleRight) { const auto left = region.left; region.left = 1 - region.right; region.right = 1 - left; }
    if (fov.angleUp < fov.angleDown) { const auto top = region.top; region.top = 1 - region.bottom; region.bottom = 1 - top; }
    const auto angle = [](float from, float to, float position) {
        if (position == 0) return from;
        if (position == 1) return to;
        return std::atan(std::lerp(std::tan(from), std::tan(to), position));
    };
    return {angle(fov.angleLeft, fov.angleRight, region.left), angle(fov.angleLeft, fov.angleRight, region.right),
        angle(fov.angleUp, fov.angleDown, region.top), angle(fov.angleUp, fov.angleDown, region.bottom)};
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
        for (auto* extension = static_cast<XrBaseOutStructure*>(views[eye].next); extension; extension = extension->next) {
            if (extension->type != XR_TYPE_VIEW_CONFIGURATION_VIEW_FOV_EPIC) continue;
            auto& optics = *reinterpret_cast<XrViewConfigurationViewFovEPIC*>(extension);
            if (valid(optics.recommendedFov)) optics.recommendedFov = sub_fov(optics.recommendedFov, bounds(settings, eye));
        }
    }
}

struct Placement {
    XrFovf fov;
    XrExtent2Di full;
    XrOffset2Di offset;
};

// Match the angular span of the submitted image. Copy each source pixel once
// into the corresponding part of the (integer-sized) full eye texture.
inline std::optional<Placement> placement(XrFovf full, const XrFovf& rendered, XrExtent2Di size) {
    if (!valid(full) || !valid(rendered) || size.width < 1 || size.height < 1) return {};
    if ((full.angleLeft > full.angleRight) != (rendered.angleLeft > rendered.angleRight) ||
        (full.angleUp < full.angleDown) != (rendered.angleUp < rendered.angleDown)) return {};
    const auto map = [](float start, float end, float angle) {
        return (std::tan(double(angle)) - std::tan(double(start))) / (std::tan(double(end)) - std::tan(double(start)));
    };
    const auto left = map(full.angleLeft, full.angleRight, rendered.angleLeft);
    const auto right = map(full.angleLeft, full.angleRight, rendered.angleRight);
    const auto top = map(full.angleUp, full.angleDown, rendered.angleUp);
    const auto bottom = map(full.angleUp, full.angleDown, rendered.angleDown);
    constexpr double precision = .001;
    if (left < -precision || top < -precision || right > 1 + precision || bottom > 1 + precision ||
        right - left < minimum_retained - precision || bottom - top < minimum_retained - precision) return {};
    const auto width = std::round(size.width / (right - left));
    const auto height = std::round(size.height / (bottom - top));
    if (width < size.width || height < size.height || width > INT32_MAX || height > INT32_MAX) return {};
    return Placement{full, {int(width), int(height)},
        {std::clamp(int(std::round(left * width)), 0, int(width) - size.width),
         std::clamp(int(std::round(top * height)), 0, int(height) - size.height)}};
}

}

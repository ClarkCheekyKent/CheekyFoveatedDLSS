#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace cheeky::fov_crop {

inline constexpr float minimum_retained = .20F;

enum class PreviewStatus : std::uint32_t { waiting, available, incompatible, layer_limit, upload_failed };
using GetPreviewStatusV1 = PreviewStatus(__cdecl*)();

struct Settings {
    bool advanced{}, preview{};
    float horizontal{1}, vertical{1}, up{1}, down{1}, outer{1}, inner{1};
};

struct Bounds {
    float left{}, top{}, right{1}, bottom{1};
    bool operator==(const Bounds&) const = default;
    float width() const { return right - left; }
    float height() const { return bottom - top; }
};

inline Bounds bounds(const Settings& settings, unsigned eye) {
    const auto trim = [](float retained) {
        return std::isfinite(retained) ? (1 - std::clamp(retained, minimum_retained, 1.F)) * .5F : 0.F;
    };
    if (!settings.advanced) {
        const auto x = trim(settings.horizontal), y = trim(settings.vertical);
        return {x, y, 1 - x, 1 - y};
    }
    const auto inner = trim(settings.inner), outer = trim(settings.outer);
    return {eye == 0 ? outer : inner, trim(settings.up), 1 - (eye == 0 ? inner : outer), 1 - trim(settings.down)};
}

struct PreviewV1 {
    std::uint32_t size{sizeof(PreviewV1)};
    Settings settings;
};
using GetPreviewV1 = bool(__cdecl*)(PreviewV1*);

}

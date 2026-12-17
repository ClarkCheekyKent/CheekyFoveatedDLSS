#include "dlss_nr_contract.hpp"

#include <algorithm>
#include <cmath>

namespace cheeky::foveated_dlss {

DlssNrAxis dlss_nr_aligned_axis(const std::uint32_t base,
    const std::uint32_t extent, const std::uint32_t capacity) noexcept {
    const auto size = static_cast<std::uint32_t>((std::min)(
        static_cast<std::uint64_t>(capacity),
        (static_cast<std::uint64_t>(extent) + 7U) / 8U * 8U));
    return {(std::min)(base - base % 8U, capacity - size), size};
}

bool dlss_nr_motion_offset(const DlssNrHistory& previous,
    const DlssNrHistory& current, float& x, float& y) noexcept {
    x = y = 0.0F;
    if (previous.width != current.width || previous.height != current.height ||
        previous.output_width != current.output_width ||
        previous.output_height != current.output_height ||
        previous.working_width != current.working_width ||
        previous.working_height != current.working_height ||
        previous.scale_x != current.scale_x || previous.scale_y != current.scale_y ||
        current.width == 0U || current.height == 0U) return false;
    const auto dx = static_cast<double>(current.x) - previous.x;
    const auto dy = static_cast<double>(current.y) - previous.y;
    // There is no reusable overlap after a jump larger than the region.
    if (std::abs(dx) >= current.width || std::abs(dy) >= current.height) return false;
    if (dx == 0.0 && dy == 0.0) return true;
    if (!std::isfinite(current.scale_x) || !std::isfinite(current.scale_y) ||
        !std::isfinite(previous.scale_x) || !std::isfinite(previous.scale_y)) return false;
    x = static_cast<float>(dx / current.width);
    y = static_cast<float>(dy / current.height);
    return std::isfinite(x) && std::isfinite(y);
}

std::uint64_t dlss_nr_history_signature(
    std::uint64_t signature,
    const DlssNrHistoryGeometry& g
) noexcept {
    const auto moving = [&g](const std::uint32_t value) noexcept {
        return g.color_is_region ? 0U : value;
    };
    // Guides can change resolution/origin while the working texture stays the
    // same size (e.g. output-resolution motion with dynamic display sizing).
    for (const auto dimension : {moving(g.input_width), moving(g.input_height),
            g.output_width, g.output_height, g.processing_width, g.processing_height,
            moving(g.depth_width), moving(g.depth_height), moving(g.motion_width), moving(g.motion_height),
            g.color_base_x, g.color_base_y, g.depth_base_x, g.depth_base_y,
            g.motion_base_x, g.motion_base_y}) {
        signature ^= dimension;
        signature *= 1099511628211ULL;
    }
    signature ^= g.motion_vectors_jittered ? 1U : 0U;
    for (const auto dimension : {g.motion_full_width, g.motion_full_height,
            g.depth_full_width, g.depth_full_height, moving(g.motion_copy_x),
            moving(g.motion_copy_y), moving(g.depth_copy_x), moving(g.depth_copy_y)}) {
        signature *= 1099511628211ULL;
        signature ^= dimension;
    }
    return signature;
}

DlssNrResourceBase dlss_nr_resource_base(
    const std::uint32_t local_x,
    const std::uint32_t local_y,
    const std::uint32_t color_base_x,
    const std::uint32_t color_base_y,
    const bool color_is_region
) noexcept {
    return color_is_region
        ? DlssNrResourceBase{0U, 0U}
        : DlssNrResourceBase{
            color_base_x + local_x,
            color_base_y + local_y,
        };
}

FoveationParameters dlss_nr_foveation_parameters(
    const Settings& settings,
    const FoveationGeometry* const shared_sr_crop,
    const std::uint32_t render_width,
    const std::uint32_t render_height
) noexcept {
    const auto center = shared_sr_crop
        ? foveation_center_from_geometry(*shared_sr_crop, render_width, render_height) : FoveationCenter{};
    return dlss_nr_foveation_parameters(settings,
        shared_sr_crop && render_width && render_height ? &center : nullptr);
}

FoveationParameters dlss_nr_foveation_parameters(
    const Settings& settings, const FoveationCenter* center) noexcept {
    FoveationParameters parameters{
        settings.nr_use_sr_foveation ? settings.width : settings.nr_width,
        settings.nr_use_sr_foveation ? settings.height : settings.nr_height,
        0.0F,
        0.0F,
        settings.nr_use_sr_foveation ? settings.roundness : settings.nr_roundness,
        settings.nr_use_sr_foveation
            ? settings.transition_width : settings.nr_transition_width,
    };
    // Offsets are fractions of the space left around a crop, not absolute
    // centers. Convert through the SR center so changing NR size cannot move it.
    float center_x = settings.x_offset * (1.0F - settings.width);
    float center_y = settings.height_offset * (1.0F - settings.height);
    if (center != nullptr) {
        center_x = 2.0F * center->u - 1.0F;
        center_y = 2.0F * center->v - 1.0F;
    }
    parameters.x_offset = parameters.width < 1.0F
        ? std::clamp(center_x / (1.0F - parameters.width), -1.0F, 1.0F) : 0.0F;
    parameters.y_offset = parameters.height < 1.0F
        ? std::clamp(center_y / (1.0F - parameters.height), -1.0F, 1.0F) : 0.0F;
    return parameters;
}

[[nodiscard]] NrRegion calculate_region(
    const Settings& settings,
    const std::uint32_t width,
    const std::uint32_t height,
    const FoveationGeometry* const shared_sr_crop,
    const std::uint32_t render_width,
    const std::uint32_t render_height,
    const FoveationCenter* center,
    const bool allow_game_warp
) noexcept {
    if (allow_game_warp && nr_game_warp(settings) && width && height) {
        const auto& warp = settings.nr_layout;
        const auto coverage = nr_warp_coverage(warp.core, warp.warp_distance);
        const auto foveation_center = center ? *center
            : shared_sr_crop && render_width && render_height
                ? foveation_center_from_geometry(*shared_sr_crop, render_width, render_height)
                : FoveationCenter{.5f + .5f * settings.x_offset * (1.f - settings.width),
                                  .5f + .5f * settings.height_offset * (1.f - settings.height), 1};
        NrRegion region;
        region.warp = true;
        region.shape_width = region.shape_height = warp.core;
        region.transition = warp.warp_feather;
        const auto axis = [&](unsigned full, float gaze, unsigned& base, unsigned& extent, unsigned& work) {
            extent = std::max(1u, unsigned(std::round(coverage * full)));
            const float focus = std::min(float(extent), std::round(warp.core * full));
            const float gaze_pixel = (std::isfinite(gaze) ? std::clamp(gaze, 0.f, 1.f) : .5f) * full;
            base = unsigned(std::clamp(std::round(gaze_pixel - extent * .5f), 0.f, float(full - extent)));
            work = scaled_extent(unsigned(std::round(nr_warp_working_extent(focus, float(extent), warp.warp_strength))),
                                 settings.nr_working_scale);
            return nr_distance_axis(0, float(extent), focus, float(work), gaze_pixel - base, warp.warp_strength, settings.nr_working_scale >= 1.f);
        };
        region.warp_x = axis(width, foveation_center.u, region.base_x, region.width, region.warp_width);
        region.warp_y = axis(height, foveation_center.v, region.base_y, region.height, region.warp_height);
        return region;
    }
    if (!settings.nr_foveated) {
        return {0U, 0U, width, height, 1.0F, 1.0F, 0.0F, 0.0F};
    }
    const auto parameters = center ? dlss_nr_foveation_parameters(settings, center)
        : dlss_nr_foveation_parameters(settings, shared_sr_crop, render_width, render_height);
    FoveationGeometry geometry{};
    if (!calculate_foveation_geometry(
            parameters,
            width,
            height,
            width,
            height,
            0U,
            0U,
            geometry
        )) {
        return {0U, 0U, width, height, 1.0F, 1.0F, 0.0F, 0.0F};
    }
    const auto aligned = [&](unsigned base, unsigned extent, unsigned capacity) {
        if (!settings.eye_independent_coverage) return dlss_nr_aligned_axis(base, extent, capacity);
        // Reserve the worst-case alignment pad so moving an unchanged gaze
        // envelope neither clips its far edge nor toggles NR feature dimensions.
        const auto size = (std::min)(capacity, (extent + 14U) / 8U * 8U);
        return DlssNrAxis{(std::min)(base - base % 8U, capacity - size), size};
    };
    const auto x = aligned(geometry.output_base_x, geometry.output_width, width);
    const auto y = aligned(geometry.output_base_y, geometry.output_height, height);
    auto mask = settings.afw_nr_mask;
    for (unsigned i = 0; i < mask.count; ++i) {
        auto& b = mask.bounds[i];
        b[0] = (b[0] * width - x.base) / x.extent; b[2] = (b[2] * width - x.base) / x.extent;
        b[1] = (b[1] * height - y.base) / y.extent; b[3] = (b[3] * height - y.base) / y.extent;
    }
    return {
        x.base, y.base, x.extent, y.extent,
        parameters.width,
        parameters.height,
        parameters.roundness,
        parameters.transition_width,
        mask,
    };
}

[[nodiscard]] std::uint32_t scaled_extent(
    const std::uint32_t extent,
    const float scale
) noexcept {
    const auto requested = (std::max)(
        32U,
        static_cast<std::uint32_t>(
            static_cast<float>(extent) * std::clamp(scale, 0.1F, 1.0F) + 0.5F
        )
    );
    // Preserve the pixel grid at scale 1 instead of stretching to an aligned size.
    return requested;
}

[[nodiscard]] ScaledSubrect scale_subrect(
    const std::uint32_t region_base,
    const std::uint32_t region_extent,
    const std::uint32_t source_base,
    const std::uint32_t source_extent,
    const std::uint32_t output_extent
) noexcept {
    if (!output_extent || !source_extent || region_base >= output_extent || !region_extent) return {source_base, 0U};
    const auto base = static_cast<std::uint32_t>(std::floor(
        static_cast<double>(region_base) * source_extent / output_extent
    ));
    const auto end = (std::min)(
        source_extent,
        static_cast<std::uint32_t>(std::ceil(
            static_cast<double>(region_base + region_extent) * source_extent /
                output_extent
        ))
    );
    return {source_base + base, (std::max)(1U, end - base)};
}

NrRegion dlss_nr_focus_outline(NrRegion region) noexcept {
    if (region.warp) {
        region.base_x += unsigned(std::round(region.warp_x.start));
        region.base_y += unsigned(std::round(region.warp_y.start));
        region.width = unsigned(std::round(region.warp_x.end - region.warp_x.start));
        region.height = unsigned(std::round(region.warp_y.end - region.warp_y.start));
        region.warp = false;
    }
    return region;
}

bool calculate_dlss_nr_geometry(
    const Settings& settings,
    const std::uint32_t output_width,
    const std::uint32_t output_height,
    DlssNrGeometry& geometry,
    const FoveationCenter* center,
    bool focus_outline
) noexcept {
    if (output_width == 0U || output_height == 0U) return false;
    auto region = calculate_region(
        settings, output_width, output_height, nullptr, 0U, 0U, center, true
    );
    if (focus_outline) region = dlss_nr_focus_outline(region);
    if (region.width == 0U || region.height == 0U) return false;
    geometry = {
        region.base_x,
        region.base_y,
        region.width,
        region.height,
        region.warp ? region.warp_width : scaled_extent(region.width, settings.nr_working_scale),
        region.warp ? region.warp_height : scaled_extent(region.height, settings.nr_working_scale),
    };
    return true;
}

}  // namespace cheeky::foveated_dlss

#pragma once

#include "eye_identity_ledger.hpp"
#include "ngx_abi.hpp"

#include <Windows.h>

#include <cstring>

namespace cheeky::foveated_dlss {
// Copies the game's 16 floats behind "ViewToClipMatrix". The pointer is the
// game's; a bad one must not take the process down, so the copy is guarded.
inline bool eye_identity_copy_matrix(const void* source, float (&out)[16]) noexcept {
    __try {
        std::memcpy(out, source, sizeof(out));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline GazeProjection eye_identity_ngx_projection(const NgxParameters* parameters) noexcept {
    void* matrix{};
    if (!parameters || !ngx_succeeded(parameters->Get("ViewToClipMatrix", &matrix)) || !matrix) return {};
    float values[16]{};
    if (!eye_identity_copy_matrix(matrix, values)) return {};
    return gaze_projection_from_ngx_matrix(values);
}

inline EyeIdentitySubrects eye_identity_subrects(const NgxParameters* parameters, std::uint32_t render_width,
    std::uint32_t render_height, std::uint32_t output_width, std::uint32_t output_height) noexcept {
    EyeIdentitySubrects s{};
    if (!parameters) return s;
    s.render_width = render_width;
    s.render_height = render_height;
    s.output_width = output_width;
    s.output_height = output_height;
    s.color_x = get_ui(parameters, "DLSS.Input.Color.Subrect.Base.X");
    s.depth_x = get_ui(parameters, "DLSS.Input.Depth.Subrect.Base.X");
    s.mv_x = get_ui(parameters, "DLSS.Input.MV.Subrect.Base.X");
    s.output_x = get_ui(parameters, "DLSS.Output.Subrect.Base.X");
    s.valid = render_width != 0U && output_width != 0U;
    return s;
}
} // namespace cheeky::foveated_dlss

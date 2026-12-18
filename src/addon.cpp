#include "backend.hpp"
#include "graphics_observer.hpp"
#include "d3d11_d3d12_transport.hpp"
#include "d3d11_peripheral_dlaa.hpp"
#include "diagnostics.hpp"
#include "dlss_nr.hpp"
#include "gaze_foveation.hpp"
#include "runtime.hpp"
#include "settings.hpp"
#include "quad_view_bridge.hpp"
#include "d3d12_ngx_dispatch.hpp"
#include "support_report.hpp"
#include "eye_calibration.hpp"
#include "cheeky_gaze_abi.h"
#include "version.h"
#include "processing_owner.hpp"

#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <iterator>
#include <string>
#include <vector>

namespace cheeky::foveated_dlss {
namespace {

using LogMessageFn = void (*)(void*, int, const char*);

std::atomic<HMODULE> addon_module{};
std::atomic<LogMessageFn> reshade_log{};
std::atomic<HANDLE> trace_log{};
SRWLOCK trace_log_lock = SRWLOCK_INIT;

constexpr char config_section[] = "CheekyFoveatedDLSS";
std::atomic<bool> toggle_hotkey_down{};
std::atomic<bool> nr_toggle_hotkey_down{};
HANDLE processing_owner{};

struct DiagnosticDisplayCache {
    DiagnosticSnapshot snapshot{};
    double next_refresh{};
    bool valid{};
};

[[nodiscard]] const DiagnosticSnapshot& displayed_diagnostics(
    const DiagnosticApi api
) noexcept {
    static std::array<DiagnosticDisplayCache, 2U> caches{};
    auto& cache = caches[api == DiagnosticApi::d3d12 ? 1U : 0U];
    const auto now = ImGui::GetTime();
    if (!cache.valid || now >= cache.next_refresh) {
        cache.snapshot = diagnostic_snapshot(api);
        cache.next_refresh = now + 0.25;
        cache.valid = true;
    }
    return cache.snapshot;
}

struct DiagnosticTable {
    bool open{};

    explicit DiagnosticTable(const char* const id) {
        constexpr auto flags = ImGuiTableFlags_SizingStretchProp |
            ImGuiTableFlags_RowBg;
        open = ImGui::BeginTable(id, 2, flags);
        if (!open) return;
        ImGui::TableSetupColumn(
            "Item", ImGuiTableColumnFlags_WidthStretch, 0.48F
        );
        ImGui::TableSetupColumn(
            "Value", ImGuiTableColumnFlags_WidthStretch, 0.52F
        );
    }

    ~DiagnosticTable() {
        if (open) ImGui::EndTable();
    }

    [[nodiscard]] explicit operator bool() const noexcept { return open; }
};

void diagnostic_row(const char* const label, const char* const format, ...) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextUnformatted(label);
    ImGui::TableSetColumnIndex(1);
    va_list arguments;
    va_start(arguments, format);
    ImGui::TextV(format, arguments);
    va_end(arguments);
}

[[nodiscard]] float pixel_percentage(
    const std::uint32_t width,
    const std::uint32_t height,
    const std::uint32_t original_width,
    const std::uint32_t original_height
) noexcept {
    const auto original_pixels =
        static_cast<double>(original_width) * original_height;
    if (original_pixels <= 0.0) return 0.0F;
    return static_cast<float>(
        static_cast<double>(width) * height * 100.0 / original_pixels
    );
}

void timing_row(const char* const label, const float milliseconds) {
    if (milliseconds > 0.0F) {
        diagnostic_row(label, "%.3f ms", milliseconds);
    } else {
        diagnostic_row(label, "Not sampled yet");
    }
}

void draw_api_diagnostics(
    const char* const label,
    const DiagnosticApi api
) {
    const auto& data = displayed_diagnostics(api);
    const auto settings = current_settings();
    ImGui::PushID(label);
    ImGui::TextUnformatted(label);

    ImGui::SeparatorText("Status");
    if (DiagnosticTable table{"status"}) {
        diagnostic_row("State", "%s", diagnostic_state_name(data.state));
        if (api == DiagnosticApi::d3d11) {
            diagnostic_row(
                "Current route", "%s",
                d3d11_execution_path_name(data.d3d11_execution_path)
            );
        }
        const auto views = stereo_view_statistics();
        diagnostic_row(
            "DLSS handles", "Registered %u | Peak %u | Seen %u",
            views.active,
            views.peak,
            views.seen
        );
        diagnostic_row(
            "Calls", "Create %llu | Evaluate %llu | Foveated %llu",
            static_cast<unsigned long long>(data.create_calls),
            static_cast<unsigned long long>(data.evaluate_calls),
            static_cast<unsigned long long>(data.active_calls)
        );
    }

    if (ImGui::TreeNode("View details")) {
        ImGui::TextWrapped("Registered DLSS handles are not a count of OpenXR projection views. Evaluation calls do not prove successful GPU frames.");
        const auto views = stereo_view_details();
        const auto assigned_views = static_cast<std::size_t>(std::count_if(
            views.begin(),
            views.end(),
            [](const StereoViewDetail& view) {
                return view.has_eye_assignment;
            }
        ));
        for (std::size_t index{}; index < views.size(); ++index) {
            const auto& view = views[index];
            const bool negative = view.second_eye !=
                settings.invert_stereo_x_offset;
            const auto effective_x = assigned_views < 2U ||
                    !view.has_eye_assignment
                ? 0.0F
                : negative ? -settings.x_offset : settings.x_offset;
            ImGui::PushID(static_cast<int>(index));
            ImGui::SeparatorText("View");
            ImGui::Text(
                "#%u | ID 0x%016llX | Role %s | X offset %+.2f",
                static_cast<unsigned>(index + 1U),
                static_cast<unsigned long long>(view.view_id),
                !view.has_eye_assignment
                    ? "Unassigned"
                    : view.second_eye ? "Right" : "Left",
                effective_x
            );
            ImGui::Text(
                "Evaluation calls: %llu | %s",
                static_cast<unsigned long long>(view.evaluation_calls),
                view.evaluation_calls ? (view.recently_evaluated ? "Receiving calls (last 2 s)" : "Idle") : "Never evaluated"
            );
            if (view.evaluation_calls) ImGui::Text("Last call: %llu ms ago | API %s",
                static_cast<unsigned long long>(view.last_evaluation_age_ms),
                view.graphics_api == 11 ? "DX11" : view.graphics_api == 12 ? "DX12" : view.graphics_api == 1 ? "Vulkan" : "Unknown");
            ImGui::Text("Eye mapping: %s | Focus/periphery: %s",
                view.quad_region ? (view.quad_manual ? "Manual quad assignment" : "Verified quad submission") :
                view.calibrated ? "Calibrated" : view.has_eye_assignment ? "Unverified assignment" : "Unassigned",
                view.quad_region == 1 ? "Periphery" : view.quad_region == 2 ? "Center" : "Unknown");
            ImGui::Text("Latest call input: %u x %u | Output: %u x %u",
                view.evaluation_input_width, view.evaluation_input_height,
                view.evaluation_output_width, view.evaluation_output_height);
            if (view.has_geometry) {
                ImGui::Text(
                    "Input: %u x %u | Crop: %u x %u at %u,%u",
                    view.render_width,
                    view.render_height,
                    view.crop.input_width,
                    view.crop.input_height,
                    view.crop.input_base_x,
                    view.crop.input_base_y
                );
                ImGui::Text(
                    "Output: %u x %u | Crop: %u x %u at %u,%u",
                    view.output_width,
                    view.output_height,
                    view.crop.output_width,
                    view.crop.output_height,
                    view.crop.output_base_x,
                    view.crop.output_base_y
                );
            } else {
                ImGui::TextDisabled("No foveated geometry recorded yet.");
            }
            ImGui::PopID();
        }
        if (views.empty()) {
            ImGui::TextDisabled("No view handles are currently active.");
        }
        ImGui::TreePop();
    }

    if (ImGui::TreeNode("Interception details")) {
        if (DiagnosticTable table{"interception_details"}) {
            diagnostic_row(
                "NGX runtime loaded", "%s",
                data.runtime_loaded ? "Yes" : "No"
            );
            if (api == DiagnosticApi::d3d12) {
                diagnostic_row(
                    "Streamline detected", "%s",
                    data.streamline_detected ? "Yes" : "No"
                );
                diagnostic_row(
                    "Active NGX route", "%s",
                    d3d12_ngx_route_name(data.d3d12_ngx_route)
                );
            }
            diagnostic_row(
                "NGX exports discovered", "%s",
                data.hook_discovered ? "Yes" : "No"
            );
            diagnostic_row(
                "Direct export detour", "%s",
                data.direct_detour_installed ? "Installed" : "Not installed"
            );
            if (data.has_private_result) {
                diagnostic_row(
                    "Private foveated result", "0x%08X",
                    data.last_private_result
                );
                diagnostic_row(
                    "Final/fallback result", "0x%08X", data.last_result
                );
            } else {
                diagnostic_row("Last NGX result", "0x%08X", data.last_result);
            }
        }
        ImGui::TreePop();
    }
    ImGui::PopID();
}

void draw_resolution_performance(
    const char* const api_name,
    const DiagnosticSnapshot& data
) {
    ImGui::PushID(api_name);
    ImGui::SeparatorText("Resolution");
    if (DiagnosticTable table{"resolution"}) {
        diagnostic_row("Graphics API", "%s", api_name);
        diagnostic_row(
            "Original DLSS", "%u x %u -> %u x %u",
            data.received_input_width,
            data.received_input_height,
            data.received_output_width,
            data.received_output_height
        );
        const auto live_settings = current_settings();
        if (data.motion_vector_width != 0U &&
            data.motion_vector_height != 0U) {
            diagnostic_row(
                "Motion vectors", "%u x %u (%s)",
                data.motion_vector_width,
                data.motion_vector_height,
                motion_vector_space_name(data.motion_vector_space)
            );
            diagnostic_row(
                "Peripheral DLSS", "%s",
                !live_settings.peripheral_dlaa_enabled
                    ? "Disabled"
                    : data.motion_vector_space == MotionVectorSpace::output
                        ? "Enabled (auto MV conversion)"
                        : data.motion_vector_space == MotionVectorSpace::input
                            ? "Enabled (direct MVs)"
                            : "Enabled (compatibility unknown)"
            );
        } else {
            diagnostic_row("Motion vectors", "Not sampled yet");
            diagnostic_row(
                "Peripheral DLSS", "%s",
                live_settings.peripheral_dlaa_enabled
                    ? "Enabled (waiting for MV info)"
                    : "Disabled"
            );
        }
        if (data.passed_crop.input_width != 0U &&
            data.passed_crop.input_height != 0U) {
            diagnostic_row(
                "Foveated input", "%u x %u (%.1f%% of original) at %u,%u",
                data.passed_crop.input_width,
                data.passed_crop.input_height,
                pixel_percentage(
                    data.passed_crop.input_width,
                    data.passed_crop.input_height,
                    data.received_input_width,
                    data.received_input_height
                ),
                data.passed_crop.input_base_x,
                data.passed_crop.input_base_y
            );
            diagnostic_row(
                "Foveated output", "%u x %u (%.1f%% of original) at %u,%u",
                data.passed_crop.output_width,
                data.passed_crop.output_height,
                pixel_percentage(
                    data.passed_crop.output_width,
                    data.passed_crop.output_height,
                    data.received_output_width,
                    data.received_output_height
                ),
                data.passed_crop.output_base_x,
                data.passed_crop.output_base_y
            );
        } else {
            diagnostic_row("Foveated crop", "Not sampled yet");
        }
    }
    ImGui::PopID();
}

void draw_frame_performance(const DiagnosticSnapshot& data) {
    ImGui::SeparatorText("Frame Rate (250 ms average)");
    ImGui::TextDisabled(
        "Uses ReShade's FPS counter; keep the Home overlay open while sampling."
    );
    if (DiagnosticTable table{"frame_performance"}) {
        if (data.native_frame_ms > 0.0F) {
            diagnostic_row(
                "Non-foveated FPS", "%.1f FPS (%.2f ms)",
                1000.0F / data.native_frame_ms,
                data.native_frame_ms
            );
        } else {
            diagnostic_row("Non-foveated FPS", "Not sampled yet");
        }
        if (data.foveated_frame_ms > 0.0F) {
            diagnostic_row(
                "Foveated FPS", "%.1f FPS (%.2f ms)",
                1000.0F / data.foveated_frame_ms,
                data.foveated_frame_ms
            );
        } else {
            diagnostic_row("Foveated FPS", "Not sampled yet");
        }
        if (data.native_frame_ms > 0.0F &&
            data.foveated_frame_ms > 0.0F) {
            const auto native_fps = 1000.0F / data.native_frame_ms;
            const auto foveated_fps = 1000.0F / data.foveated_frame_ms;
            const auto fps_gain = foveated_fps - native_fps;
            diagnostic_row(
                "Foveated FPS gain", "%+.1f FPS (%+.1f%%)",
                fps_gain,
                fps_gain * 100.0F / native_fps
            );
            diagnostic_row(
                "Frame-time change", "%+.2f ms",
                data.foveated_frame_ms - data.native_frame_ms
            );
        } else {
            diagnostic_row("Foveated FPS gain", "Not sampled yet");
            diagnostic_row("Frame-time change", "Not sampled yet");
        }
    }
}

void draw_d3d11_gpu_performance(
    const DiagnosticSnapshot& data,
    const Settings& settings
) {
    ImGui::SeparatorText("DLSS GPU Timing (250 ms average)");
    if (DiagnosticTable table{"dlss_timing"}) {
        const bool quad=quad_view_snapshot().active;
        timing_row(quad?"Original DLSS":"Full DLSS", data.native_dlss_gpu_ms);
        if(quad)timing_row("Original peripheral DLSS",data.native_peripheral_dlss_gpu_ms);
        timing_row("Foveated DLSS", data.foveated_dlss_gpu_ms);
        if (settings.peripheral_dlaa_enabled) {
            const bool direct =
                data.d3d11_execution_path == D3D11ExecutionPath::dx11_direct;
            if (direct) {
                timing_row(
                    "Peripheral preparation",
                    d3d11_peripheral_dlaa_preparation_gpu_ms()
                );
            }
            timing_row("Peripheral DLSS", data.peripheral_dlaa_gpu_ms);
            if (direct) {
                timing_row(
                    "Peripheral prep + DLSS total",
                    d3d11_peripheral_dlaa_total_gpu_ms()
                );
            }
        }
        if (data.native_dlss_gpu_ms > 0.0F &&
            data.foveated_dlss_gpu_ms > 0.0F) {
            const auto savings =
                data.native_dlss_gpu_ms - data.foveated_dlss_gpu_ms;
            const auto savings_percent =
                savings * 100.0F / data.native_dlss_gpu_ms;
            diagnostic_row(
                "Foveated savings", "%.3f ms (%.1f%%)",
                savings, savings_percent
            );
        } else {
            diagnostic_row("Foveated savings", "Not sampled yet");
        }
    }

    if (!uses_d3d12_transport(settings)) return;

    ImGui::SeparatorText("DX11 -> DX12 Transport");
    if (DiagnosticTable table{"transport_timing"}) {
        timing_row("Total time with transport", data.transport_gpu_ms);
        const auto nr_gpu_ms = settings.nr_foveated
            ? data.foveated_dlss_nr_gpu_ms
            : data.full_dlss_nr_gpu_ms;
        const auto peripheral_gpu_ms = settings.peripheral_dlaa_enabled
            ? data.peripheral_dlaa_gpu_ms
            : 0.0F;
        const bool has_nr_time = !settings.nr_enabled || nr_gpu_ms > 0.0F;
        const bool has_peripheral_time =
            !settings.peripheral_dlaa_enabled || peripheral_gpu_ms > 0.0F;
        if (data.transport_gpu_ms > 0.0F &&
            data.foveated_dlss_gpu_ms > 0.0F &&
            has_nr_time && has_peripheral_time) {
            diagnostic_row(
                "Transport overhead (excludes DLSS)", "%.3f ms",
                (std::max)(
                    0.0F,
                    data.transport_gpu_ms - data.foveated_dlss_gpu_ms -
                        peripheral_gpu_ms -
                        (settings.nr_enabled ? nr_gpu_ms : 0.0F)
                )
            );
        } else {
            diagnostic_row(
                "Transport overhead (excludes DLSS)", "Not sampled yet"
            );
        }
        diagnostic_row(
            "Transport status", "%s",
            d3d11_transport_status_name(data.d3d11_transport_status)
        );
    }
}

void draw_d3d12_gpu_performance(
    const DiagnosticSnapshot& data,
    const Settings& settings
) {
    ImGui::SeparatorText("DLSS GPU Timing (250 ms average)");
    if (DiagnosticTable table{"d3d12_dlss_timing"}) {
        const bool quad=quad_view_snapshot().active;
        timing_row(quad?"Original DLSS":"Full DLSS", data.native_dlss_gpu_ms);
        if(quad)timing_row("Original peripheral DLSS",data.native_peripheral_dlss_gpu_ms);
        timing_row("Foveated DLSS", data.foveated_dlss_gpu_ms);
        if (settings.peripheral_dlaa_enabled) {
            timing_row("Peripheral DLSS", data.peripheral_dlaa_gpu_ms);
        }
    }
}

void draw_performance() {
    const auto& d3d11 = displayed_diagnostics(DiagnosticApi::d3d11);
    const auto& d3d12 = displayed_diagnostics(DiagnosticApi::d3d12);
    const bool d3d11_active = d3d11.evaluate_calls != 0U;
    const bool d3d12_active = d3d12.evaluate_calls != 0U;

    if (!d3d11_active && !d3d12_active) {
        ImGui::TextDisabled("Waiting for the first DLSS evaluation.");
        return;
    }

    if (d3d11_active) {
        draw_resolution_performance("Direct3D 11", d3d11);
    }
    if (d3d12_active) {
        draw_resolution_performance("Direct3D 12", d3d12);
    }

    // Frame timing is API-independent and is stored in the shared D3D11 slot.
    draw_frame_performance(d3d11);
    const auto settings = current_settings();
    if (d3d11_active) {
        draw_d3d11_gpu_performance(d3d11, settings);
    }
    if (d3d12_active) {
        draw_d3d12_gpu_performance(d3d12, settings);
    }
}

void draw_nr_performance() {
    const auto data = dlss_nr_snapshot();
    const auto& d3d11 = displayed_diagnostics(DiagnosticApi::d3d11);
    const auto& d3d12 = displayed_diagnostics(DiagnosticApi::d3d12);
    const auto& timing = data.route == DlssNrRoute::d3d11_transport
        ? d3d11
        : d3d12;
    ImGui::SeparatorText("Status");
    if (DiagnosticTable table{"nr_status"}) {
        diagnostic_row("State", "%s", dlss_nr_state_name(data.state));
        if (data.skip_reason) diagnostic_row("Skipped", "%s", data.skip_reason);
        diagnostic_row("Rendering order", "%s", nr_processing_order_name(data.processing_order));
        diagnostic_row("Processing resolution", "%u x %u", data.processing_width, data.processing_height);
        diagnostic_row("Current route", "%s", dlss_nr_route_name(data.route));
        diagnostic_row(
            "Calls", "Candidate %llu | Evaluated %llu | Failed %llu",
            static_cast<unsigned long long>(data.candidate_calls),
            static_cast<unsigned long long>(data.evaluation_calls),
            static_cast<unsigned long long>(data.failed_calls)
        );
        diagnostic_row("Last NGX result", "0x%08X", data.last_result);
    }

    ImGui::SeparatorText("Resolution");
    if (DiagnosticTable table{"nr_resolution"}) {
        if (data.output_width == 0U || data.output_height == 0U) {
            diagnostic_row("DLSS-SR output", "Not sampled yet");
            diagnostic_row("DLSS-NR region", "Not sampled yet");
            diagnostic_row("DLSS-NR working size", "Not sampled yet");
        } else {
            diagnostic_row(
                "DLSS-SR output", "%u x %u",
                data.output_width, data.output_height
            );
            diagnostic_row(
                "DLSS-NR region", "%u x %u (%.1f%%) at %u,%u",
                data.region_width,
                data.region_height,
                pixel_percentage(
                    data.region_width,
                    data.region_height,
                    data.processing_width,
                    data.processing_height
                ),
                data.region_base_x,
                data.region_base_y
            );
            diagnostic_row(
                "DLSS-NR working size", "%u x %u",
                data.working_width, data.working_height
            );
        }
        if (data.intermediate_vram_bytes != 0U) {
            diagnostic_row(
                "Video memory", "%.0f MiB textures, about %.0f MiB model",
                static_cast<double>(data.intermediate_vram_bytes) / (1024.0 * 1024.0),
                static_cast<double>(data.model_vram_bytes) / (1024.0 * 1024.0)
            );
        } else {
            diagnostic_row("Video memory", "Not allocated yet");
        }
    }

    ImGui::SeparatorText("DLSS-NR GPU Timing (250 ms average)");
    ImGui::TextDisabled(
        "Measured with D3D12 timestamps on the active processing path."
    );
    if (DiagnosticTable table{"nr_gpu_timing"}) {
        timing_row("Before: full NR + preparation", timing.before_full_nr_gpu_ms);
        timing_row("Before: foveated NR + preparation", timing.before_foveated_nr_gpu_ms);
        timing_row("Before: total intercepted pipeline", timing.before_pipeline_gpu_ms);
        timing_row("After: total intercepted pipeline", timing.after_pipeline_gpu_ms);
        timing_row("After: full DLSS-NR call", timing.full_dlss_nr_gpu_ms);
        timing_row(
            "After: foveated DLSS-NR call", timing.foveated_dlss_nr_gpu_ms
        );
        if (timing.full_dlss_nr_gpu_ms > 0.0F &&
            timing.foveated_dlss_nr_gpu_ms > 0.0F) {
            const auto savings = timing.full_dlss_nr_gpu_ms -
                timing.foveated_dlss_nr_gpu_ms;
            diagnostic_row(
                "Foveated savings", "%.3f ms (%.1f%%)",
                savings,
                savings * 100.0F / timing.full_dlss_nr_gpu_ms
            );
        } else {
            diagnostic_row("Foveated savings", "Not sampled yet");
        }
    }
}

[[nodiscard]] const char* gaze_reset_reason_name(
    const GazeResetReason reason
) noexcept {
    switch (reason) {
    case GazeResetReason::first_valid: return "First valid gaze";
    case GazeResetReason::remapped: return "View remapped";
    case GazeResetReason::crop_size_changed: return "Crop size changed";
    default: return "None";
    }
}

[[nodiscard]] const char* yes_no(const bool value) noexcept {
    return value ? "Yes" : "No";
}

// One number from a "name key=value ..." line of the eye identity summary.
[[nodiscard]] double summary_field(const std::string& line, const char* key) {
    const std::string pattern = std::string(" ") + key + "=";
    const auto at = line.find(pattern);
    return at == std::string::npos ? -1.0 : std::atof(line.c_str() + at + pattern.size());
}

// Shadow eye identity checks: how often each agrees with the eye mapping in
// use, and what the GPU ones cost. Nothing here changes the mapping.
void draw_eye_identity_table() {
    static constexpr std::pair<const char*, const char*> names[]{{"camera_position", "Camera position"},
        {"projection", "Projection"}, {"resource_identity", "Same image"}, {"atlas_subrect", "Atlas position"},
        {"ngx_projection", "DLSS projection"}, {"host_declared", "Host says"}, {"release_order", "Release order"},
        {"single_handle_alternation", "One image, alternating"}, {"depth_disparity", "Depth disparity"},
        {"thumbnail_match", "Image match"}, {"motion_vector_vote", "Motion vectors"}};
    const auto summary = eye_identity_shadow_summary();
    std::vector<std::string> lines;
    for (std::size_t start = 0; start < summary.size();) {
        auto end = summary.find('\n', start);
        if (end == std::string::npos) end = summary.size();
        lines.push_back(summary.substr(start, end - start));
        start = end + 1;
    }
    // Per-signal GPU cost lines: "gpu_cost <api> <signal> gpu_us_avg=...".
    const auto cost_of = [&](const char* signal) -> const std::string* {
        for (const auto& line : lines)
            if (line.rfind("gpu_cost ", 0) == 0 && line.find(std::string(" ") + signal + " ") != std::string::npos)
                return &line;
        return nullptr;
    };
    ImGui::SeparatorText("Eye identity checks");
    const auto word = [](const std::string& line, const char* key) {
        const auto at = line.find(std::string(" ") + key + "=");
        if (at == std::string::npos) return std::string{};
        const auto value = line.substr(at + std::strlen(key) + 2);
        return value.substr(0, value.find(' '));
    };
    for (const auto& line : lines) {
        if (line.rfind("vote ", 0) == 0) {
            const auto decision = word(line, "decision");
            ImGui::Text("%s%s", word(line, "mode") == "markers" ? "Markers decide; the checks would " : "The checks ",
                decision == "swap" ? "swap the eyes" : decision == "keep" ? "keep the eyes" : "are not sure yet");
            ImGui::Text("Vote: image %.1f, scene %.1f, camera %.1f, layout %.1f, order %.1f, total %.1f (swap > 3, keep < -3)",
                summary_field(line, "image"), summary_field(line, "scene"), summary_field(line, "camera"),
                summary_field(line, "layout"), summary_field(line, "order"), summary_field(line, "total"));
            ImGui::Text("Swaps %.0f, kept %.0f, would have swapped %.0f, not counted while settling %.0f",
                summary_field(line, "swaps"), summary_field(line, "confirms"), summary_field(line, "would_swap"),
                summary_field(line, "settle_skipped"));
        } else if (line.rfind("burst ", 0) == 0) {
            ImGui::Text("Bursts %.0f (%.0f cycles%s), settled %.0f in %.0f ms avg / %.0f max / %.0f last, ran out %.0f",
                summary_field(line, "count"), summary_field(line, "cycles"), summary_field(line, "active") > 0 ? ", running" : "",
                summary_field(line, "settled"), summary_field(line, "settle_ms_avg"), summary_field(line, "settle_ms_max"),
                summary_field(line, "settle_ms_last"), summary_field(line, "timeouts"));
            ImGui::Text("Start to swap %.0f ms avg / %.0f max / %.0f last; started by disagreement %.0f, new DLSS %.0f, "
                "released %.0f, size %.0f, new mapping %.0f", summary_field(line, "swap_ms_avg"),
                summary_field(line, "swap_ms_max"), summary_field(line, "swap_ms_last"),
                summary_field(line, "trigger_disagreement"), summary_field(line, "trigger_created"),
                summary_field(line, "trigger_released"), summary_field(line, "trigger_size"), summary_field(line, "trigger_remap"));
        }
    }
    constexpr auto flags = ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders;
    if (ImGui::BeginTable("eye_identity", 8, flags)) {
        for (const char* heading : {"Check", "Agree", "Disagree", "No verdict", "No mapping", "Calibrated A / D", "Weight",
                 "GPU ms avg / max"})
            ImGui::TableSetupColumn(heading);
        ImGui::TableHeadersRow();
        for (const auto& [key, label] : names) {
            const std::string* line{};
            for (const auto& l : lines) if (l.rfind(std::string(key) + " ", 0) == 0) { line = &l; break; }
            if (!line) continue;
            const double agree = summary_field(*line, "agree"), disagree = summary_field(*line, "disagree"),
                none = summary_field(*line, "abstain"), unassigned = summary_field(*line, "unassigned");
            if (agree + disagree + none + unassigned <= 0) continue;
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::TextUnformatted(label);
            ImGui::TableNextColumn(); ImGui::Text("%.0f", agree);
            ImGui::TableNextColumn(); ImGui::Text("%.0f", disagree);
            ImGui::TableNextColumn(); ImGui::Text("%.0f", none);
            ImGui::TableNextColumn(); ImGui::Text("%.0f", unassigned);
            ImGui::TableNextColumn();
            ImGui::Text("%.0f / %.0f", summary_field(*line, "calibrated_agree"), summary_field(*line, "calibrated_disagree"));
            ImGui::TableNextColumn();
            ImGui::Text("%.2f", summary_field(*line, "weight"));
            ImGui::TableNextColumn();
            if (const auto* cost = cost_of(key))
                ImGui::Text("%.3f / %.3f", summary_field(*cost, "gpu_us_avg") / 1000.0, summary_field(*cost, "gpu_us_max") / 1000.0);
            else ImGui::TextUnformatted("-");
        }
        ImGui::EndTable();
    }
    for (const auto& line : lines) {
        if (line.rfind("gpu_cost ", 0) != 0 || line.find(" cycles=") == std::string::npos) continue;
        ImGui::Text("%s: %.0f GPU checks, GPU %.3f ms avg, results read in %.3f ms avg, %.0f KB",
            line.find(" d3d11 ") != std::string::npos ? "D3D11" : "D3D12", summary_field(line, "cycles"),
            summary_field(line, "gpu_us_avg") / 1000.0, summary_field(line, "decode_us_avg") / 1000.0,
            summary_field(line, "private_kb"));
    }
    for (const auto& line : lines)
        if (line.rfind("gpu_cost ", 0) == 0 && line.find(" thumbnail_compare ") != std::string::npos)
            ImGui::Text("Image match compared on the GPU %.0f times, on the CPU %.0f times",
                summary_field(line, "gpu"), summary_field(line, "cpu"));
}

void draw_eye_calibration_diagnostics() {
    if (!ImGui::TreeNode("Eye calibration")) return;
    const auto s = eye_calibration_stats();
    if (DiagnosticTable table{"eye_calibration"}) {
        diagnostic_row("Backend", "%s", eye_calibration_backend_name(s.backend));
        diagnostic_row("Graphics API", "%s", s.graphics_api == 12 ? "D3D12" : s.graphics_api == 11 ? "D3D11" : "Waiting for DLSS");
        diagnostic_row("Status", "%s", eye_calibration_status(s));
        diagnostic_row("Corrections applied", "%llu", s.corrections);
        diagnostic_row("Confirmed mapping updates", "%llu", s.applied);
        diagnostic_row("Valid / completed samples", "%llu / %llu", s.valid, s.completed);
        diagnostic_row("Skipped / in flight", "%llu / %u", s.skipped, s.in_flight);
        diagnostic_row("CPU work", "%.2f us/frame", s.cpu_us_per_frame);
        if (s.search_timing_samples) {
            diagnostic_row("Full-image search (last L / R)", "%.1f / %.1f ms", s.search_ms[0], s.search_ms[1]);
            diagnostic_row("Full-image search (peak per eye)", "%.1f ms", s.max_search_ms);
        } else diagnostic_row("Full-image search", "%s", "No completed timing yet");
        if (s.gpu_samples) diagnostic_row("GPU marker / copy work", "%.2f us", s.gpu_us);
        else diagnostic_row("GPU marker / copy work", "%s", s.gpu_timing_status);
        diagnostic_row("Readback latency", "%.2f VR frames", s.latency_frames);
        diagnostic_row("Last recognized left / right", "%llu / %llu", s.left_view, s.right_view);
    }
    ImGui::TextWrapped("Corner verification samples every 10 VR frames; timing recovery captures every frame while acquiring. Corrections count changes to an existing eye assignment; confirmations do not increment it. GPU time covers marker and copy commands; CPU time excludes lock waiting.");
    draw_eye_identity_table();
    if (ImGui::Button("Reset eye calibration counters")) eye_calibration_reset_stats();
    ImGui::TreePop();
}

void draw_openxr_gaze_diagnostics() {
    const auto gaze = gaze_diagnostics();
    ImGui::TextUnformatted("VR eye tracking");
    DiagnosticTable table{"OpenXRGazeDiagnostics"};
    if (!table) return;
    diagnostic_row(
        "Runtime", "%s",
        gaze.runtime_name[0] == '\0' ? "Not reported" : gaze.runtime_name
    );
    diagnostic_row("Simulated gaze", "%s", yes_no(
        (gaze.status_flags & CHEEKY_GAZE_STATUS_SIMULATED) != 0U));
    diagnostic_row("Runtime adapter loaded", "%s", yes_no(gaze.layer_present));
    diagnostic_row("Backend", "%s", (gaze.status_flags & CHEEKY_GAZE_STATUS_LIBOVR) ? "LibOVR" :
        (gaze.status_flags & CHEEKY_GAZE_STATUS_OPENVR) ? "OpenVR" : gaze.layer_present ? "OpenXR" : "Not detected");
    diagnostic_row("Snapshot ABI", "%s", yes_no(gaze.abi_compatible));
    diagnostic_row("Eye gaze extension", "%s",
        (gaze.status_flags & CHEEKY_GAZE_STATUS_LIBOVR) ? "N/A (native LibOVR)" :
        (gaze.status_flags & CHEEKY_GAZE_STATUS_OPENVR) ? "N/A (native OpenVR)" :
        yes_no((gaze.status_flags & CHEEKY_GAZE_STATUS_EXTENSION_ENABLED) != 0U));
    diagnostic_row(
        "System support", "%s", yes_no(
            (gaze.status_flags & CHEEKY_GAZE_STATUS_SYSTEM_SUPPORTED) != 0U
        )
    );
    diagnostic_row(
        "Session focused", "%s", yes_no(
            (gaze.status_flags & CHEEKY_GAZE_STATUS_SESSION_FOCUSED) != 0U
        )
    );
    diagnostic_row(
        "Gaze input active", "%s", yes_no(
            (gaze.status_flags & CHEEKY_GAZE_STATUS_ACTION_ACTIVE) != 0U
        )
    );
    if (gaze.input.version == CHEEKY_GAZE_INPUT_DIAGNOSTICS_VERSION) {
        diagnostic_row("Gaze action attached", "%s", yes_no(gaze.input.action_attached != 0));
        diagnostic_row("RealVR independent gaze", "%s", gaze.input.fallback_sync_calls ? "Polling" :
            gaze.input.realvr_detected ? "Waiting / host input" : "Not needed");
    }
    diagnostic_row(
        "Tracking valid", "%s", yes_no(
            (gaze.status_flags & CHEEKY_GAZE_STATUS_GAZE_VALID) != 0U
        )
    );
    diagnostic_row(
        "Submission mapping ready", "%s", yes_no(
            (gaze.status_flags & CHEEKY_GAZE_STATUS_MAPPING_READY) != 0U
        )
    );
    diagnostic_row(
        "Primary stereo layout", "%s", yes_no(
            (gaze.status_flags &
             CHEEKY_GAZE_STATUS_UNSUPPORTED_VIEW_CONFIG) == 0U
        )
    );
    diagnostic_row(
        "Using gaze", "%s", yes_no(gaze.using_gaze)
    );
    diagnostic_row("Sample age", "%.1f ms", gaze.sample_age_ms);
    diagnostic_row("Submitted texture copies", "%llu",
        static_cast<unsigned long long>(gaze.submitted_copies));
    diagnostic_row(
        "Mapping ambiguity", "%s", yes_no(gaze.mapping_ambiguous)
    );
    for (std::size_t index{}; index < gaze.views.size(); ++index) {
        const auto& view = gaze.views[index];
        char label[32]{};
        static_cast<void>(sprintf_s(label, "Eye %zu alignment", index));
        diagnostic_row(label, "%s (%.4f, %.4f)",
            view.alignment_source == 4U ? "LibOVR" :
            view.alignment_source == 3U ? "OpenVR" : view.alignment_source == 2U ? "OpenXR" :
            view.alignment_source == 1U ? "Streamline" : "Manual fallback",
            view.aligned_u, view.aligned_v);
        static_cast<void>(sprintf_s(
            label, "Eye %zu gaze sample", index
        ));
        if ((gaze.status_flags & CHEEKY_GAZE_STATUS_GAZE_VALID) != 0U)
            diagnostic_row(label, "%.4f, %.4f", view.center_u, view.center_v);
        else
            diagnostic_row(label, "Unavailable");
        static_cast<void>(sprintf_s(
            label, "Eye %zu mapping", index
        ));
        if (view.resource_mapped) {
            diagnostic_row(
                label, "DLSS view 0x%llX (%u matches, %s)",
                static_cast<unsigned long long>(view.dlss_view_id),
                view.stable_matches,
                view.marker_mapping ? "pixel marker" : view.projection_mapping ? "projection" : view.copy_mapping ? "copy" : view.packed_stereo_mapping ? "packed" : view.layout_mapping ? "manual stereo layout" : "exact"
            );
        } else {
            diagnostic_row(label, "Waiting (%u matches)", view.stable_matches);
        }
        static_cast<void>(sprintf_s(
            label, "Eye %zu crop delta", index
        ));
        diagnostic_row(label, "%d, %d px", view.crop_delta_x, view.crop_delta_y);
        static_cast<void>(sprintf_s(label, "Eye %zu VR texture", index));
        diagnostic_row(label, "0x%llX (%d,%d %ux%u) slice %u",
            static_cast<unsigned long long>(view.xr_resource), view.xr_x, view.xr_y,
            view.xr_width, view.xr_height, view.xr_array);
        static_cast<void>(sprintf_s(label, "Eye %zu DLSS candidate", index));
        if (view.has_candidate) {
            diagnostic_row(label, "0x%llX (%u,%u %ux%u)",
                static_cast<unsigned long long>(view.candidate_resource), view.candidate_x,
                view.candidate_y, view.candidate_width, view.candidate_height);
        } else {
            diagnostic_row(label, "No stereo eye assigned");
        }
    }
    diagnostic_row(
        "Last history reset", "%s",
        gaze_reset_reason_name(gaze.last_reset_reason)
    );
}

void load_settings_from_reshade() noexcept {
    auto settings = current_settings();
    static_cast<void>(reshade::get_config_value(nullptr,config_section,"FgForceReflexOff",settings.fg.force_reflex_off));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "D3D12LowerHook", settings.d3d12_lower_hook
    ));
    auto center_mode = static_cast<std::uint32_t>(settings.center_mode);
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "Enabled", settings.enabled
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "D3D11D3D12Transport",
        settings.d3d11_use_d3d12_transport
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "PeripheralDlaa",
        settings.peripheral_dlaa_enabled
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "PeripheralDlaaScale",
        settings.peripheral_dlaa_scale
    ));
    static_cast<void>(reshade::get_config_value(nullptr, config_section, "RrCenterPreset", settings.rr_center_preset));
    static_cast<void>(reshade::get_config_value(nullptr, config_section, "RrPeripheralPreset", settings.rr_peripheral_preset));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "CenterPreset",
        settings.center_preset
    ));
    settings.fix_motion_blur = false;
    static_cast<void>(reshade::get_config_value(nullptr, config_section, "FixMotionBlur", settings.fix_motion_blur));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "CenterSupersampling", settings.center_supersampling
    ));
    static_cast<void>(reshade::get_config_value(nullptr, config_section, "AfwManualCoverage", settings.afw_manual_coverage));
    static_cast<void>(reshade::get_config_value(nullptr, config_section, "AfwAutomaticCoverage", settings.afw_automatic_coverage));
    static_cast<void>(reshade::get_config_value(nullptr, config_section, "AfwWarpMargin", settings.afw_warp_margin));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "PeripheralDlaaPreset",
        settings.peripheral_dlaa_preset
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "Width", settings.width
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "Height", settings.height
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "XOffset", settings.x_offset
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "HeightOffset", settings.height_offset
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "InvertStereoXOffset",
        settings.invert_stereo_x_offset
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "Roundness", settings.roundness
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr,
        config_section,
        "TransitionWidth",
        settings.transition_width
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "AlignmentBorder",
        settings.alignment_border_enabled
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "CenterMode", center_mode
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "AutoStereoAlignment", settings.auto_stereo_alignment));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "EyeCalibrationContinuous", settings.eye_calibration_continuous));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "EyeIdentityGpu", settings.eye_identity_gpu));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "EyeMarkerCalibration", settings.eye_marker_calibration));
    unsigned calibration_method = 0;
    reshade::get_config_value(nullptr, config_section, "EyeCalibrationMethod", calibration_method);
    settings.eye_calibration_method = static_cast<EyeCalibrationMethod>(calibration_method <= 3 ? calibration_method : 0);
    reshade::get_config_value(nullptr, config_section, "EyeCalibrationLearnedMethod", settings.eye_calibration_learned_method);
    reshade::get_config_value(nullptr, config_section, "EyeCalibrationLearnedSignature", settings.eye_calibration_learned_signature);
    reshade::get_config_value(nullptr, config_section, "EyeCalibrationLearnedSessions", settings.eye_calibration_learned_sessions);
    set_eye_calibration_learning(settings.eye_calibration_learned_method, settings.eye_calibration_learned_signature,
        settings.eye_calibration_learned_sessions);
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "AlignedHeightOffset", settings.aligned_height_offset));
    settings.center_mode = center_mode <= 2U
        ? static_cast<FoveationCenterMode>(center_mode)
        : FoveationCenterMode::fixed;
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "ShowNextJumpTarget", settings.show_next_jump_target));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "SimulationPattern", settings.simulation_pattern));
    reshade::get_config_value(nullptr, config_section, "ManualStereoMapping", settings.manual_stereo_mapping);
    reshade::get_config_value(nullptr, config_section, "ManualStereoRightFirst", settings.manual_stereo_right_first);
    reshade::get_config_value(nullptr,config_section,"ManualQuadViewAssignment",settings.quad_manual_assignment);
    reshade::get_config_value(nullptr,config_section,"ShowQuadViewNumbers",settings.quad_show_numbers);
    reshade::get_config_value(nullptr,config_section,"QuadSavedSourceCount",settings.quad_saved_source_count);
    for(unsigned i=0;i<8;++i){const auto key="QuadView"+std::to_string(i+1)+"Role";reshade::get_config_value(nullptr,config_section,key.c_str(),settings.quad_saved_roles[i]);}
    reshade::get_config_value(nullptr, config_section, "IndependentOpenXRGaze", settings.independent_openxr_gaze);
    reshade::get_config_value(nullptr, config_section, "GazeFallbackFixedOffset", settings.gaze_fallback_fixed_offset);
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "GazeSmoothingMs",
        settings.gaze_smoothing_ms
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "GazeHoldMs", settings.gaze_hold_ms));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "GazeQuantizationPixels",
        settings.gaze_quantization_pixels
    ));
    std::uint32_t nr_order{};
    static_cast<void>(reshade::get_config_value(nullptr, config_section, "NrProcessingOrder", nr_order));
    settings.nr_processing_order = nr_processing_order(nr_order);
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrEnabled", settings.nr_enabled
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrFoveated", settings.nr_foveated
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrUseSrFoveation",
        settings.nr_use_sr_foveation
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrAlignmentBorder",
        settings.nr_alignment_border_enabled
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrWidth", settings.nr_width
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrHeight", settings.nr_height
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrRoundness", settings.nr_roundness
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrTransitionWidth",
        settings.nr_transition_width
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrWorkingScale", settings.nr_working_scale
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrPreset", settings.nr_preset
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrStyle", settings.nr_style
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrIntensity", settings.nr_intensity
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrLocalToneStrength",
        settings.nr_local_tone_strength
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrLocalStructureStrength",
        settings.nr_local_structure_strength
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrSkinStructureStrength",
        settings.nr_skin_structure_strength
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrAutomaticMask", settings.nr_automatic_mask
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrUiCorrection", settings.nr_ui_correction
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrPaperWhiteScale",
        settings.nr_paper_white_scale
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrHdrTransferStrength",
        settings.nr_hdr_transfer_strength
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrColorStrength", settings.nr_color_strength
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrDepthConvention",
        settings.nr_depth_convention
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrMotionScaleXMultiplier",
        settings.nr_motion_scale_x_multiplier
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrMotionScaleYMultiplier",
        settings.nr_motion_scale_y_multiplier
    ));
    static_cast<void>(reshade::get_config_value(
        nullptr, config_section, "NrPasses", settings.nr_passes
    ));
    for (std::size_t i = 0; i < settings.nr_extra_passes.size(); ++i) {
        auto& pass = settings.nr_extra_passes[i];
        const auto key = [i](const char* name) { return "NrPass" + std::to_string(i + 2U) + name; };
        static_cast<void>(reshade::get_config_value(nullptr, config_section, key("SameAsPass1").c_str(), pass.same_as_pass1));
        static_cast<void>(reshade::get_config_value(nullptr, config_section, key("Style").c_str(), pass.style));
        static_cast<void>(reshade::get_config_value(nullptr, config_section, key("Intensity").c_str(), pass.intensity));
        static_cast<void>(reshade::get_config_value(nullptr, config_section,
            key("LocalStructureStrength").c_str(), pass.local_structure_strength));
        static_cast<void>(reshade::get_config_value(nullptr, config_section,
            key("LocalToneStrength").c_str(), pass.local_tone_strength));
    }
    update_settings(settings);
}

void save_settings_to_reshade(const Settings& settings) noexcept {
    reshade::set_config_value(nullptr,config_section,"FgForceReflexOff",settings.fg.force_reflex_off);
    reshade::set_config_value(nullptr, config_section, "D3D12LowerHook", settings.d3d12_lower_hook);
    reshade::set_config_value(
        nullptr, config_section, "Enabled", settings.enabled
    );
    reshade::set_config_value(
        nullptr, config_section, "D3D11D3D12Transport",
        settings.d3d11_use_d3d12_transport
    );
    reshade::set_config_value(
        nullptr, config_section, "PeripheralDlaa",
        settings.peripheral_dlaa_enabled
    );
    reshade::set_config_value(
        nullptr, config_section, "PeripheralDlaaScale",
        settings.peripheral_dlaa_scale
    );
    reshade::set_config_value(nullptr, config_section, "RrCenterPreset", settings.rr_center_preset);
    reshade::set_config_value(nullptr, config_section, "RrPeripheralPreset", settings.rr_peripheral_preset);
    reshade::set_config_value(
        nullptr, config_section, "CenterPreset",
        settings.center_preset
    );
    reshade::set_config_value(nullptr, config_section, "FixMotionBlur", settings.fix_motion_blur);
    reshade::set_config_value(
        nullptr, config_section, "CenterSupersampling", settings.center_supersampling
    );
    reshade::set_config_value(nullptr, config_section, "AfwManualCoverage", settings.afw_manual_coverage);
    reshade::set_config_value(nullptr, config_section, "AfwAutomaticCoverage", settings.afw_automatic_coverage);
    reshade::set_config_value(nullptr, config_section, "AfwWarpMargin", settings.afw_warp_margin);
    reshade::set_config_value(
        nullptr, config_section, "PeripheralDlaaPreset",
        settings.peripheral_dlaa_preset
    );
    reshade::set_config_value(
        nullptr, config_section, "Width", settings.width
    );
    reshade::set_config_value(
        nullptr, config_section, "Height", settings.height
    );
    reshade::set_config_value(
        nullptr, config_section, "XOffset", settings.x_offset
    );
    reshade::set_config_value(
        nullptr, config_section, "HeightOffset", settings.height_offset
    );
    reshade::set_config_value(
        nullptr, config_section, "InvertStereoXOffset",
        settings.invert_stereo_x_offset
    );
    reshade::set_config_value(
        nullptr, config_section, "Roundness", settings.roundness
    );
    reshade::set_config_value(
        nullptr,
        config_section,
        "TransitionWidth",
        settings.transition_width
    );
    reshade::set_config_value(
        nullptr, config_section, "AlignmentBorder",
        settings.alignment_border_enabled
    );
    reshade::set_config_value(nullptr, config_section, "AutoStereoAlignment", settings.auto_stereo_alignment);
    reshade::set_config_value(nullptr, config_section, "EyeCalibrationContinuous", settings.eye_calibration_continuous);
    reshade::set_config_value(nullptr, config_section, "EyeIdentityGpu", settings.eye_identity_gpu);
    reshade::set_config_value(nullptr, config_section, "EyeMarkerCalibration", settings.eye_marker_calibration);
    reshade::set_config_value(nullptr, config_section, "EyeCalibrationMethod", unsigned(settings.eye_calibration_method));
    const auto learned = configured_settings();
    reshade::set_config_value(nullptr, config_section, "EyeCalibrationLearnedMethod", learned.eye_calibration_learned_method);
    reshade::set_config_value(nullptr, config_section, "EyeCalibrationLearnedSignature", learned.eye_calibration_learned_signature);
    reshade::set_config_value(nullptr, config_section, "EyeCalibrationLearnedSessions", learned.eye_calibration_learned_sessions);
    reshade::set_config_value(nullptr, config_section, "AlignedHeightOffset", settings.aligned_height_offset);
    reshade::set_config_value(
        nullptr, config_section, "CenterMode",
        static_cast<std::uint32_t>(settings.center_mode)
    );
    reshade::set_config_value(
        nullptr, config_section, "ShowNextJumpTarget", settings.show_next_jump_target);
    reshade::set_config_value(
        nullptr, config_section, "SimulationPattern", settings.simulation_pattern);
    reshade::set_config_value(nullptr, config_section, "ManualStereoMapping", settings.manual_stereo_mapping);
    reshade::set_config_value(nullptr, config_section, "ManualStereoRightFirst", settings.manual_stereo_right_first);
    reshade::set_config_value(nullptr,config_section,"ManualQuadViewAssignment",settings.quad_manual_assignment);
    reshade::set_config_value(nullptr,config_section,"ShowQuadViewNumbers",settings.quad_show_numbers);
    reshade::set_config_value(nullptr,config_section,"QuadSavedSourceCount",settings.quad_saved_source_count);
    for(unsigned i=0;i<8;++i){const auto key="QuadView"+std::to_string(i+1)+"Role";reshade::set_config_value(nullptr,config_section,key.c_str(),settings.quad_saved_roles[i]);}
    reshade::set_config_value(nullptr, config_section, "IndependentOpenXRGaze", settings.independent_openxr_gaze);
    reshade::set_config_value(nullptr, config_section, "GazeFallbackFixedOffset", settings.gaze_fallback_fixed_offset);
    reshade::set_config_value(
        nullptr, config_section, "GazeSmoothingMs",
        settings.gaze_smoothing_ms
    );
    reshade::set_config_value(
        nullptr, config_section, "GazeHoldMs", settings.gaze_hold_ms);
    reshade::set_config_value(
        nullptr, config_section, "GazeQuantizationPixels",
        settings.gaze_quantization_pixels
    );
    reshade::set_config_value(nullptr, config_section, "NrProcessingOrder",
        static_cast<std::uint32_t>(settings.nr_processing_order));
    reshade::set_config_value(
        nullptr, config_section, "NrEnabled", settings.nr_enabled
    );
    reshade::set_config_value(
        nullptr, config_section, "NrFoveated", settings.nr_foveated
    );
    reshade::set_config_value(
        nullptr, config_section, "NrUseSrFoveation",
        settings.nr_use_sr_foveation
    );
    reshade::set_config_value(
        nullptr, config_section, "NrAlignmentBorder",
        settings.nr_alignment_border_enabled
    );
    reshade::set_config_value(nullptr, config_section, "NrWidth", settings.nr_width);
    reshade::set_config_value(nullptr, config_section, "NrHeight", settings.nr_height);
    reshade::set_config_value(
        nullptr, config_section, "NrRoundness", settings.nr_roundness
    );
    reshade::set_config_value(
        nullptr, config_section, "NrTransitionWidth",
        settings.nr_transition_width
    );
    reshade::set_config_value(
        nullptr, config_section, "NrWorkingScale", settings.nr_working_scale
    );
    reshade::set_config_value(nullptr, config_section, "NrPreset", settings.nr_preset);
    reshade::set_config_value(nullptr, config_section, "NrStyle", settings.nr_style);
    reshade::set_config_value(
        nullptr, config_section, "NrIntensity", settings.nr_intensity
    );
    reshade::set_config_value(
        nullptr, config_section, "NrLocalToneStrength",
        settings.nr_local_tone_strength
    );
    reshade::set_config_value(
        nullptr, config_section, "NrLocalStructureStrength",
        settings.nr_local_structure_strength
    );
    reshade::set_config_value(
        nullptr, config_section, "NrSkinStructureStrength",
        settings.nr_skin_structure_strength
    );
    reshade::set_config_value(
        nullptr, config_section, "NrAutomaticMask", settings.nr_automatic_mask
    );
    reshade::set_config_value(
        nullptr, config_section, "NrUiCorrection", settings.nr_ui_correction
    );
    reshade::set_config_value(
        nullptr, config_section, "NrPaperWhiteScale",
        settings.nr_paper_white_scale
    );
    reshade::set_config_value(
        nullptr, config_section, "NrHdrTransferStrength",
        settings.nr_hdr_transfer_strength
    );
    reshade::set_config_value(
        nullptr, config_section, "NrColorStrength", settings.nr_color_strength
    );
    reshade::set_config_value(
        nullptr, config_section, "NrDepthConvention",
        settings.nr_depth_convention
    );
    reshade::set_config_value(
        nullptr, config_section, "NrMotionScaleXMultiplier",
        settings.nr_motion_scale_x_multiplier
    );
    reshade::set_config_value(
        nullptr, config_section, "NrMotionScaleYMultiplier",
        settings.nr_motion_scale_y_multiplier
    );
    reshade::set_config_value(nullptr, config_section, "NrPasses", settings.nr_passes);
    for (std::size_t i = 0; i < settings.nr_extra_passes.size(); ++i) {
        const auto& pass = settings.nr_extra_passes[i];
        const auto key = [i](const char* name) { return "NrPass" + std::to_string(i + 2U) + name; };
        reshade::set_config_value(nullptr, config_section, key("SameAsPass1").c_str(), pass.same_as_pass1);
        reshade::set_config_value(nullptr, config_section, key("Style").c_str(), pass.style);
        reshade::set_config_value(nullptr, config_section, key("Intensity").c_str(), pass.intensity);
        reshade::set_config_value(nullptr, config_section,
            key("LocalStructureStrength").c_str(), pass.local_structure_strength);
        reshade::set_config_value(nullptr, config_section,
            key("LocalToneStrength").c_str(), pass.local_tone_strength);
    }
}

void draw_sr_controls(Settings& settings, bool& changed) {
    const bool quad=quad_view_snapshot().active!=0;
    static bool size_drafts_initialized{};
    static bool editing_width{};
    static bool editing_height{};
    static bool editing_peripheral_scale{};
    static float width_draft{};
    static float height_draft{};
    static float peripheral_scale_draft{};
    if (!size_drafts_initialized) {
        width_draft = settings.width;
        height_draft = settings.height;
        peripheral_scale_draft = settings.peripheral_dlaa_scale;
        size_drafts_initialized = true;
    }
    const bool rr = diagnostic_snapshot(DiagnosticApi::d3d12).reconstruction_feature == 13;
    const auto preset_combo = [&changed, rr](
        const char* const label,
        std::uint32_t& value,
        const bool allow_game_default
    ) {
        const std::uint32_t values[]{0U, rr ? 4U : 5U, rr ? 5U : 10U, rr ? 6U : 11U, 12U, 13U};
        const char* labels[]{
            "Game/default",
            rr ? "D" : "E (Fastest)",
            rr ? "E" : "J",
            rr ? "F" : "K",
            "L",
            "M",
        };
        const int first = (rr || allow_game_default) ? 0 : 1;
        int selected{};
        const auto count = rr ? 4 : static_cast<int>(std::size(values));
        for (int index = first; index < count; ++index) {
            if (values[index] == value) {
                selected = index - first;
                break;
            }
        }
        if (ImGui::Combo(label, &selected, labels + first, count - first)) {
            value = values[first + selected];
            changed = true;
        }
    };
    changed |= ImGui::Checkbox(quad?"Enable quad-view DLSS-SR":"Enable foveated DLSS-SR", &settings.enabled);
    ImGui::SameLine();
    ImGui::TextDisabled("(Alt+Shift+/)");
    preset_combo(rr ? "Center RR preset" : "Center preset", rr ? settings.rr_center_preset : settings.center_preset, true);
    if (!rr) {
        changed |= ImGui::Checkbox("Fix motion-vector blur", &settings.fix_motion_blur);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip(
            "DX12 DLSS-SR with input-resolution motion vectors.\n"
            "Copies the center motion region to zero offset on the GPU. Adds GPU work.");
        ImGui::TextDisabled("(Use if preset causes blurriness)");
    }
    static float supersampling_draft = 1.0F;
    static bool editing_supersampling{};
    if (!editing_supersampling) supersampling_draft = settings.center_supersampling;
    if (ImGui::SliderFloat("Center supersampling", &supersampling_draft,
            1.0F, 2.0F, "%.2fx", ImGuiSliderFlags_AlwaysClamp)) {
        editing_supersampling = true;
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        settings.center_supersampling = supersampling_draft;
        editing_supersampling = false;
        changed = true;
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip(
        "Enlarges center DLSS output, then area-downsamples to its original size.\n"
        "Minimum output is the DLSS input resolution or 32 pixels per dimension.\n"
        "1.00x is off; 2.00x uses four times the center output pixels.\n"
        "Applies on release. Output-resolution motion vectors are point-resampled with output displacement scaling.");
    ImGui::TextDisabled("Area downsampling; 1.00x is off");

    changed |= ImGui::Checkbox(
        quad?"Override peripheral views":"Peripheral DLSS",
        &settings.peripheral_dlaa_enabled
    );
    if (!editing_peripheral_scale) {
        peripheral_scale_draft = settings.peripheral_dlaa_scale;
    }
    if (settings.peripheral_dlaa_enabled) {
        preset_combo(
            "Peripheral preset",
            rr ? settings.rr_peripheral_preset : settings.peripheral_dlaa_preset,
            false
        );
        if (ImGui::SliderFloat(
            "Periphery scale",
            &peripheral_scale_draft,
            0.20F,
            1.0F,
            "%.2fx",
            ImGuiSliderFlags_AlwaysClamp
        )) {
            editing_peripheral_scale = true;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            settings.peripheral_dlaa_scale = peripheral_scale_draft;
            editing_peripheral_scale = false;
            changed = true;
        }
        ImGui::TextDisabled(
            "20%-100% of the game's DLSS input width and height; default 75%"
        );
    }
    if(quad){
        ImGui::TextWrapped("Assigned center views use the center preset and supersampling over the full view. Peripheral views use the peripheral preset and input scale over the full view; disabling the override keeps the game's peripheral DLSS.");
        return;
    }
    int center_mode = static_cast<int>(settings.center_mode);
    if (ImGui::Combo(
            "Foveation center",
            &center_mode,
            "Fixed\0Runtime gaze (OpenXR / OpenVR / LibOVR)\0Simulated gaze (debug)\0"
        )) {
        settings.center_mode = static_cast<FoveationCenterMode>(center_mode);
        changed = true;
    }
    if (gaze_fallback_preview_enabled(settings)) ImGui::TextUnformatted("Previewing fallback placement.");
    else if (settings.center_mode == FoveationCenterMode::openxr_gaze) {
        const auto gaze = gaze_diagnostics();
        const char* unavailable{};
        if (!gaze.layer_present)
            unavailable = "Eye tracking unavailable: no active OpenXR layer or supported OpenVR/LibOVR adapter. Using fixed placement.";
        else if (!gaze.abi_compatible)
            unavailable = "Eye tracking unavailable: update the OpenXR layer to match this add-on.";
        else if ((gaze.status_flags & CHEEKY_GAZE_STATUS_SYSTEM_SUPPORTED) == 0U)
            unavailable = "Eye tracking not detected. Using fixed placement.";
        else if ((gaze.status_flags & CHEEKY_GAZE_STATUS_GAZE_VALID) == 0U)
            unavailable = "No valid eye-tracking signal. Using fixed fallback.";
        else if (!gaze.using_gaze)
            unavailable = "Eye tracking is not driving foveation: waiting for eye mapping.";
        if (unavailable != nullptr) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0F, 0.25F, 0.25F, 1.0F));
            ImGui::TextWrapped("%s", unavailable);
            ImGui::PopStyleColor();
        }
    }
    changed |= ImGui::Checkbox("Automatic stereo alignment", &settings.auto_stereo_alignment);
    if (settings.auto_stereo_alignment) {
        ImGui::TextDisabled("Aligns fixed placement and the fallback when gaze is unavailable.");
        const auto source = gaze_diagnostics().alignment_source;
        ImGui::TextDisabled("Latest alignment: %s", source == 4U ? "LibOVR" : source == 3U ? "OpenVR" : source == 2U ? "OpenXR" :
            source == 1U ? "Streamline projection" : "Manual fallback");
    }
    if (settings.center_mode != FoveationCenterMode::fixed) {
        ImGui::TextDisabled("Gaze uses the active OpenXR layer or OpenVR/LibOVR adapter; alignment needs no eye tracker.");
    }
    if (settings.center_mode == FoveationCenterMode::simulated_gaze) {
        int pattern = static_cast<int>(settings.simulation_pattern);
        if (ImGui::Combo("Simulation pattern", &pattern,
            "Figure eight (8 s)\0Slow sweep (20 s)\0Jump every 2 s\0Jump every 8 s\0Tracking loss\0Hold center\0")) {
            settings.simulation_pattern = static_cast<std::uint32_t>(pattern);
            changed = true;
        }
        ImGui::TextDisabled("Patterns restart when changed. Enable the red border to inspect motion.");
        if (pattern == 4) ImGui::TextDisabled("Moves for 4 s, loses tracking for 1 s, then recovers.");
        if (pattern == 2 || pattern == 3) changed |= ImGui::Checkbox("Show next jump target (green)", &settings.show_next_jump_target);
        if (pattern == 2 || pattern == 3) ImGui::TextDisabled("Jumps between center and four corners; gaze smoothing still applies.");
    }
    if (!editing_width) width_draft = settings.width;
    if (ImGui::SliderFloat(
        "Fovea width",
        &width_draft,
        0.20F,
        1.0F,
        "%.2f",
        ImGuiSliderFlags_AlwaysClamp
    )) {
        editing_width = true;
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        settings.width = width_draft;
        editing_width = false;
        changed = true;
    }
    if (!editing_height) height_draft = settings.height;
    if (ImGui::SliderFloat(
        "Fovea height",
        &height_draft,
        0.20F,
        1.0F,
        "%.2f",
        ImGuiSliderFlags_AlwaysClamp
    )) {
        editing_height = true;
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
        settings.height = height_draft;
        editing_height = false;
        changed = true;
    }
    if (has_multiple_stereo_views() && !settings.auto_stereo_alignment &&
        settings.center_mode == FoveationCenterMode::fixed) {
        ImGui::TextDisabled(
            "Applies equal and opposite X offsets to the two stereo views."
        );
        changed |= ImGui::SliderFloat(
            "Stereo X offset",
            &settings.x_offset,
            -1.0F,
            1.0F,
            "%.2f",
            ImGuiSliderFlags_AlwaysClamp
        );
    }
    if (!settings.auto_stereo_alignment && has_multiple_stereo_views() && ImGui::TreeNode("Stereo mapping override")) {
        changed |= ImGui::Checkbox("Invert stereo eye order", &settings.invert_stereo_x_offset);
        ImGui::TextDisabled("For packed layouts with reversed eye order; normally leave off.");
        ImGui::TreePop();
    }
    if (settings.center_mode == FoveationCenterMode::fixed) {
        changed |= ImGui::SliderFloat("Height offset",
            settings.auto_stereo_alignment ? &settings.aligned_height_offset : &settings.height_offset,
            -1.0F, 1.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::TextDisabled("Negative moves up, positive moves down.");
    }
    changed |= ImGui::SliderFloat(
        "Roundness",
        &settings.roundness,
        0.0F,
        1.0F,
        "%.2f",
        ImGuiSliderFlags_AlwaysClamp
    );
    ImGui::TextDisabled("Cosmetic only; no performance impact.");
    changed |= ImGui::SliderFloat(
        "Transition width",
        &settings.transition_width,
        0.0F,
        0.30F,
        "%.3f",
        ImGuiSliderFlags_AlwaysClamp
    );
    changed |= ImGui::Checkbox(
        "Show 5 px red alignment border",
        &settings.alignment_border_enabled
    );
    if (ImGui::TreeNode("OpenXR input compatibility")) {
        changed |= ImGui::Checkbox("Independent OpenXR gaze (restart application required)", &settings.independent_openxr_gaze);
        ImGui::TextWrapped("For hosts without OpenXR input only. After 90 frames, lets the layer attach gaze actions. A host that initializes input later cannot attach its own actions until restart.");
        ImGui::TreePop();
    }
    if ((settings.center_mode == FoveationCenterMode::openxr_gaze ||
         settings.center_mode == FoveationCenterMode::simulated_gaze) &&
        ImGui::TreeNode("Advanced eye tracking")) {
        changed |= ImGui::SliderFloat(
            "Gaze smoothing",
            &settings.gaze_smoothing_ms,
            0.0F,
            100.0F,
            "%.0f ms",
            ImGuiSliderFlags_AlwaysClamp
        );
        changed |= ImGui::SliderFloat(
            "Hold gaze on signal loss",
            &settings.gaze_hold_ms,
            0.0F,
            1000.0F,
            "%.0f ms",
            ImGuiSliderFlags_AlwaysClamp
        );
        ImGui::TextDisabled(
            "Covers blinks; longer loss returns to fixed placement."
        );
        changed |= ImGui::SliderFloat("Fallback Fixed Offset", &settings.gaze_fallback_fixed_offset,
            -1.0F, 1.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        changed |= ImGui::Checkbox("Preview fallback", &settings.preview_gaze_fallback);
        ImGui::TextDisabled("Negative moves the tracking-loss position up.");
        int quantization = static_cast<int>(
            settings.gaze_quantization_pixels
        );
        if (ImGui::SliderInt(
                "Crop origin quantization",
                &quantization,
                1,
                64,
                "%d px",
                ImGuiSliderFlags_AlwaysClamp
            )) {
            settings.gaze_quantization_pixels = static_cast<std::uint32_t>(
                quantization
            );
            changed = true;
        }
        ImGui::TreePop();
    }

    ImGui::Spacing();
    if (ImGui::Button("Reset DLSS-SR defaults", ImVec2(0.0F, 0.0F))) {
        settings.d3d12_lower_hook = Settings{}.d3d12_lower_hook;
        const Settings defaults{};
        settings.enabled = defaults.enabled;
        settings.peripheral_dlaa_enabled = defaults.peripheral_dlaa_enabled;
        settings.peripheral_dlaa_scale = defaults.peripheral_dlaa_scale;
        settings.rr_center_preset = defaults.rr_center_preset;
        settings.rr_peripheral_preset = defaults.rr_peripheral_preset;
        settings.center_preset = defaults.center_preset;
        settings.fix_motion_blur = defaults.fix_motion_blur;
        settings.center_supersampling = defaults.center_supersampling;
        supersampling_draft = defaults.center_supersampling;
        editing_supersampling = false;
        settings.peripheral_dlaa_preset = defaults.peripheral_dlaa_preset;
        peripheral_scale_draft = defaults.peripheral_dlaa_scale;
        editing_peripheral_scale = false;
        settings.width = defaults.width;
        settings.height = defaults.height;
        settings.x_offset = defaults.x_offset;
        settings.height_offset = defaults.height_offset;
        settings.invert_stereo_x_offset = defaults.invert_stereo_x_offset;
        settings.roundness = defaults.roundness;
        settings.transition_width = defaults.transition_width;
        settings.alignment_border_enabled = defaults.alignment_border_enabled;
        settings.center_mode = defaults.center_mode;
        settings.auto_stereo_alignment = defaults.auto_stereo_alignment;
        settings.aligned_height_offset = defaults.aligned_height_offset;
        settings.show_next_jump_target = defaults.show_next_jump_target;
        settings.simulation_pattern = defaults.simulation_pattern;
        settings.manual_stereo_mapping = defaults.manual_stereo_mapping;
        settings.manual_stereo_right_first = defaults.manual_stereo_right_first;
        settings.independent_openxr_gaze = defaults.independent_openxr_gaze;
        settings.gaze_fallback_fixed_offset = defaults.gaze_fallback_fixed_offset;
        settings.preview_gaze_fallback = false;
        settings.gaze_smoothing_ms = defaults.gaze_smoothing_ms;
        settings.gaze_hold_ms = defaults.gaze_hold_ms;
        settings.gaze_quantization_pixels =
            defaults.gaze_quantization_pixels;
        width_draft = defaults.width;
        height_draft = defaults.height;
        editing_width = false;
        editing_height = false;
        changed = true;
    }
}

// Commit on release: each tuning change recreates that pass's NGX feature.
void pass_slider(const char* const label, float& value, const float high, bool& changed) {
    static ImGuiID editing{};
    static float draft{};
    const auto id = ImGui::GetID(label);
    float shown = editing == id ? draft : value;
    if (ImGui::SliderFloat(label, &shown, 0.0F, high, "%.2f", ImGuiSliderFlags_AlwaysClamp)) {
        draft = shown;
        editing = id;
    }
    if (ImGui::IsItemDeactivatedAfterEdit() && editing == id) {
        value = draft;
        editing = 0;
        changed = true;
    }
}

void draw_nr_extra_pass(Settings& settings, const std::uint32_t number, bool& changed) {
    auto& pass = settings.nr_extra_passes[number - 2U];
    const auto label = "Pass " + std::to_string(number) + " settings";
    if (!ImGui::TreeNode(label.c_str())) return;
    if (ImGui::Checkbox("Same as pass 1", &pass.same_as_pass1)) {
        // Start editing from pass 1's values.
        if (!pass.same_as_pass1) pass = {false, settings.nr_style, settings.nr_intensity,
            settings.nr_local_structure_strength, settings.nr_local_tone_strength};
        changed = true;
    }
    const bool same = pass.same_as_pass1;
    auto shown = same ? nr_pass1_tuning(settings) : pass;
    ImGui::BeginDisabled(same);
    int style = static_cast<int>(shown.style);
    if (ImGui::Combo("DLSS-NR style", &style, "Standard\0Natural\0Cinematic\0")) {
        shown.style = static_cast<std::uint32_t>(style);
        changed = true;
    }
    pass_slider("Intensity", shown.intensity, 1.0F, changed);
    pass_slider("Local structure strength", shown.local_structure_strength, 2.0F, changed);
    pass_slider("Local tone strength", shown.local_tone_strength, 2.0F, changed);
    ImGui::EndDisabled();
    if (!same) pass = shown;
    ImGui::TreePop();
}

void draw_nr_pass_controls(Settings& settings, bool& changed) {
    ImGui::SeparatorText("Model passes");
    int passes = static_cast<int>(std::clamp(settings.nr_passes, 1U, max_nr_passes)) - 1;
    if (ImGui::Combo("Model passes", &passes, "1\0" "2\0" "3\0")) {
        settings.nr_passes = static_cast<std::uint32_t>(passes) + 1U;
        changed = true;
    }
    ImGui::TextDisabled("Each extra pass refines the previous one and costs about one more NR evaluation.");
    for (std::uint32_t number = 2U; number <= settings.nr_passes; ++number)
        draw_nr_extra_pass(settings, number, changed);
}

void draw_nr_controls(Settings& settings, bool& changed) {
    const bool quad=quad_view_snapshot().active!=0;
    struct GeometryDrafts {
        bool initialized{};
        bool editing_width{};
        bool editing_height{};
        bool editing_working_scale{};
        float width{};
        float height{};
        float working_scale{};
        float intensity{}, local_tone{}, local_structure{}, skin_structure{};
        bool editing_intensity{}, editing_local_tone{}, editing_local_structure{}, editing_skin_structure{};
    };
    static GeometryDrafts drafts;
    if (!drafts.initialized) {
        drafts.width = settings.nr_width;
        drafts.height = settings.nr_height;
        drafts.working_scale = settings.nr_working_scale;
        drafts.initialized = true;
    }
    const auto deferred_slider = [&changed](
        const char* const label,
        float& committed,
        float& draft,
        bool& editing,
        const float minimum,
        const float maximum,
        const char* const format
    ) {
        if (!editing) draft = committed;
        if (ImGui::SliderFloat(
                label,
                &draft,
                minimum,
                maximum,
                format,
                ImGuiSliderFlags_AlwaysClamp
            )) {
            editing = true;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            committed = draft;
            editing = false;
            changed = true;
        }
    };

    if(quad)ImGui::TextWrapped("Quad mode applies NR over the full assigned center views only. D3D11 requires DX12 Transport.");
    if(!quad){
    changed |= ImGui::Checkbox("Foveated DLSS-NR", &settings.nr_foveated);
    if (settings.nr_foveated) {
        ImGui::TextDisabled("Uses the shared gaze/alignment center, even with SR disabled.");
        changed |= ImGui::Checkbox(
            "Use DLSS-SR size and shape",
            &settings.nr_use_sr_foveation
        );
        if (settings.nr_use_sr_foveation) {
            ImGui::TextDisabled(
                "Width, height, roundness, and transition follow DLSS-SR."
            );
        } else {
            deferred_slider(
                "NR fovea width",
                settings.nr_width,
                drafts.width,
                drafts.editing_width,
                0.20F,
                1.0F,
                "%.2f"
            );
            deferred_slider(
                "NR fovea height",
                settings.nr_height,
                drafts.height,
                drafts.editing_height,
                0.20F,
                1.0F,
                "%.2f"
            );
            changed |= ImGui::SliderFloat(
                "NR roundness", &settings.nr_roundness,
                0.0F, 1.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp
            );
            ImGui::TextDisabled("Cosmetic only; no performance impact.");
            changed |= ImGui::SliderFloat(
                "NR transition width", &settings.nr_transition_width,
                0.0F, 0.30F, "%.3f", ImGuiSliderFlags_AlwaysClamp
            );
        }
    }
    if (settings.nr_foveated) {
        changed |= ImGui::Checkbox(
            "Show 5 px green alignment border",
            &settings.nr_alignment_border_enabled
        );
    }

    }
    ImGui::SeparatorText("Neural rendering");
    int preset = static_cast<int>(settings.nr_preset);
    if (ImGui::Combo("DLSS-NR preset", &preset, "Default\0Preset A (Original)\0Preset B (Faster)\0")) {
        settings.nr_preset = static_cast<std::uint32_t>(preset);
        changed = true;
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Shared by all model passes. Preset B requires NR 310.9.16 or newer.");
    int order = static_cast<int>(settings.nr_processing_order);
    if (ImGui::Combo("Rendering order", &order, "After upscaling\0Before upscaling\0")) {
        settings.nr_processing_order = nr_processing_order(static_cast<std::uint32_t>(order));
        changed = true;
    }
    ImGui::TextWrapped("Before upscaling is experimental: it trades potential image quality for reduced NR workload. Working scale applies to the selected region at the chosen processing resolution.");
    deferred_slider(
        "Working scale",
        settings.nr_working_scale,
        drafts.working_scale,
        drafts.editing_working_scale,
        0.10F,
        1.0F,
        "%.2f"
    );
    int style = static_cast<int>(settings.nr_style);
    if (ImGui::Combo(
            "DLSS-NR style",
            &style,
            "Standard\0Natural\0Cinematic\0"
        )) {
        settings.nr_style = static_cast<std::uint32_t>(style);
        changed = true;
    }
    deferred_slider(
        "Intensity", settings.nr_intensity, drafts.intensity, drafts.editing_intensity,
        0.0F, 1.0F, "%.2f"
    );
    ImGui::TextDisabled("0 = no model edit, 1 = full model edit.");
    if (ImGui::TreeNode("Additional settings")) {
        deferred_slider(
            "Local tone strength", settings.nr_local_tone_strength, drafts.local_tone, drafts.editing_local_tone,
            0.0F, 2.0F, "%.2f"
        );
        deferred_slider(
            "Local structure strength", settings.nr_local_structure_strength, drafts.local_structure, drafts.editing_local_structure,
            0.0F, 2.0F, "%.2f"
        );
        changed |= ImGui::Checkbox(
            "Automatic mask", &settings.nr_automatic_mask
        );
        if (settings.nr_automatic_mask) deferred_slider(
            "Skin structure strength", settings.nr_skin_structure_strength, drafts.skin_structure, drafts.editing_skin_structure,
            0.0F, 2.0F, "%.2f"
        );
        if (dlss_nr_snapshot().hdr_input) {
            changed |= ImGui::SliderFloat(
                "Paper white scale", &settings.nr_paper_white_scale,
                0.01F, 8.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp
            );
        }
        changed |= ImGui::SliderFloat(
            "Transfer strength", &settings.nr_hdr_transfer_strength,
            0.0F, 2.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp
        );
        changed |= ImGui::SliderFloat(
            "Color strength", &settings.nr_color_strength,
            0.0F, 2.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp
        );
        int depth = static_cast<int>(settings.nr_depth_convention);
        if (ImGui::Combo(
                "Depth convention", &depth,
                "Use game NGX flags\0Normal depth\0Reversed depth\0"
            )) {
            settings.nr_depth_convention = static_cast<std::uint32_t>(depth);
            changed = true;
        }
        changed |= ImGui::SliderFloat(
            "Motion scale X multiplier", &settings.nr_motion_scale_x_multiplier,
            -4.0F, 4.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp
        );
        changed |= ImGui::SliderFloat(
            "Motion scale Y multiplier", &settings.nr_motion_scale_y_multiplier,
            -4.0F, 4.0F, "%.2f", ImGuiSliderFlags_AlwaysClamp
        );
        ImGui::TreePop();
    }
    draw_nr_pass_controls(settings, changed);
    if (ImGui::Button("Reset DLSS-NR history / retry runtime")) {
        reset_dlss_nr();
    }
    ImGui::SameLine();
    if (ImGui::Button("Reset DLSS-NR defaults")) {
        const Settings defaults{};
        settings.nr_enabled = defaults.nr_enabled;
        settings.nr_foveated = defaults.nr_foveated;
        settings.nr_use_sr_foveation = defaults.nr_use_sr_foveation;
        settings.nr_alignment_border_enabled =
            defaults.nr_alignment_border_enabled;
        settings.nr_width = defaults.nr_width;
        settings.nr_height = defaults.nr_height;
        settings.nr_roundness = defaults.nr_roundness;
        settings.nr_transition_width = defaults.nr_transition_width;
        settings.nr_processing_order = defaults.nr_processing_order;
        settings.nr_working_scale = defaults.nr_working_scale;
        settings.nr_preset = defaults.nr_preset;
        settings.nr_style = defaults.nr_style;
        settings.nr_intensity = defaults.nr_intensity;
        settings.nr_local_tone_strength = defaults.nr_local_tone_strength;
        settings.nr_local_structure_strength = defaults.nr_local_structure_strength;
        settings.nr_skin_structure_strength = defaults.nr_skin_structure_strength;
        settings.nr_automatic_mask = defaults.nr_automatic_mask;
        settings.nr_ui_correction = defaults.nr_ui_correction;
        settings.nr_paper_white_scale = defaults.nr_paper_white_scale;
        settings.nr_hdr_transfer_strength = defaults.nr_hdr_transfer_strength;
        settings.nr_color_strength = defaults.nr_color_strength;
        settings.nr_depth_convention = defaults.nr_depth_convention;
        settings.nr_motion_scale_x_multiplier =
            defaults.nr_motion_scale_x_multiplier;
        settings.nr_motion_scale_y_multiplier =
            defaults.nr_motion_scale_y_multiplier;
        settings.nr_passes = defaults.nr_passes;
        settings.nr_extra_passes = defaults.nr_extra_passes;
        drafts.width = defaults.nr_width;
        drafts.height = defaults.nr_height;
        drafts.working_scale = defaults.nr_working_scale;
        drafts.editing_width = false;
        drafts.editing_height = false;
        drafts.editing_working_scale = false;
        reset_dlss_nr();
        changed = true;
    }
}

void draw_settings_overlay(reshade::api::effect_runtime*) {
    auto settings = current_settings();
    diagnostic_note_frame_rate(
        ImGui::GetIO().Framerate,
        settings.enabled || settings.nr_enabled
    );
    bool changed{};

    ImGui::TextDisabled("Cheeky Foveated DLSS v" CHEEKY_VERSION);
    ImGui::Separator();
    ImGui::TextUnformatted("Changes apply live, except the DLSS hook path (restart required).");
    ImGui::TextDisabled("DX12 Transport enables DX12 features for DX11 games.");
    changed |= ImGui::Checkbox("Use lower DLSS hook (DX12)", &settings.d3d12_lower_hook);
    ImGui::TextDisabled("Off selects the higher call. Restart the game after changing this.");
    ImGui::Text("Active DLSS hook: %s", d3d12_lower_hook_enabled() ? "Lower" : "Higher");
    if (d3d12_hook_restart_required(settings.d3d12_lower_hook))
        ImGui::TextUnformatted("DLSS hook change saved for next game restart.");
    int d3d11_path = settings.d3d11_use_d3d12_transport ? 1 : 0;
    if (ImGui::Combo(
            "DX11 game processing path",
            &d3d11_path,
            "DX11 Direct\0DX12 Transport\0"
        )) {
        settings.d3d11_use_d3d12_transport = d3d11_path == 1;
        changed = true;
    }

    ImGui::Spacing();
    if (ImGui::CollapsingHeader("Stereo / Gaze")) {
        ImGui::SeparatorText("Quad view assignment");
        changed|=ImGui::Checkbox("Show view numbers",&settings.quad_show_numbers);
        int quad_mode=settings.quad_manual_assignment?1:0;
        if(ImGui::Combo("Quad assignment mode",&quad_mode,"Automatic\0Manual\0")){settings.quad_manual_assignment=quad_mode==1;changed=true;}
        const auto quad=quad_view_snapshot();
        if(quad.active){
            if(quad_is_app_snapshot(quad))ImGui::TextWrapped("The game composites four DLSS views before OpenXR. Default order: Periphery Left, Center Left, Periphery Right, Center Right. Frame generation uses the two periphery views' depth and motion for the whole eye.");
            ImGui::TextWrapped("Small numbers repeat across each view. Manual roles are saved by view number and restored when the source count matches. Check labels if the game's order changes.");
            for(const auto& source:quad.sources)if(source.dlss_view){const auto label="View "+std::to_string(source.number);int selected=int(source.manual_role);
                if(!settings.quad_manual_assignment){unsigned role{};
                    if(quad.status==2)for(const auto& view:quad.views)if(view.dlss_view==source.dlss_view&&view.registration_generation==source.registration_generation)role=view.view_index+1;
                    ImGui::Text("%s: %s",label.c_str(),quad_role_name(role));continue;}
                if(ImGui::Combo(label.c_str(),&selected,"Unassigned\0Periphery Left\0Periphery Right\0Center Left\0Center Right\0")&&
                    quad_view_assign(quad.session_generation,source.number,unsigned(selected),source.dlss_view,source.registration_generation)){
                    const auto assigned=quad_view_snapshot();settings.quad_saved_roles={};settings.quad_saved_source_count=0;
                    for(const auto& entry:assigned.sources)if(entry.dlss_view&&entry.number&&entry.number<=8){
                        settings.quad_saved_roles[entry.number-1]=entry.manual_role;++settings.quad_saved_source_count;}
                    changed=true;}
            }
            if(ImGui::Button("Reset quad assignments")){settings.quad_saved_roles={};settings.quad_saved_source_count=0;changed=true;
                quad_view_configure(settings.quad_manual_assignment,settings.quad_show_numbers,settings.quad_saved_roles.data(),0);quad_view_recalibrate();}
        }else{
        ImGui::SeparatorText("Stereo Eye Mapping");
        // On also for a file that maps the eyes by hand, so Manual stays in view.
        bool legacy = settings.eye_marker_calibration || settings.manual_stereo_mapping;
        if (ImGui::Checkbox("Use marker calibration (Legacy)", &legacy)) {
            settings.eye_marker_calibration = legacy;
            if (!legacy) settings.manual_stereo_mapping = false;
            eye_calibration_enable(marker_calibration_wanted(settings));
            changed = true;
        }
        if (!legacy)
            ImGui::TextWrapped("Off: the eye identity checks decide which image is which eye, no markers drawn. Turn on if the focus area sits wrong in a game.");
        if (legacy) {
        int method = settings.manual_stereo_mapping ? 4 : int(settings.eye_calibration_method);
        if (ImGui::Combo("Marker method", &method, "Auto\0Standard corners\0Timing tolerant corners\0Full crop search\0Manual\0")) {
            settings.manual_stereo_mapping = method == 4;
            settings.eye_marker_calibration = true;
            if (method != 4) settings.eye_calibration_method = static_cast<EyeCalibrationMethod>(method);
            eye_calibration_enable(marker_calibration_wanted(settings));
            changed = true;
        }
        ImGui::BeginDisabled(!settings.manual_stereo_mapping);
        changed |= ImGui::Checkbox("First DLSS view is right eye", &settings.manual_stereo_right_first);
        ImGui::EndDisabled();
        if (settings.manual_stereo_mapping)
            ImGui::TextWrapped("Manual assumes full-eye images with matching XR coordinates: no crop, flip or projection changes. Off means left eye first. Check both eyes and image edges with the red border.");
        ImGui::BeginDisabled(settings.manual_stereo_mapping);
        ImGui::Text("Learned starting method: %s", settings.eye_calibration_learned_method ?
            eye_calibration_method_name(static_cast<EyeCalibrationMethod>(settings.eye_calibration_learned_method)) : "Not learned yet");
        if (settings.eye_calibration_learned_method == 2 && settings.eye_calibration_learned_sessions < 2)
            ImGui::TextWrapped("Timing preference needs confirmation on another launch; Auto will start with standard corners.");
        ImGui::Text("Active method: %s", eye_calibration_method_name(eye_calibration_stats().active_method));
        if (ImGui::Button("Reset learned calibration method")) {
            set_eye_calibration_learning(0, 0, 0); eye_calibration_recalibrate();
        }
        if (settings.eye_calibration_method == EyeCalibrationMethod::full ||
            (settings.eye_calibration_method == EyeCalibrationMethod::automatic && eye_calibration_stats().active_method == EyeCalibrationMethod::full)) {
            changed |= ImGui::Checkbox("Continuously validate eye calibration", &settings.eye_calibration_continuous);
            if (!settings.eye_calibration_continuous)
                ImGui::TextWrapped("Recalibrates only when views, dimensions, submission bounds, or the VR session change. Same-view eye swaps and image crop changes are not detected.");
        }
        if (ImGui::Button("Recalibrate now")) eye_calibration_recalibrate();
        ImGui::EndDisabled();
        } // legacy
        }
    }
    if (ImGui::CollapsingHeader("DLSS-SR", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (ImGui::TreeNodeEx(
                "Controls##dlss_sr",
                ImGuiTreeNodeFlags_DefaultOpen
            )) {
            draw_sr_controls(settings, changed);
            ImGui::TreePop();
        }
        if (ImGui::TreeNodeEx(
                "Performance##dlss_sr",
                ImGuiTreeNodeFlags_DefaultOpen
            )) {
            draw_performance();
            ImGui::TreePop();
        }
    }

    if (ImGui::CollapsingHeader(
            "DLSS-NR (Experimental)", ImGuiTreeNodeFlags_DefaultOpen
        )) {
        changed |= ImGui::Checkbox(
            "Enable DLSS-NR (DLSS 5)", &settings.nr_enabled
        );
        ImGui::SameLine();
        ImGui::TextDisabled("(Alt+Shift+>)");
        ImGui::TextDisabled(
            "Requires nvngx_dlssnr.dll beside this add-on and a DX12 processing path."
        );
        if (ImGui::TreeNodeEx(
                "Controls##dlss_nr",
                ImGuiTreeNodeFlags_DefaultOpen
            )) {
            draw_nr_controls(settings, changed);
            ImGui::TreePop();
        }
        if (settings.nr_enabled) {
            if (ImGui::TreeNodeEx(
                    "Performance##dlss_nr",
                    ImGuiTreeNodeFlags_DefaultOpen
                )) {
                draw_nr_performance();
                ImGui::TreePop();
            }
        }
    }

    if (changed) {
        update_settings(settings);
        save_settings_to_reshade(settings);
    }

    draw_support_report(addon_module.load(std::memory_order_acquire));

    if (ImGui::CollapsingHeader(
            "Diagnostics",
            ImGuiTreeNodeFlags_DefaultOpen
    )) {
        draw_eye_calibration_diagnostics();
        draw_openxr_gaze_diagnostics();
        ImGui::Spacing();
        const auto& d3d11 = displayed_diagnostics(DiagnosticApi::d3d11);
        const auto& d3d12 = displayed_diagnostics(DiagnosticApi::d3d12);
        const bool d3d11_active = d3d11.evaluate_calls != 0U;
        const bool d3d12_active = d3d12.evaluate_calls != 0U;
        if (d3d11_active) {
            draw_api_diagnostics("Direct3D 11", DiagnosticApi::d3d11);
        }
        if (d3d11_active && d3d12_active) ImGui::Spacing();
        if (d3d12_active) {
            draw_api_diagnostics("Direct3D 12", DiagnosticApi::d3d12);
        }
        if (!d3d11_active && !d3d12_active) {
            ImGui::TextDisabled("Waiting for the first DLSS evaluation.");
        }
    }
}

void on_present(
    reshade::api::command_queue* const queue,
    reshade::api::swapchain*,
    const reshade::api::rect*,
    const reshade::api::rect*,
    std::uint32_t,
    const reshade::api::rect*
) {
    eye_calibration_tick();
    static std::uint64_t saved_learning_revision{};
    const auto learning_revision = eye_calibration_learning_revision();
    if (saved_learning_revision != learning_revision) {
        saved_learning_revision = learning_revision;
        save_settings_to_reshade(configured_settings());
    }
    if (queue != nullptr && queue->get_device() != nullptr &&
        queue->get_device()->get_api() == reshade::api::device_api::d3d12) {
        note_d3d12_present(
            reinterpret_cast<ID3D12CommandQueue*>(queue->get_native())
        );
    }
    auto settings = configured_settings();
    const bool down =
        (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 &&
        (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 &&
        (GetAsyncKeyState(VK_OEM_2) & 0x8000) != 0;
    const bool was_down = toggle_hotkey_down.exchange(
        down, std::memory_order_acq_rel
    );
    if (down && !was_down) {
        settings.enabled = !settings.enabled;
        update_settings(settings);
        save_settings_to_reshade(settings);
        trace_event(
            "Foveated DLSS hotkey Alt+Shift+/ toggled enabled=%s",
            settings.enabled ? "yes" : "no"
        );
    }
    // '>' is Shift+period on the same keyboard layout as the existing shortcut.
    const bool nr_down =
        (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 &&
        (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 &&
        (GetAsyncKeyState(VK_OEM_PERIOD) & 0x8000) != 0;
    const bool nr_was_down = nr_toggle_hotkey_down.exchange(
        nr_down, std::memory_order_acq_rel
    );
    if (nr_down && !nr_was_down) {
        settings.nr_enabled = !settings.nr_enabled;
        update_settings(settings);
        save_settings_to_reshade(settings);
        trace_event("DLSS-NR hotkey Alt+Shift+> toggled enabled=%s",
            settings.nr_enabled ? "yes" : "no");
    }
}

std::uint64_t gaze_resource_identity(reshade::api::resource resource) {
    if (!resource.handle) return 0;
    auto* object = reinterpret_cast<IUnknown*>(resource.handle);
    IUnknown* identity{};
    if (FAILED(object->QueryInterface(IID_PPV_ARGS(&identity)))) return 0;
    const auto result = reinterpret_cast<std::uint64_t>(identity);
    identity->Release();
    return result;
}

bool gaze_copy_region(reshade::api::device* device, reshade::api::resource resource,
    std::uint32_t subresource, const reshade::api::subresource_box* box,
    GazeCopyRegion& region) {
    if (!resource.handle || subresource != 0) return false;
    const auto desc = device->get_resource_desc(resource);
    if (desc.type != reshade::api::resource_type::texture_2d) return false;
    region = {gaze_resource_identity(resource), subresource, 0, 0,
        desc.texture.width, desc.texture.height};
    if (box) {
        if (box->front != 0 || box->back != 1 || box->left >= box->right ||
            box->top >= box->bottom || box->right > region.width || box->bottom > region.height) return false;
        region.x = box->left; region.y = box->top;
        region.width = box->right - box->left; region.height = box->bottom - box->top;
    }
    return region.resource != 0;
}

bool on_gaze_copy_texture(reshade::api::command_list* list, reshade::api::resource source,
    std::uint32_t source_subresource, const reshade::api::subresource_box* source_box,
    reshade::api::resource destination, std::uint32_t destination_subresource,
    const reshade::api::subresource_box* destination_box, reshade::api::filter_mode) {
    auto* device = list->get_device();
    if (device->get_api() != reshade::api::device_api::d3d12 ||
        !uses_coordinated_center(current_settings())) return false;
    GazeCopyEdge edge{};
    if (gaze_copy_region(device, source, source_subresource, source_box, edge.source) &&
        gaze_copy_region(device, destination, destination_subresource, destination_box, edge.destination) &&
        edge.source.width == edge.destination.width && edge.source.height == edge.destination.height) {
        record_gaze_copy(list->get_native(), edge);
    }
    return false;
}

bool on_gaze_copy_resource(reshade::api::command_list* list, reshade::api::resource source,
    reshade::api::resource destination) {
    return on_gaze_copy_texture(list, source, 0, nullptr, destination, 0, nullptr,
        static_cast<reshade::api::filter_mode>(0));
}

bool on_gaze_resolve(reshade::api::command_list* list, reshade::api::resource source,
    std::uint32_t source_subresource, const reshade::api::subresource_box* source_box,
    reshade::api::resource destination, std::uint32_t destination_subresource,
    std::uint32_t x, std::uint32_t y, std::uint32_t z, reshade::api::format) {
    if (list->get_device()->get_api() != reshade::api::device_api::d3d12 ||
        !uses_coordinated_center(current_settings())) return false;
    GazeCopyRegion source_region{};
    if (z != 0 || !gaze_copy_region(list->get_device(), source, source_subresource, source_box, source_region)) return false;
    if (std::uint64_t(x) + source_region.width > UINT32_MAX ||
        std::uint64_t(y) + source_region.height > UINT32_MAX) return false;
    const reshade::api::subresource_box destination_box{x, y, z,
        x + source_region.width, y + source_region.height, 1};
    return on_gaze_copy_texture(list, source, source_subresource, source_box,
        destination, destination_subresource, &destination_box, static_cast<reshade::api::filter_mode>(0));
}

void on_gaze_reset_list(reshade::api::command_list* list) {
    if (list->get_device()->get_api() == reshade::api::device_api::d3d12)
        note_d3d12_command_list_reset(reinterpret_cast<ID3D12GraphicsCommandList*>(list->get_native()));
    reset_gaze_copies(list->get_native());
}

void on_gaze_destroy_resource(reshade::api::device* device, reshade::api::resource resource) {
    if (device->get_api() == reshade::api::device_api::d3d12)
        forget_gaze_resource(gaze_resource_identity(resource));
}

void on_execute_command_list(
    reshade::api::command_queue* const queue,
    reshade::api::command_list* const command_list
) {
    if (queue == nullptr || command_list == nullptr ||
        queue->get_device() == nullptr ||
        queue->get_device()->get_api() != reshade::api::device_api::d3d12) {
        return;
    }
    if (native_observer_status().ready) return;
    submit_gaze_copies(command_list->get_native());
    note_d3d12_command_list_submission(
        reinterpret_cast<ID3D12CommandQueue*>(queue->get_native()),
        reinterpret_cast<ID3D12GraphicsCommandList*>(command_list->get_native())
    );
}

}  // namespace

void set_addon_modules(
    const HMODULE addon,
    const HMODULE reshade
) noexcept {
    addon_module.store(addon, std::memory_order_release);
    reshade_log.store(
        reshade == nullptr
            ? nullptr
            : reinterpret_cast<LogMessageFn>(GetProcAddress(
                reshade,
                "ReShadeLogMessage"
            )),
        std::memory_order_release
    );

    std::array<wchar_t, MAX_PATH> path{};
    const auto length = GetModuleFileNameW(
        addon,
        path.data(),
        static_cast<DWORD>(path.size())
    );
    if (length != 0U && length < path.size()) {
        wchar_t* filename = path.data();
        for (DWORD index{}; index < length; ++index) {
            if (path[index] == L'\\' || path[index] == L'/') {
                filename = path.data() + index + 1U;
            }
        }
        constexpr wchar_t log_name[] = L"CheekyFoveatedDLSS.log";
        const auto prefix = static_cast<std::size_t>(filename - path.data());
        if (prefix + std::size(log_name) <= path.size()) {
            std::memcpy(
                filename,
                log_name,
                sizeof(log_name)
            );
            const auto handle = CreateFileW(
                path.data(),
                GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                nullptr
            );
            if (handle != INVALID_HANDLE_VALUE) {
                trace_log.store(handle, std::memory_order_release);
            }
        }
    }
}

void trace_event(const char* const format, ...) noexcept {
    if (format == nullptr) return;
    const auto handle = trace_log.load(std::memory_order_acquire);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) return;

    std::array<char, 2048U> message{};
    va_list arguments;
    va_start(arguments, format);
    const auto message_length = std::vsnprintf(
        message.data(),
        message.size(),
        format,
        arguments
    );
    va_end(arguments);
    if (message_length < 0) return;

    SYSTEMTIME time{};
    GetLocalTime(&time);
    std::array<char, 2304U> line{};
    const auto line_length = std::snprintf(
        line.data(),
        line.size(),
        "%02u:%02u:%02u.%03u [T%lu] %s\r\n",
        time.wHour,
        time.wMinute,
        time.wSecond,
        time.wMilliseconds,
        static_cast<unsigned long>(GetCurrentThreadId()),
        message.data()
    );
    if (line_length <= 0) return;
    const auto bytes = static_cast<DWORD>((std::min)(
        static_cast<std::size_t>(line_length),
        line.size() - 1U
    ));

    AcquireSRWLockExclusive(&trace_log_lock);
    DWORD written{};
    static_cast<void>(WriteFile(handle, line.data(), bytes, &written, nullptr));
    static_cast<void>(FlushFileBuffers(handle));
    ReleaseSRWLockExclusive(&trace_log_lock);
}

void close_trace_log() noexcept {
    const auto handle = trace_log.exchange(nullptr, std::memory_order_acq_rel);
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(handle);
        CloseHandle(handle);
    }
}

void log_message(const int level, const char* const message) noexcept {
    trace_event("ReShade log level=%d: %s", level, message == nullptr ? "" : message);
    const auto logger = reshade_log.load(std::memory_order_acquire);
    const auto module = addon_module.load(std::memory_order_acquire);
    if (logger != nullptr && module != nullptr && message != nullptr) {
        logger(module, level, message);
    }
}

void log_info(const char* const message) noexcept {
    log_message(3, message);
}

void log_warning(const char* const message) noexcept {
    log_message(2, message);
}

void log_error(const char* const message) noexcept {
    log_message(1, message);
}

}  // namespace cheeky::foveated_dlss

extern "C" __declspec(dllexport) const char* NAME = "Cheeky Foveated DLSS";
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "Configurable foveated DLSS Super Resolution and DLSS-NR for Direct3D 11 and 12.";

extern "C" __declspec(dllexport) bool AddonInit(
    const HMODULE addon,
    const HMODULE reshade
) {
    using namespace cheeky::foveated_dlss;
    set_addon_modules(addon, reshade);
    processing_owner = claim_processing_owner();
    if (!processing_owner) {
        log_error("Another Cheeky integration owns processing. Use either the UEVR plugin or the ReShade add-on, then restart the game.");
        return false;
    }
    trace_event("AddonInit begin module=%p reshade=%p", addon, reshade);
    load_settings_from_reshade();
    if (!start_interception()) {
        CloseHandle(processing_owner);
        processing_owner = nullptr;
        log_error("Failed to start NGX interception.");
        return false;
    }
    reshade::register_overlay(nullptr, &draw_settings_overlay);
    eye_calibration_enable(marker_calibration_wanted(current_settings()));
    reshade::register_event<reshade::addon_event::execute_command_list>(
        &on_execute_command_list
    );
    reshade::register_event<reshade::addon_event::present>(&on_present);
    reshade::register_event<reshade::addon_event::copy_resource>(&on_gaze_copy_resource);
    reshade::register_event<reshade::addon_event::copy_texture_region>(&on_gaze_copy_texture);
    reshade::register_event<reshade::addon_event::resolve_texture_region>(&on_gaze_resolve);
    reshade::register_event<reshade::addon_event::reset_command_list>(&on_gaze_reset_list);
    reshade::register_event<reshade::addon_event::destroy_command_list>(&on_gaze_reset_list);
    reshade::register_event<reshade::addon_event::destroy_resource>(&on_gaze_destroy_resource);
    log_info("Foveated DLSS-SR and DLSS-NR interception started for D3D11 and D3D12.");
    trace_event("AddonInit complete");
    return true;
}

extern "C" __declspec(dllexport) void AddonUninit(
    HMODULE,
    HMODULE
) {
    using namespace cheeky::foveated_dlss;
    reshade::unregister_event<reshade::addon_event::present>(&on_present);
    reshade::unregister_event<reshade::addon_event::copy_resource>(&on_gaze_copy_resource);
    reshade::unregister_event<reshade::addon_event::copy_texture_region>(&on_gaze_copy_texture);
    reshade::unregister_event<reshade::addon_event::resolve_texture_region>(&on_gaze_resolve);
    reshade::unregister_event<reshade::addon_event::reset_command_list>(&on_gaze_reset_list);
    reshade::unregister_event<reshade::addon_event::destroy_command_list>(&on_gaze_reset_list);
    reshade::unregister_event<reshade::addon_event::destroy_resource>(&on_gaze_destroy_resource);
    reshade::unregister_event<reshade::addon_event::execute_command_list>(
        &on_execute_command_list
    );
    reshade::unregister_overlay(nullptr, &draw_settings_overlay);
    finish_support_report();
    stop_interception();
    release_d3d11_d3d12_transport();
    release_d3d11_resources();
    release_d3d12_resources();
    release_dlss_nr_resources();
    reset_gaze_foveation();
    log_info("Foveated DLSS-SR and DLSS-NR interception stopped.");
    close_trace_log();
    if (processing_owner) CloseHandle(processing_owner);
    processing_owner = nullptr;
}

BOOL APIENTRY DllMain(
    const HMODULE module,
    const DWORD reason,
    LPVOID
) {
    using namespace cheeky::foveated_dlss;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        if (!reshade::register_addon(module)) return FALSE;
    } else if (reason == DLL_PROCESS_DETACH) {
        reshade::unregister_addon(module);
    }
    return TRUE;
}

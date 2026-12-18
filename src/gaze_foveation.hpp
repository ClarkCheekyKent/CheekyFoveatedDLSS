#pragma once

#include "frame_contract.hpp"
#include "gaze_policy.hpp"
#include "settings.hpp"
#include "gaze_copy_graph.hpp"
#include "gaze_projection.hpp"
#include "eye_identity_ledger.hpp"
#include "cheeky_gaze_abi.h"

#include <Unknwn.h>

#include <array>
#include <cstdint>
#include <string>

namespace cheeky::foveated_dlss {

struct GazeViewDiagnostics {
    float center_u{};
    float center_v{};
    std::uint64_t dlss_view_id{};
    std::uint32_t stable_matches{};
    std::int32_t crop_delta_x{};
    std::int32_t crop_delta_y{};
    std::uint64_t xr_resource{};
    std::int32_t xr_x{}, xr_y{};
    std::uint32_t xr_width{}, xr_height{}, xr_array{};
    std::uint64_t candidate_view{}, candidate_resource{};
    std::uint32_t candidate_x{}, candidate_y{}, candidate_width{}, candidate_height{};
    bool has_candidate{};
    bool resource_mapped{};
    bool packed_stereo_mapping{};
    bool layout_mapping{};
    bool copy_mapping{};
    bool projection_mapping{};
    bool marker_mapping{};
    bool submitted_projection{};
    std::array<float, 4> fov_tangents{};
    unsigned alignment_source{};
    float aligned_u{}, aligned_v{};
};

struct GazeDiagnostics {
    CheekyGazeInputDiagnosticsV1 input{};
    std::uint64_t submitted_copies{};
    char runtime_name[128]{};
    std::uint32_t status_flags{};
    float sample_age_ms{};
    bool layer_present{};
    bool abi_compatible{};
    bool using_gaze{};
    bool live{}; // Straight from the OpenXR layer: no game DLSS call has used it lately.
    bool afw_bilateral{}, afw_fresh_sample{};
    // Latest evaluated view: 0 manual fallback, 1 Streamline, 2 OpenXR, 3 OpenVR, 4 LibOVR.
    unsigned alignment_source{};
    bool mapping_ambiguous{};
    GazeResetReason last_reset_reason{GazeResetReason::none};
    std::array<GazeViewDiagnostics, 2U> views{};
};

// Pin a crop for one interception so NR and SR consume the same gaze sample.
struct ScopedCoordinatedCrop {
    DlssViewId view_id{};
    CropGeometry crop{};
    bool reset{};
    FoveationCenter center{};
    bool has_center{};
    const ScopedCoordinatedCrop* previous{};
    ScopedCoordinatedCrop(DlssViewId view, const CropGeometry& value, bool reset_history,
        const FoveationCenter* resolved_center = nullptr) noexcept;
    ~ScopedCoordinatedCrop();
    ScopedCoordinatedCrop(const ScopedCoordinatedCrop&) = delete;
};

[[nodiscard]] bool calculate_coordinated_crop(
    const Settings& settings,
    DlssViewId view_id,
    IUnknown* output_resource,
    std::uint32_t render_width,
    std::uint32_t render_height,
    std::uint32_t output_width,
    std::uint32_t output_height,
    std::uint32_t output_origin_x,
    std::uint32_t output_origin_y,
    CropGeometry& crop,
    bool& reset_history,
    const CheekyGazeSnapshotV1* supplied_snapshot = nullptr,
    FoveationCenter* resolved_center = nullptr,
    std::uint64_t native_resource_identity = 0
) noexcept;

void apply_gaze_previews(Settings& settings, DlssViewId view_id) noexcept;
// Placement only: does not require enabled SR or run a DLSS evaluation.
// When SR already resolved a center, reuse it instead of advancing gaze twice.
[[nodiscard]] bool calculate_coordinated_center(
    const Settings& settings, DlssViewId view_id, IUnknown* output_resource,
    std::uint32_t render_width, std::uint32_t render_height,
    std::uint32_t output_width, std::uint32_t output_height,
    std::uint32_t output_origin_x, std::uint32_t output_origin_y,
    FoveationCenter& center, bool& reset_history,
    const CheekyGazeSnapshotV1* supplied_snapshot = nullptr) noexcept;
[[nodiscard]] GazeDiagnostics gaze_diagnostics() noexcept;
[[nodiscard]] std::string gaze_input_diagnostics_json(const CheekyGazeInputDiagnosticsV1& input);
void forget_gaze_view(DlssViewId view_id) noexcept;
void reset_gaze_foveation() noexcept;
// Eye identity counters, one set per signal, against the active eye
// assignment, then the combined vote, bursts and the GPU cost.
[[nodiscard]] std::string eye_identity_shadow_summary();
// Host released (submitted) eye images: bit 0 left, bit 1 right, both for one
// side-by-side image. qpc is QueryPerformanceCounter; 0 means now.
void eye_identity_note_release(std::uint32_t eye_mask, std::uint64_t qpc = 0) noexcept;
// Verdicts from asynchronous (GPU) signals. eye/left -1 abstains. Return true
// when the verdict was against the current assignment.
bool eye_identity_note_verdict(EyeIdentitySignal signal, std::uint64_t view, std::uint64_t key, int eye,
    int assigned, bool calibrated) noexcept;
bool eye_identity_note_pair(EyeIdentitySignal signal, int left, int assigned_first, int assigned_second,
    bool calibrated) noexcept;
// The checks of some group split about evenly (see EyeIdentityVote).
bool eye_identity_vote_inconsistent(std::uint64_t now_ms) noexcept;
// The signal disagreed with the assignment after since_ms (GetTickCount64).
bool eye_identity_disagreed_since(EyeIdentitySignal signal, std::uint64_t since_ms) noexcept;
// A DLSS evaluation that Cheeky does not reconstruct (its SR is off): keeps the
// evaluation-order eye roles and the per-evaluation checks running.
void eye_identity_observe_passthrough(DlssViewId view_id, const EyeIdentitySubrects& subrects,
    const GazeProjection& ngx_projection) noexcept;
// Depth region for the GPU checks without a foveated crop: half of the image
// per axis around this view's forward point (from the game's projection, or
// the headset's for its assigned eye), so far content lines up between eyes.
bool eye_identity_forward_window(DlssViewId view_id, const GazeProjection& ngx_projection, std::uint32_t width,
    std::uint32_t height, std::uint32_t& x, std::uint32_t& y, std::uint32_t& w, std::uint32_t& h) noexcept;
void eye_identity_note_shared_camera() noexcept;
// Current assignment of a view as the ledger sees it: 0/1, or -1 unassigned.
[[nodiscard]] int eye_identity_assigned_eye_for(DlssViewId view_id, bool* calibrated = nullptr) noexcept;
// Sends center mode, simulation pattern and the independent-gaze opt-in to the
// OpenXR layer. Also called per frame without game DLSS (CheekyFG_GetControl).
void sync_openxr_gaze_settings(const Settings& settings) noexcept;
void record_gaze_copy(std::uint64_t command_list, GazeCopyEdge edge) noexcept;
void submit_gaze_copies(std::uint64_t command_list) noexcept;
void reset_gaze_copies(std::uint64_t command_list) noexcept;
void forget_gaze_resource(std::uint64_t resource) noexcept;

}  // namespace cheeky::foveated_dlss

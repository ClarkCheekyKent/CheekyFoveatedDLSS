#pragma once

#include "foveation.hpp"
#include "eye_calibration_policy.hpp"
#include "../shared/cheeky_fg_shader11.hpp"
#include "../shared/quad_publication_settings.hpp"
#include "../shared/fov_crop_settings.hpp"

#include <cstdint>
#include <array>
#include <atomic>
#include <vector>

namespace cheeky::foveated_dlss {

inline constexpr std::uint32_t max_nr_passes = 3U;

// Tuning for a later DLSS-NR pass, which refines the previous pass's model
// output inside the same region. By default it uses pass 1's tuning.
struct NrExtraPass {
    bool same_as_pass1{true};
    std::uint32_t style{};
    float intensity{1.0F};
    float local_structure_strength{1.0F};
    float local_tone_strength{1.0F};
    bool operator==(const NrExtraPass&) const = default;
};

// Up to four requested regions (two eyes, fresh and filtered gaze). Bounds
// are normalized to the complete eye image, independently of the allocation.
struct FoveationMask {
    float bounds[4][4]{}; // left, top, right, bottom
    std::uint32_t count{};
};

enum class FoveationCenterMode : std::uint32_t {
    fixed = 0U,
    openxr_gaze = 1U,
    simulated_gaze = 2U,
};

enum class NrProcessingOrder : std::uint32_t {
    after_upscaling = 0U,
    before_upscaling = 1U,
    // Universal DLSS 5: the OpenXR layer evaluates NR on each submitted eye
    // image, with optical-flow (or game) vectors. No game DLSS pass is used.
    universal = 2U,
};

inline NrProcessingOrder nr_processing_order(std::uint32_t value) noexcept {
    return value == 1U ? NrProcessingOrder::before_upscaling
         : value == 2U ? NrProcessingOrder::universal
                       : NrProcessingOrder::after_upscaling;
}

inline const char* nr_processing_order_name(NrProcessingOrder order) noexcept {
    return order == NrProcessingOrder::before_upscaling ? "Before upscaling"
         : order == NrProcessingOrder::universal ? "Universal DLSS 5"
                                                 : "After upscaling";
}

// Inputs of Universal DLSS 5. Preset, style and the rest are shared NR settings.
struct NrUniversalSettings {
    std::uint32_t motion{}; // 0 optical flow, 1 game DLSS vectors (falls back to optical flow), 2 none (zero vectors).
    std::uint32_t depth{}; // 0 automatic, 1 game DLSS depth, 2 none (flat depth).
    bool share_optical{true}; // Reuse FG's center optical flow when FG computes one.
    // NR's own flow, used when nothing is shared: 0 slow, 1 medium, 2 fast;
    // 25/50/75/100 percent input; one vector per 1, 2 or 4 pixels.
    std::uint32_t optical_preset{2}, optical_percent{25}, optical_grid{4};
    bool operator==(const NrUniversalSettings&) const = default;
};

struct NrLayoutSettings {
    unsigned packing{1}, vertical{}, half_periphery{1}, warp{1};
    bool residual{true};
    bool game_warp{true}, game_residual{false}, disable_eye_tracking{true};
    float core{.10f}, curve{.5f}, warp_crop{}; // Legacy runtimes still read curve and crop.
    float warp_distance{.45f}, warp_feather{.50f}, warp_strength{.65f};
};

struct Settings {
    static constexpr float default_width = 0.45F;
    static constexpr float default_height = 0.35F;
    static constexpr float default_transition_width = 0.08F;

    struct FrameGeneration {
        bool enabled{false};
        std::uint32_t multiplier{2}; // Total presentations per real frame: 2, 3 or 4.
        std::uint32_t dlssg_preset{3}; // 1 A, 2 B (UI recomposition), 3 C (Lite).
        bool automatic_multiplier{false}; // Adapt 2x-4x from measured work, retaining temporal history.
        bool foveated{true};
        bool match_sr_region{true}; // Copy SR size and effective per-eye placement when enabled.
        bool show_border{false}; // Blue FG debug outline, drawn after FG into OpenXR output.
        std::uint32_t resolution_percent{100}, peripheral_percent{50};
        std::uint32_t center_method{cheeky_fg_optical_flow};
        std::uint32_t peripheral_method{cheeky_fg_optical_fast};
        CheekyFgOpticalSettings optical{.center_percent = 50, .peripheral_percent = 25};
        float width{default_width}, height{default_height}, x{}, y{}, feather{default_transition_width};
        std::uint32_t queue_priority{2}; // 1 separate HIGH (optical flow only); 2 shared game queue. Legacy 0 maps to shared.
        std::uint32_t release_point{3}; // 0 FG submission, 1 preparation, 2 completion, 3 generated XR submission, 4 4ms post-submit, 5 never held, 6 first generated XR submission, 7 second generated XR submission, 8 color capture GPU completion.
        std::uint32_t target_refresh_hz{}; // 0 automatic; manual headset refresh override, 30..360 Hz.
        std::uint32_t latency_diagnostics{0}; // Sparse calibrated GPU/CPU timeline and its per-frame log; opt-in.
        std::uint32_t direct_xr_output{}; // Experimental: acquire final XR images before FG; default uses compact intermediates.
        bool native11_skip_identity_crop{false}; // Native D3D11: reuse a whole-image eye capture instead of copying it again.
        bool limit_gpu_ahead{false}; // Release Never: wait while the previous frame is not yet captured on the GPU.
        bool extra_frame_slots{true}; // 5 capture slots instead of 3; costs two more stereo color copies of VRAM.
        bool force_reflex_off{true}; // Per-game override, independent of FG enable.
    } fg;
    bool enabled{true};
    bool d3d12_lower_hook{true}; // Applied at interception startup; changes require a restart.
    bool d3d11_use_d3d12_transport{false};
    bool d3d12_quad_compose_wait{true}; // D3D12 quad views: xrEndFrame waits for the composition GPU work.
    bool quad_publication{cheeky::quad_publication::enabled_by_default};
    cheeky::fov_crop::Settings fov_crop;
    bool peripheral_dlaa_enabled{true};
    float peripheral_dlaa_scale{0.75F};
    std::uint32_t center_preset{};
    bool fix_motion_blur{true}; // SR center motion-vector copy.
    std::uint32_t rr_center_preset{};
    std::uint32_t rr_peripheral_preset{};
    float center_supersampling{1.0F};
    // AFW needs donors for both eye regions even when the source eye is known.
    // Coverage is opt-in. With both modes off, use calibrated per-eye settings.
    float afw_warp_margin{0.05F};
    unsigned afw_source_eye{UINT32_MAX}; // Verified identity scoped to the original core evaluation.
    bool eye_independent_coverage{}; // Transient: never mirror a resolved AFW envelope by guessed view role.
    float afw_gaze_width{}, afw_gaze_height{}; // Requested size before the fixed fallback envelope expands it.
    struct AfwNrCoverage {
        float width{}, height{}, x{}, y{}, gaze_width{}, gaze_height{};
    } afw_nr; // Evaluation-local NR envelope; never persisted.
    bool afw_nr_coverage{}; // NR uses its own gaze allocation without replacing SR coverage diagnostics.
    FoveationMask afw_mask{}, afw_nr_mask{};
    std::uint32_t peripheral_dlaa_preset{5U};
    float width{default_width};
    float height{default_height};
    float x_offset{0.0F};
    float height_offset{0.0F};
    bool auto_stereo_alignment{true};
    bool eye_calibration_continuous{false};
    // Eye identity GPU signals (depth disparity, thumbnails, motion vectors).
    // They record a little work into the game's command lists.
    bool eye_identity_gpu{true};
    // Off: the combined eye identity vote decides which DLSS view is which eye
    // and no markers are drawn. On: pixel-marker calibration, as before.
    bool eye_marker_calibration{false};
    EyeCalibrationMethod eye_calibration_method{EyeCalibrationMethod::automatic};
    // Learning is loaded explicitly and updated separately from editable UI drafts.
    unsigned eye_calibration_learned_method{}, eye_calibration_learned_sessions{};
    std::uint64_t eye_calibration_learned_signature{};
    float aligned_height_offset{0.0F};
    float roundness{0.0F};
    float transition_width{default_transition_width};
    bool alignment_border_enabled{false};
    FoveationCenterMode center_mode{FoveationCenterMode::openxr_gaze};
    std::uint32_t simulation_pattern{};
    bool show_next_jump_target{true};
    // Per-evaluation preview geometry; never persisted.
    bool next_jump_visible{};
    float next_jump_offset_x{}, next_jump_offset_y{};
    float next_jump_width{}, next_jump_height{};
    bool manual_stereo_mapping{false};
    bool manual_stereo_right_first{false};
    bool quad_manual_assignment{false};
    bool quad_show_numbers{false};
    std::array<unsigned,8> quad_saved_roles{}; // Manual layout indexed by displayed view number.
    unsigned quad_saved_source_count{};
    bool quad_view_mode{}; // Evaluation-local; the submitted view already defines its fovea.
    unsigned quad_view_region{}; // 0 unresolved, 1 periphery, 2 center; never persisted.
    bool independent_openxr_gaze{false};
    float gaze_fallback_fixed_offset{0.0F};
    bool preview_gaze_fallback{}; // Session-only calibration control.
    float gaze_smoothing_ms{0.0F};
    // Shorter gaze loss (a blink) keeps the last gaze without a DLSS history reset.
    float gaze_hold_ms{400.0F};
    std::uint32_t gaze_quantization_pixels{8U};

    // The card in the headset with frame rate and load: 0 off, 1 compact, 2 full; its width and place in degrees.
    std::uint32_t performance_overlay{};
    float performance_overlay_size{22}, performance_overlay_height{-22}, performance_overlay_side{};

    bool nr_enabled{false};
    NrProcessingOrder nr_processing_order{NrProcessingOrder::after_upscaling};
    bool nr_foveated{true};
    bool nr_use_sr_foveation{false};
    bool nr_alignment_border_enabled{false};
    // Transient final-resolution border for DX11 transport composition.
    std::uint32_t nr_border_x{}, nr_border_y{}, nr_border_width{}, nr_border_height{};
    float nr_width{0.56F};
    float nr_height{0.56F};
    float nr_roundness{0.0F};
    float nr_transition_width{0.08F};
    NrLayoutSettings nr_layout{};
    float nr_working_scale{1.0F};
    std::uint32_t nr_preset{};
    std::uint32_t nr_style{};
    float nr_intensity{1.0F};
    float nr_local_tone_strength{1.0F};
    float nr_local_structure_strength{1.0F};
    float nr_skin_structure_strength{1.0F};
    bool nr_automatic_mask{false};
    bool nr_ui_correction{false};
    float nr_paper_white_scale{1.0F};
    float nr_hdr_transfer_strength{1.0F};
    float nr_color_strength{1.0F};
    // 0 follows the game's NGX flags, 1 forces normal depth, 2 reversed depth.
    std::uint32_t nr_depth_convention{};
    float nr_motion_scale_x_multiplier{1.0F};
    float nr_motion_scale_y_multiplier{1.0F};
    // Model passes per frame. Each pass keeps its own feature and history.
    std::uint32_t nr_passes{1U};
    std::array<NrExtraPass, max_nr_passes - 1U> nr_extra_passes{};
    NrUniversalSettings nr_universal;
};

[[nodiscard]] inline bool nr_universal_active(const Settings& settings) noexcept {
    return settings.nr_enabled && settings.nr_processing_order == NrProcessingOrder::universal;
}

[[nodiscard]] inline bool nr_eye_tracking_disabled(const Settings& settings) noexcept {
    return settings.nr_layout.disable_eye_tracking && settings.center_mode == FoveationCenterMode::openxr_gaze;
}

[[nodiscard]] inline bool nr_game_warp(const Settings& settings) noexcept {
    return settings.nr_layout.game_warp && settings.nr_processing_order != NrProcessingOrder::universal &&
        !settings.eye_independent_coverage;
}

// What runs when the game's DLSS inputs cannot be used: FG methods that read
// game guides become plain optical flow, and game NR locations run at the
// headset output (Universal DLSS 5). Saved settings keep their values.
[[nodiscard]] inline Settings without_game_inputs(Settings settings, const bool fg, const bool nr) noexcept {
    if (fg) {
        settings.fg.center_method = cheeky_fg_without_game(settings.fg.center_method);
        settings.fg.peripheral_method = cheeky_fg_without_game(settings.fg.peripheral_method);
    }
    if (nr) settings.nr_processing_order = NrProcessingOrder::universal;
    return settings;
}

// Pass 1's tuning in the form a later pass stores it.
[[nodiscard]] inline NrExtraPass nr_pass1_tuning(const Settings& settings) noexcept {
    return {true, settings.nr_style, settings.nr_intensity,
        settings.nr_local_structure_strength, settings.nr_local_tone_strength};
}

// Model settings for one pass; pass 0 is the configured first pass. Inputs
// that describe the game (depth, motion, HDR transfer) always follow pass 1.
[[nodiscard]] inline Settings nr_pass_settings(const Settings& settings, const std::uint32_t pass) noexcept {
    auto result = settings;
    if (pass == 0U || pass > settings.nr_extra_passes.size()) return result;
    const auto& extra = settings.nr_extra_passes[pass - 1U];
    if (extra.same_as_pass1) return result;
    result.nr_style = extra.style;
    result.nr_intensity = extra.intensity;
    result.nr_local_structure_strength = extra.local_structure_strength;
    result.nr_local_tone_strength = extra.local_tone_strength;
    return result;
}

// Marker calibration runs only when chosen and the eyes are not set by hand.
[[nodiscard]] inline bool marker_calibration_wanted(const Settings& settings) noexcept {
    return settings.eye_marker_calibration && !settings.manual_stereo_mapping;
}
inline bool uses_coordinated_center(const Settings& settings) noexcept {
    return settings.auto_stereo_alignment || settings.center_mode != FoveationCenterMode::fixed;
}
[[nodiscard]] bool universal_nr_requested() noexcept;
// Shadow eye identity GPU signals; lock-free, read per evaluation.
[[nodiscard]] bool eye_identity_gpu_requested() noexcept;
// Universal DLSS 5 reads the game's DLSS motion vectors or depth. FG then
// captures full-resolution guides for it, whatever FG's own methods read.
[[nodiscard]] bool universal_nr_wants_game_guides() noexcept;
// Universal DLSS 5 forces the layer's D3D12 bridge, so a DX11 game's DLSS
// guides must reach D3D12 even for shader-only FG methods, and with FG off
// when Universal DLSS 5 reads the game's vectors or depth.
inline bool fg_requires_d3d12(const Settings& settings) noexcept {
    return (settings.fg.enabled&&(universal_nr_requested()||
        !cheeky_fg_shader_only(settings.fg.center_method,settings.fg.peripheral_method,settings.fg.foveated)))||
        universal_nr_wants_game_guides();
}

// DLSS 5 inside a DX11 game runs on D3D12, so it brings the transport with it.
inline bool uses_d3d12_transport(const Settings& settings) noexcept {
    return settings.d3d11_use_d3d12_transport || fg_requires_d3d12(settings) ||
        (settings.nr_enabled && settings.nr_processing_order != NrProcessingOrder::universal);
}

using CropGeometry = FoveationGeometry;

struct StereoViewStatistics {
    std::uint32_t active{};
    std::uint32_t peak{};
    std::uint32_t seen{};
};

struct StereoViewDetail {
    std::uint64_t view_id{};
    bool second_eye{};
    bool has_eye_assignment{};
    std::uint64_t evaluations{};
    std::uint32_t render_width{};
    std::uint32_t render_height{};
    std::uint32_t output_width{};
    std::uint32_t output_height{};
    CropGeometry crop{};
    bool has_geometry{};
    std::uint64_t generation{};
    // Observed game evaluation calls, including passthrough. These are not
    // successful GPU frames or OpenXR projection-view counts.
    std::uint64_t evaluation_calls{};
    std::uint64_t last_evaluation_age_ms{};
    bool recently_evaluated{}; // A call within the last 2000 ms.
    unsigned graphics_api{}; // 11 = DX11, 12 = DX12, 1 = Vulkan.
    bool calibrated{};
    std::uint32_t evaluation_input_width{}, evaluation_input_height{};
    std::uint32_t evaluation_output_width{}, evaluation_output_height{};
    unsigned quad_region{},quad_view_index{~0U}; // 1 peripheral, 2 focus.
    bool quad_manual{};
};

struct StereoSourceCrop {
    float x{}, y{}, width{1}, height{1}; // Normalized to the original DLSS view.
    unsigned source_width{}, source_height{};
    bool valid{};
    bool operator==(const StereoSourceCrop&) const = default;
};
struct StereoEyeAssignment {
    std::uint32_t eye_index{};
    bool assigned{};
    bool calibrated{};
    std::uint64_t calibration_session{}; // 0 = OpenVR; otherwise OpenXR generation.
    bool vertical_flip{}; // Verified source-to-submission transform, never a game heuristic.
    bool shared_source{}; // One verified source supplies both submitted eyes.
    std::array<StereoSourceCrop, 2> source_crops{}; // Indexed by physical eye.
    // Changes only when the identity/transform changes, not on verification.
    std::uint64_t mapping_revision{};
    // Evaluation-order roles: changes whenever a role gets another view or the
    // vote swaps them. voted: the eye identity vote decided these roles.
    std::uint64_t role_revision{};
    bool voted{};
    bool quad_assigned{},quad_manual{};
    unsigned quad_view_index{~0U};
};

// A registration generation distinguishes a released/recreated NGX handle at
// the same address. Calibrations are atomic, ordered pairs retained until
// invalidation. Incoming readbacks must still be recent.
std::uint64_t stereo_view_generation(std::uint64_t view_id) noexcept;
bool publish_stereo_calibration(std::uint64_t left, std::uint64_t right,
    std::uint64_t left_generation, std::uint64_t right_generation,
    std::uint64_t sequence, std::uint64_t captured_ms, bool* corrected = nullptr,
    std::uint64_t session_generation = 0, bool vertical_flip = false, bool shared_source = false,
    const std::array<StereoSourceCrop, 2>* source_crops = nullptr,
    EyeCalibrationMethod method = EyeCalibrationMethod::full) noexcept;
void invalidate_stereo_crop() noexcept;
bool eye_calibration_continuous_validation(EyeCalibrationMethod method) noexcept;
EyeCalibrationMethod eye_calibration_selected_method() noexcept;
void set_eye_calibration_learning(unsigned method, std::uint64_t signature, unsigned sessions) noexcept;
std::uint64_t eye_calibration_learning_revision() noexcept;
void clear_stereo_calibration() noexcept;
// Eye identity vote on the evaluation-order roles. Both act only on the roles
// of role_revision, without marker calibration, quad views or manual eyes.
// Swap returns the new role revision, or 0 when nothing changed.
std::uint64_t swap_stereo_eye_roles(std::uint64_t role_revision) noexcept;
bool confirm_stereo_eye_roles(std::uint64_t role_revision) noexcept;
// Live geometry can require markers without changing the saved eye-identity method.
extern std::atomic<bool> consensus_eye_mapping_unavailable;
[[nodiscard]] bool eye_identity_vote_allowed() noexcept;
// -1: the vote has not decided the current roles; 0: it kept the evaluation
// order; 1: it swapped it.
// -1 not decided (render order), 0 confirmed, 1 swapped, 2 provisionally
// swapped by one check (see stereo_eye_provisional_signal).
int stereo_eye_vote_state() noexcept;
unsigned stereo_eye_provisional_signal() noexcept;
// Swaps the roles before the vote decides; once per role revision.
std::uint64_t provisional_swap_stereo_eye_roles(std::uint64_t role_revision, unsigned signal) noexcept;
// The eye identity checks own the mapping and have not decided the current
// eye roles yet.
bool eye_identity_deciding() noexcept;
// Manual eyes with "The right eye comes first": the first view in evaluation
// order is the right eye. Off outside Manual.
bool manual_right_eye_first(const Settings& settings) noexcept;
// Where an evaluation's output went (DLSS.Output.Subrect.Base.X and the
// subrect width). Two views drawn side by side into one target are the left
// and right eye in that order, evaluation by evaluation: some games trade
// their two DLSS handles between the eyes. When the checks own the mapping,
// roles that contradict the order are swapped at once.
struct StereoOutputPlace {
    bool moved{};       // this view's output moved since its last evaluation
    std::uint32_t from_x{}, to_x{};
    bool swapped{};     // the eye roles were swapped to follow the outputs
    std::uint64_t role_revision{};
    int left_role{-1};  // the role whose output is on the left, -1 when the outputs do not tell
    std::uint64_t current_roles{}; // eye role revision after this call
};
StereoOutputPlace note_stereo_view_output(std::uint64_t view_id, std::uint32_t output_x,
    std::uint32_t output_width) noexcept;

// Settings for the game's DLSS passes. With Universal DLSS 5 selected, NR
// reads as disabled here; the OpenXR layer evaluates it instead.
[[nodiscard]] Settings current_settings() noexcept;
// Like current_settings(), without hiding Universal DLSS 5's NR.
[[nodiscard]] Settings universal_nr_settings() noexcept;
void set_native_vr_mode(bool enabled) noexcept;
bool native_vr_mode_enabled() noexcept;
[[nodiscard]] bool universal_nr_requested() noexcept;
[[nodiscard]] Settings configured_settings() noexcept;
void update_settings(const Settings& settings) noexcept;

[[nodiscard]] inline float placement_height_offset(const Settings& settings, bool aligned) noexcept {
    if (settings.center_mode != FoveationCenterMode::fixed) return settings.gaze_fallback_fixed_offset;
    return aligned ? settings.aligned_height_offset : settings.height_offset;
}

[[nodiscard]] inline bool gaze_fallback_preview_enabled(const Settings& settings) noexcept {
    return settings.center_mode != FoveationCenterMode::fixed && settings.preview_gaze_fallback;
}
// A host can stop processing on detach without taking locks under DllMain.
// User preferences remain intact; snapshots consumed by rendering are gated.
void set_processing_allowed(bool allowed) noexcept;
// Set by a host that detects missing game DLSS (fg and nr) or a game output
// size the OpenXR layer cannot pair with its eye images (fg only).
void set_game_input_fallback(bool fg, bool nr) noexcept;

void register_stereo_view(std::uint64_t view_id) noexcept;
void unregister_stereo_view(std::uint64_t view_id) noexcept;
[[nodiscard]] StereoViewStatistics stereo_view_statistics() noexcept;
[[nodiscard]] std::vector<StereoViewDetail> stereo_view_details();
void note_stereo_view_evaluation(std::uint64_t view_id, unsigned graphics_api,
    std::uint32_t input_width, std::uint32_t input_height,
    std::uint32_t output_width, std::uint32_t output_height) noexcept;
[[nodiscard]] bool has_multiple_stereo_views() noexcept;
[[nodiscard]] StereoEyeAssignment stereo_eye_assignment(
    std::uint64_t view_id
) noexcept;
void note_stereo_view_geometry(
    std::uint64_t view_id,
    std::uint32_t render_width,
    std::uint32_t render_height,
    std::uint32_t output_width,
    std::uint32_t output_height,
    const CropGeometry& crop
) noexcept;
[[nodiscard]] Settings settings_for_view(
    const Settings& settings,
    std::uint64_t view_id
) noexcept;

[[nodiscard]] FoveationParameters foveation_parameters(
    const Settings& settings
) noexcept;

[[nodiscard]] bool calculate_crop(
    const Settings& settings,
    std::uint32_t render_width,
    std::uint32_t render_height,
    std::uint32_t output_width,
    std::uint32_t output_height,
    std::uint32_t output_origin_x,
    std::uint32_t output_origin_y,
    CropGeometry& crop
) noexcept;

}  // namespace cheeky::foveated_dlss

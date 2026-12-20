#include "gaze_foveation.hpp"

#include "cheeky_gaze_abi.h"
#include "runtime.hpp"
#include "openvr_gaze.hpp"
#include "libovr_gaze.hpp"
#include "native_gaze_selection.hpp"
#include "afw_gaze.hpp"
#include "eye_identity_ledger.hpp"
#include "eye_calibration.hpp"
#include "d3d12_ngx_dispatch.hpp"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>
#include <sstream>

namespace cheeky::foveated_dlss {
namespace {
// Eye identity. The ledger counts verdicts and keeps the combined vote; the
// vote is acted on outside the lock (it takes the stereo views lock), and only
// without marker calibration.
// Lock order: coordinator_mutex, then eye_identity_mutex. Never call out of
// this file while holding eye_identity_mutex (the burst has its own leaf lock).
std::mutex eye_identity_mutex;
EyeIdentityLedger eye_identity_ledger;
std::uint64_t eye_identity_disagreements{};
std::uint64_t eye_identity_role_revision{}; // last seen evaluation-order roles
std::uint64_t vote_swaps{}, vote_confirms{}, vote_would_swap{}, vote_last_swap_ms{}, vote_reported_key{~0ULL};
// Provisional swaps: at most one per provisional_spacing_ms until the vote decides.
constexpr std::uint64_t provisional_spacing_ms = 3000U;
std::uint64_t vote_provisional{}, vote_last_provisional_ms{};
int vote_last_decision{-1};
std::uint64_t eye_identity_qpc_frequency() noexcept {
    static const std::uint64_t frequency = [] {
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        return static_cast<std::uint64_t>(value.QuadPart);
    }();
    return frequency;
}
std::uint64_t eye_identity_us(std::uint64_t qpc) noexcept {
    const auto frequency = eye_identity_qpc_frequency();
    if (!frequency) return 0U;
    return qpc / frequency * 1'000'000ULL + (qpc % frequency) * 1'000'000ULL / frequency;
}
std::uint64_t eye_identity_now_us() noexcept {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return eye_identity_us(static_cast<std::uint64_t>(value.QuadPart));
}

// The physical eye an assignment stands for, which the checks measure. Every
// assignment's eye_index is physical (Manual's right-first order included).
int eye_identity_assigned_eye(const StereoEyeAssignment& assignment) noexcept {
    return assignment.assigned && assignment.eye_index < 2U && !assignment.shared_source
        ? static_cast<int>(assignment.eye_index) : -1;
}


// Called with eye_identity_mutex held. A new mapping starts a burst and
// restarts the vote; a disagreement from a check that can start one does too.
void note_eye_identity_mapping_locked(const StereoEyeAssignment& assignment, std::uint64_t now_ms) noexcept {
    if (!assignment.assigned) return;
    eye_identity_role_revision = assignment.role_revision;
    const auto key = assignment.mapping_revision * 0x9E3779B97F4A7C15ULL ^ assignment.role_revision;
    if (eye_identity_ledger.note_mapping(key, now_ms)) {
        eye_identity_burst.trigger(EyeIdentityBurstReason::remapped, now_ms);
    }
}
void note_eye_identity_burst_locked(std::uint64_t now_ms) noexcept {
    if (eye_identity_ledger.take_burst_request())
        eye_identity_burst.trigger(EyeIdentityBurstReason::disagreement, now_ms);
}
void log_eye_identity_disagreement_locked(const char* source, std::uint64_t view, int assigned_eye,
    bool calibrated) noexcept;
// Acts on the combined vote. Takes eye_identity_mutex itself; call without it.
void apply_eye_identity_vote(std::uint64_t now_ms) noexcept {
    int decision{};
    std::uint64_t role_revision{}, key{};
    EyeIdentityVote::Scores scores{};
    unsigned provisional = eye_identity_signal_count;
    {
        std::lock_guard lock(eye_identity_mutex);
        decision = eye_identity_ledger.vote().decision(now_ms);
        vote_last_decision = decision;
        role_revision = eye_identity_role_revision;
        if (decision < 0) {
            if (vote_last_provisional_ms && now_ms - vote_last_provisional_ms < provisional_spacing_ms) return;
            provisional = eye_identity_ledger.vote().provisional(now_ms);
            if (provisional >= eye_identity_signal_count) return;
        }
        key = eye_identity_ledger.mapping_key();
        scores = eye_identity_ledger.vote().scores(now_ms);
    }
    if (decision < 0) {
        // Act on the best guess at once; the vote confirms or reverts it.
        if (!eye_identity_vote_allowed()) return;
        const auto revision = provisional_swap_stereo_eye_roles(role_revision, provisional);
        if (!revision) return;
        eye_identity_burst.swapped(now_ms);
        std::lock_guard lock(eye_identity_mutex);
        vote_last_provisional_ms = now_ms;
        ++vote_provisional;
        eye_identity_ledger.vote().restart(now_ms);
        trace_event("EYEID provisional swap check=%s count=%llu roles=%llu",
            eye_identity_signal_name(static_cast<EyeIdentitySignal>(provisional)),
            static_cast<unsigned long long>(vote_provisional), static_cast<unsigned long long>(revision));
        return;
    }
    const auto group_text = [&] {
        char text[160]{};
        std::snprintf(text, sizeof(text), "image=%.1f scene=%.1f camera=%.1f layout=%.1f order=%.1f total=%.1f",
            scores.group[0], scores.group[1], scores.group[2], scores.group[3], scores.group[4], scores.total);
        return std::string(text);
    };
    if (!eye_identity_vote_allowed()) {
        // Markers (or manual eyes, or quad views) own the mapping: report only.
        if (decision != 1) return;
        std::lock_guard lock(eye_identity_mutex);
        if (vote_reported_key == key) return;
        vote_reported_key = key;
        ++vote_would_swap;
        trace_event("EYEID vote would swap the eyes (marker calibration or manual eyes in use) %s", group_text().c_str());
        return;
    }
    if (decision == 1) {
        if (vote_last_swap_ms && now_ms - vote_last_swap_ms < 500U) return;
        const auto revision = swap_stereo_eye_roles(role_revision);
        if (!revision) return;
        eye_identity_burst.swapped(now_ms);
        std::lock_guard lock(eye_identity_mutex);
        vote_last_swap_ms = now_ms;
        vote_last_provisional_ms = 0U;
        ++vote_swaps;
        eye_identity_ledger.vote().restart(now_ms);
        trace_event("EYEID vote swapped the eyes swaps=%llu roles=%llu %s", static_cast<unsigned long long>(vote_swaps),
            static_cast<unsigned long long>(revision), group_text().c_str());
        return;
    }
    if (confirm_stereo_eye_roles(role_revision)) {
        std::lock_guard lock(eye_identity_mutex);
        vote_last_provisional_ms = 0U;
        ++vote_confirms;
        if (vote_confirms <= 8U || vote_confirms % 100U == 0U)
            trace_event("EYEID vote kept the eyes confirms=%llu roles=%llu %s",
                static_cast<unsigned long long>(vote_confirms), static_cast<unsigned long long>(role_revision),
                group_text().c_str());
    }
}

// Called with eye_identity_mutex held.
void log_eye_identity_disagreement_locked(const char* source, std::uint64_t view, int assigned_eye,
    bool calibrated) noexcept {
    const auto count = ++eye_identity_disagreements;
    if (count <= 8U || count % 1000U == 0U) {
        trace_event("EYEID shadow disagreement #%llu source=%s view=%llu assigned_eye=%d calibrated=%u %s",
            static_cast<unsigned long long>(count), source, static_cast<unsigned long long>(view),
            assigned_eye, calibrated ? 1U : 0U, eye_identity_ledger.summary("; ").c_str());
    }
}

// Key of the current evaluation of view_id: the Streamline frame token, or the
// backend's per-evaluation number. Zero means this call is not an evaluation
// the ledger can tell apart (NR passes, internal reuse).
std::uint64_t eye_identity_key(DlssViewId view_id) noexcept {
    if (active_gaze_projection.view == view_id && active_gaze_projection.frame != 0U)
        return static_cast<std::uint64_t>(active_gaze_projection.frame);
    if (active_eye_identity_inputs.view == view_id) return active_eye_identity_inputs.evaluation;
    return 0U;
}

void observe_eye_identity(DlssViewId view_id, const StereoEyeAssignment& given) noexcept {
    if (view_id == 0U) return;
    const auto key = eye_identity_key(view_id);
    if (key == 0U) return;
    const auto& context = active_gaze_projection;
    const bool streamline = context.view == view_id && context.frame != 0U;
    const bool inputs = active_eye_identity_inputs.view == view_id;
    const auto now_ms = GetTickCount64();
    auto assignment = given;
    // Where this evaluation's output went. Some games trade their two DLSS
    // handles between the eyes; side by side outputs then move the eye roles
    // at once, and evidence from before the move no longer counts.
    if (inputs && active_eye_identity_inputs.subrects.valid && !assignment.quad_assigned) {
        const auto place = note_stereo_view_output(view_id, active_eye_identity_inputs.subrects.output_x,
            active_eye_identity_inputs.subrects.output_width);
        if (place.moved || place.swapped) {
            static std::uint64_t logged{};
            if (++logged <= 32U || logged % 100U == 0U)
                trace_event("EYEID output moved view=%llu x=%u->%u roles_swapped=%d roles=%llu",
                    static_cast<unsigned long long>(view_id), place.from_x, place.to_x, place.swapped ? 1 : 0,
                    static_cast<unsigned long long>(place.role_revision));
            eye_identity_burst.trigger(EyeIdentityBurstReason::size_changed, now_ms);
            {
                std::lock_guard lock(eye_identity_mutex);
                eye_identity_ledger.vote().restart(now_ms);
            }
            if (place.swapped) assignment = stereo_eye_assignment(view_id);
        }
        // Once per eye role change: whether the output order decides the eyes.
        static std::uint64_t reported_roles{};
        static int reported_left{-2};
        if (place.current_roles && (place.current_roles != reported_roles || place.left_role != reported_left)) {
            static std::uint64_t reports{};
            if (++reports <= 64U || reports % 100U == 0U)
                trace_event("EYEID output order view=%llu x=%u width=%u left_role=%d roles=%llu",
                    static_cast<unsigned long long>(view_id), active_eye_identity_inputs.subrects.output_x,
                    active_eye_identity_inputs.subrects.output_width, place.left_role,
                    static_cast<unsigned long long>(place.current_roles));
            reported_roles = place.current_roles;
            reported_left = place.left_role;
        }
    }
    const auto now_us = eye_identity_now_us();
    const int assigned = eye_identity_assigned_eye(assignment);
    const bool calibrated = assignment.calibrated;
    // Host declarations are read before taking the ledger lock.
    int host_eye = -1;
    const auto afw_eye = afw_current_source_eye();
    if (afw_eye < 2U) host_eye = static_cast<int>(afw_eye);
    const auto evaluation_projection = streamline ? context.projection
        : inputs ? active_eye_identity_inputs.ngx_projection : GazeProjection{};
    bool host_known = afw_eye < 2U;
    if (host_eye < 0 && evaluation_projection.valid) {
        const auto uevr = afw_stereo_projection();
        if (uevr.valid) {
            host_known = true;
            const auto match = match_gaze_projection_eyes(evaluation_projection, uevr.projections);
            if (match.count == 1U) host_eye = static_cast<int>(match.index);
        }
    }
    {
    std::lock_guard lock(eye_identity_mutex);
    eye_identity_ledger.set_now(now_ms);
    note_eye_identity_mapping_locked(assignment, now_ms);
    bool disagreement{};
    if (streamline) {
        EyeIdentityObservation observation{};
        observation.view = view_id;
        observation.frame = context.frame;
        observation.now_ms = now_ms;
        observation.projection = context.projection;
        observation.pose = context.pose;
        observation.assigned_eye = assigned;
        observation.calibrated = calibrated;
        disagreement |= eye_identity_ledger.observe(observation);
    }
    if (inputs) {
        disagreement |= eye_identity_ledger.observe_atlas(view_id, key, now_ms,
            active_eye_identity_inputs.subrects, assigned, calibrated);
        if (!streamline && eye_identity_ledger.xr_fresh(now_ms) && active_eye_identity_inputs.ngx_projection.valid) {
            disagreement |= eye_identity_ledger.record_view(EyeIdentitySignal::ngx_projection, view_id, key,
                eye_from_projection_center(active_eye_identity_inputs.ngx_projection,
                    eye_identity_ledger.xr_projections()), assigned, calibrated);
        }
    }
    if (host_known)
        disagreement |= eye_identity_ledger.record_view(EyeIdentitySignal::host_declared, view_id, key,
            host_eye, assigned, calibrated);
    // Release order and single-handle alternation count each evaluation once.
    if (eye_identity_ledger.first_time(EyeIdentitySignal::release_order, view_id, key))
        disagreement |= eye_identity_ledger.note_evaluation(view_id, now_us, assigned, calibrated);
    if (disagreement) log_eye_identity_disagreement_locked("evaluation", view_id, assigned, calibrated);
    note_eye_identity_burst_locked(now_ms);
    }
    apply_eye_identity_vote(now_ms);
}

void note_eye_identity_xr(const std::array<GazeProjection, 2>& xr) noexcept {
    std::lock_guard lock(eye_identity_mutex);
    eye_identity_ledger.set_xr_projections(xr, GetTickCount64());
}

constexpr double gaze_stale_seconds = 0.050;
constexpr double gaze_return_seconds = 0.150;
double gaze_hold_seconds(const Settings& settings) {
    return std::clamp(static_cast<double>(settings.gaze_hold_ms), 0.0, 1000.0) / 1000.0;
}

struct AfwGazeState {
    std::array<GazeTemporalPolicyState, 2> temporal{};
    std::array<GazeProjection, 2> projections{};
    std::uint64_t host_generation{}, session{}, swapchain{}, last_display_qpc{}, minimum_publication{};
    std::int64_t display_time{};
    unsigned render_width{}, render_height{}, output_width{}, output_height{}, allocated_width{}, allocated_height{};
    unsigned pattern{}, mode{}, quantum{};
    float width{}, height{}, margin{};
    std::uint32_t native_source{};
    bool configured{}, allocated_with_source{};
};

struct ViewState {
    DlssViewId view_id{};
    GazeMappingPolicyState mapping{};
    GazeTemporalPolicyState temporal{};
    std::int64_t last_snapshot_display_time{};
    std::uint64_t last_snapshot_qpc{};
    bool has_crop{};
    bool calibrated_vertical_flip{};
    bool shared_source{};
    bool manual_mapping{}, manual_right_first{};
    std::uint64_t mapping_session{};
    std::uint32_t mapping_backend{};
    std::array<StereoSourceCrop, 2> source_crops{};
    bool next_jump_visible{};
    FoveationOffsets next_jump_offsets{};
    float next_jump_width{}, next_jump_height{};
    FoveationMask afw_mask{};
    unsigned mapping_log_count{};
    bool logged_mapping_ready{};
    std::uint64_t last_mapping_log_qpc{};
    CropGeometry last_crop{};
    CropGeometry afw_last_crop[2]{};
    bool afw_has_crop[2]{};
    AfwGazeState afw{};
};

std::mutex coordinator_mutex;
GazeCopyGraph copy_graph;
struct PendingCopy { std::uint64_t command_list; GazeCopyEdge edge; };
std::deque<PendingCopy> pending_copies;
std::vector<ViewState> view_states;
GazeDiagnostics diagnostics{};
HMODULE snapshot_module{};
CheekyOpenXRGetGazeSnapshotFn snapshot_function{};
std::uint64_t qpc_frequency{};

[[nodiscard]] std::uint64_t qpc_now() noexcept {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return static_cast<std::uint64_t>(value.QuadPart);
}

[[nodiscard]] double seconds_between(
    const std::uint64_t newer,
    const std::uint64_t older
) noexcept {
    if (newer <= older || qpc_frequency == 0U) return 0.0;
    return static_cast<double>(newer - older) /
        static_cast<double>(qpc_frequency);
}

[[nodiscard]] std::uint64_t canonical_identity(
    IUnknown* const resource
) noexcept {
    if (resource == nullptr) return 0U;
    IUnknown* identity{};
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&identity))) ||
        identity == nullptr) {
        return 0U;
    }
    const auto value = static_cast<std::uint64_t>(
        reinterpret_cast<std::uintptr_t>(identity)
    );
    identity->Release();
    return value;
}

[[nodiscard]] bool load_snapshot(
    CheekyGazeSnapshotV1& snapshot
) noexcept {
    if (snapshot_function == nullptr) {
        HMODULE module{};
        if (GetModuleHandleExW(0U, L"CheekyOpenXRLayer.dll", &module)) {
            const auto function = reinterpret_cast<CheekyOpenXRGetGazeSnapshotFn>(
                GetProcAddress(module, "CheekyOpenXR_GetGazeSnapshot")
            );
            if (function != nullptr) {
                snapshot_module = module;
                snapshot_function = function;
            } else {
                static_cast<void>(FreeLibrary(module));
            }
        }
    }
    diagnostics.layer_present = snapshot_function != nullptr;
    if (snapshot_function == nullptr) return false;
    snapshot = {};
    if (snapshot_function(
            CHEEKY_GAZE_ABI_VERSION, &snapshot, sizeof(snapshot)
        ) == 0U) {
        diagnostics.abi_compatible = false;
        return false;
    }
    diagnostics.abi_compatible = snapshot.abi_version ==
            CHEEKY_GAZE_ABI_VERSION &&
        snapshot.structure_size >= sizeof(snapshot);
    return diagnostics.abi_compatible;
}

// Prefer usable data; preserve OpenVR on equal quality to avoid switching
// sources (and resetting temporal history) every time publication order changes.
constexpr std::uint32_t native_gaze_sources = CHEEKY_GAZE_STATUS_OPENVR | CHEEKY_GAZE_STATUS_LIBOVR;
[[nodiscard]] bool read_native_gaze(const Settings& settings, IUnknown* const resource,
    CheekyGazeSnapshotV1& snapshot, const std::uint64_t native_identity = 0,
    const DlssViewId view_id = 0) noexcept {
    const bool openvr = read_openvr_gaze(settings, resource, snapshot, native_identity);
    CheekyGazeSnapshotV1 libovr{};
    if (!read_libovr_gaze(settings, resource, libovr, native_identity)) return openvr;
    const auto identity = native_identity ? native_identity : canonical_identity(resource);
    const auto assignment = stereo_eye_assignment(view_id);
    const auto now = qpc_now();
    const bool gaze = settings.center_mode != FoveationCenterMode::fixed;
    if (!openvr || native_gaze_quality(libovr, identity, assignment, now, qpc_frequency, gaze) >
        native_gaze_quality(snapshot, identity, assignment, now, qpc_frequency, gaze)) snapshot = libovr;
    return true;
}

[[nodiscard]] ViewState& state_for_view(const DlssViewId view_id) {
    for (auto& state : view_states) {
        if (state.view_id == view_id) return state;
    }
    view_states.push_back({});
    view_states.back().view_id = view_id;
    return view_states.back();
}

[[nodiscard]] FoveationCenter fixed_center(
    const Settings& settings,
    const std::uint32_t render_width,
    const std::uint32_t render_height
) noexcept {
    const auto width = std::clamp(
        static_cast<std::uint32_t>(std::lround(
            static_cast<double>(render_width) *
            std::clamp(settings.width, 0.0F, 1.0F)
        )), 1U, render_width
    );
    const auto height = std::clamp(
        static_cast<std::uint32_t>(std::lround(
            static_cast<double>(render_height) *
            std::clamp(settings.height, 0.0F, 1.0F)
        )), 1U, render_height
    );
    const auto start_x = static_cast<double>(render_width - width) *
        (static_cast<double>(std::clamp(settings.x_offset, -1.0F, 1.0F)) +
         1.0) * 0.5;
    const auto start_y = static_cast<double>(render_height - height) *
        (static_cast<double>(std::clamp(
            settings.height_offset, -1.0F, 1.0F
        )) + 1.0) * 0.5;
    return {
        static_cast<float>((start_x + width * 0.5) / render_width),
        static_cast<float>((start_y + height * 0.5) / render_height),
        settings.gaze_quantization_pixels,
    };
}

[[nodiscard]] bool exact_view_match(
    const CheekyGazeViewV1& view,
    const std::uint64_t resource_identity,
    const std::uint32_t output_origin_x,
    const std::uint32_t output_origin_y,
    const std::uint32_t output_width,
    const std::uint32_t output_height
) noexcept {
    return (view.flags & CHEEKY_GAZE_VIEW_RESOURCE_VALID) != 0U &&
        view.array_index == 0U &&
        view.resource_identity == resource_identity &&
        view.image_rect_x == static_cast<std::int32_t>(output_origin_x) &&
        view.image_rect_y == static_cast<std::int32_t>(output_origin_y) &&
        view.image_rect_width == output_width &&
        view.image_rect_height == output_height;
}

// Resource identity: the DLSS output is, or was copied unchanged into, exactly
// one submitted eye image/rect. Called with coordinator_mutex held.
void observe_eye_identity_resource(DlssViewId view_id, const StereoEyeAssignment& assignment,
    const CheekyGazeSnapshotV1& snapshot, std::uint64_t resource_identity, std::uint32_t output_origin_x,
    std::uint32_t output_origin_y, std::uint32_t output_width, std::uint32_t output_height) noexcept {
    const auto key = eye_identity_key(view_id);
    if (key == 0U || snapshot.view_count != 2U) return;
    const GazeCopyRegion source{resource_identity, 0U, output_origin_x, output_origin_y, output_width, output_height};
    const auto now = GetTickCount64();
    unsigned matches{};
    int eye = -1;
    for (std::uint32_t index{}; index < 2U; ++index) {
        const auto& target = snapshot.views[index];
        bool match = exact_view_match(target, resource_identity, output_origin_x, output_origin_y,
            output_width, output_height);
        if (!match && (target.flags & CHEEKY_GAZE_VIEW_RESOURCE_VALID) != 0U && target.array_index == 0U &&
            target.image_rect_x >= 0 && target.image_rect_y >= 0) {
            match = copy_graph.reaches(source, {target.resource_identity, 0U,
                static_cast<std::uint32_t>(target.image_rect_x), static_cast<std::uint32_t>(target.image_rect_y),
                target.image_rect_width, target.image_rect_height}, now);
        }
        if (match) { ++matches; eye = static_cast<int>(index); }
    }
    // Both eyes reached from one output is a shared source, not an identity.
    if (matches != 1U) eye = -1;
    const int assigned = eye_identity_assigned_eye(assignment);
    {
        std::lock_guard lock(eye_identity_mutex);
        eye_identity_ledger.set_now(now);
        note_eye_identity_mapping_locked(assignment, now);
        if (eye_identity_ledger.record_view(EyeIdentitySignal::resource_identity, view_id, key, eye, assigned,
                assignment.calibrated))
            log_eye_identity_disagreement_locked("resource", view_id, assigned, assignment.calibrated);
        note_eye_identity_burst_locked(now);
    }
    // The vote is applied by the next evaluation: this runs under
    // coordinator_mutex, which must not be held while swapping roles.
}

void update_diagnostics_view(
    const std::uint32_t index,
    const CheekyGazeSnapshotV1& snapshot
) noexcept {
    if (index >= diagnostics.views.size()) return;
    auto& target = diagnostics.views[index];
    target.center_u = snapshot.views[index].center_u;
    target.center_v = snapshot.views[index].center_v;
    const auto& source = snapshot.views[index];
    target.xr_resource = source.resource_identity;
    target.xr_x = source.image_rect_x; target.xr_y = source.image_rect_y;
    target.xr_width = source.image_rect_width; target.xr_height = source.image_rect_height;
    target.xr_array = source.array_index;
}

bool calculate_afw_crop(const Settings& settings, DlssViewId view_id, IUnknown* output,
    unsigned rw, unsigned rh, unsigned ow, unsigned oh, unsigned ox, unsigned oy,
    CropGeometry& crop, bool& reset, const CheekyGazeSnapshotV1* supplied, FoveationCenter* resolved) noexcept {
    std::lock_guard lock(coordinator_mutex);
    auto& state = state_for_view(view_id);
    auto& afw = state.afw;
    diagnostics.afw_bilateral = true; diagnostics.afw_fresh_sample = false;
    diagnostics.using_gaze = false; diagnostics.alignment_source = 0;
    for (auto& eye : diagnostics.views) eye = {};
    state.next_jump_visible = false;
    state.afw_mask = settings.afw_mask;
    const auto finish = [&](bool valid, bool sample = false, bool epoch = false) {
        if (!valid) return false;
        if (epoch) state.afw_has_crop[0] = state.afw_has_crop[1] = false;
        const auto source = settings.afw_source_eye;
        const auto previous = source < 2 ? state.afw_last_crop[source] : state.last_crop;
        const bool previous_valid = source < 2 ? state.afw_has_crop[source] : state.has_crop;
        const auto decision = evaluate_gaze_reset(
            {previous.input_base_x, previous.input_base_y, previous.input_width, previous.input_height, previous_valid},
            {crop.input_base_x, crop.input_base_y, crop.input_width, crop.input_height, true},
            sample, epoch);
        reset = decision.reason != GazeResetReason::none;
        diagnostics.last_reset_reason = decision.reason;
        state.last_crop = crop; state.has_crop = true;
        // Track crop geometry separately for each eye when AFW alternates sources.
        if (source < 2) { state.afw_last_crop[source] = crop; state.afw_has_crop[source] = true; }
        auto selected = settings;
        selected.width = static_cast<float>(crop.input_width) / rw;
        selected.height = static_cast<float>(crop.input_height) / rh;
        const auto offsets = foveation_offsets_from_geometry(crop, rw, rh);
        selected.x_offset = offsets.x; selected.height_offset = offsets.y;
        if (!settings.afw_nr_coverage)
            note_afw_coverage(selected, afw_projection_matches_output(afw_stereo_projection(), ow, oh, ox, oy),
                diagnostics.using_gaze);
        if (resolved) *resolved = foveation_center_from_geometry(crop, rw, rh);
        return true;
    };
    const auto fallback = [&] { return finish(calculate_crop(settings, rw, rh, ow, oh, ox, oy, crop)); };
    const auto projection = afw_stereo_projection();
    const bool source_known = afw_has_source_projection(settings, &projection);
    if (!rw || !rh || !ow || !oh) return false;
    if (settings.center_mode == FoveationCenterMode::fixed || !afw_projection_matches_output(projection, ow, oh, ox, oy)) {
        afw = {};
        return fallback();
    }
    if (!qpc_frequency) { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); qpc_frequency = f.QuadPart; }
    const auto now = qpc_now();
    CheekyGazeSnapshotV1 snapshot{};
    bool loaded = supplied ? (snapshot = *supplied, snapshot.abi_version == CHEEKY_GAZE_ABI_VERSION && snapshot.structure_size >= sizeof(snapshot))
        : load_snapshot(snapshot);
    if (!supplied && (!loaded || !snapshot.session_generation)) loaded = read_native_gaze(settings, output, snapshot, 0, view_id);
    bool projection_changed{};
    for (unsigned eye = 0; eye < 2; ++eye) projection_changed |= !gaze_projection_matches(afw.projections[eye], projection.projections[eye]);
    const bool mode_changed = afw.configured && (afw.mode != static_cast<unsigned>(settings.center_mode) || afw.pattern != settings.simulation_pattern);
    const bool epoch = !afw.configured || mode_changed || projection_changed || afw.host_generation != projection.generation ||
        afw.render_width != rw || afw.render_height != rh || afw.output_width != ow || afw.output_height != oh ||
        afw.width != settings.afw_gaze_width || afw.height != settings.afw_gaze_height ||
        afw.margin != settings.afw_warp_margin ||
        afw.quantum != settings.gaze_quantization_pixels ||
        (loaded && (afw.session != snapshot.session_generation || afw.swapchain != snapshot.swapchain_generation ||
            afw.native_source != (snapshot.status_flags & native_gaze_sources)));
    if (epoch) {
        afw = {};
        afw.configured = true; afw.projections = projection.projections; afw.host_generation = projection.generation;
        afw.render_width = rw; afw.render_height = rh; afw.output_width = ow; afw.output_height = oh;
        afw.width = settings.afw_gaze_width; afw.height = settings.afw_gaze_height; afw.margin = settings.afw_warp_margin;
        afw.quantum = settings.gaze_quantization_pixels; afw.mode = static_cast<unsigned>(settings.center_mode); afw.pattern = settings.simulation_pattern;
        afw.session = snapshot.session_generation; afw.swapchain = snapshot.swapchain_generation;
        afw.native_source = snapshot.status_flags & native_gaze_sources;
        afw.minimum_publication = mode_changed ? now : 0;
    }
    if (loaded && afw.display_time != snapshot.predicted_display_time) {
        afw.display_time = snapshot.predicted_display_time; afw.last_display_qpc = now;
    }
    constexpr auto required = CHEEKY_GAZE_STATUS_LAYER_ACTIVE | CHEEKY_GAZE_STATUS_SESSION_FOCUSED | CHEEKY_GAZE_STATUS_GAZE_VALID;
    bool valid = loaded && snapshot.view_count == 2 && snapshot.session_generation && snapshot.predicted_display_time &&
        (snapshot.status_flags & required) == required && !(snapshot.status_flags & CHEEKY_GAZE_STATUS_UNSUPPORTED_VIEW_CONFIG) &&
        ((snapshot.status_flags & CHEEKY_GAZE_STATUS_SIMULATED) != 0) == (settings.center_mode == FoveationCenterMode::simulated_gaze) &&
        snapshot.publication_qpc && now >= snapshot.publication_qpc && snapshot.publication_qpc >= afw.minimum_publication &&
        seconds_between(now, snapshot.publication_qpc) <= gaze_stale_seconds && seconds_between(now, afw.last_display_qpc) <= gaze_stale_seconds;
    std::array<FoveationCenter, 2> raw{};
    for (unsigned eye = 0; eye < 2; ++eye) {
        const auto& source = snapshot.views[eye];
        valid &= source.structure_size >= sizeof(source) && source.view_index == eye && (source.flags & CHEEKY_GAZE_VIEW_ORIENTATION_VALID) &&
            afw_project_gaze(source, projection.projections[eye], source.center_u, source.center_v, raw[eye]);
    }
    diagnostics.status_flags = loaded ? snapshot.status_flags : 0;
    diagnostics.sample_age_ms = loaded && snapshot.publication_qpc && now >= snapshot.publication_qpc
        ? static_cast<float>(seconds_between(now, snapshot.publication_qpc) * 1000.) : -1.F;
    diagnostics.afw_fresh_sample = valid;
    if (loaded) strncpy_s(diagnostics.runtime_name, snapshot.runtime_name, _TRUNCATE);
    if (!valid && !afw.temporal[0].has_filtered && !afw.temporal[1].has_filtered && !afw.allocated_width) return fallback();
    CropGeometry fixed{};
    if (!calculate_crop(settings, rw, rh, ow, oh, ox, oy, fixed)) return false;
    const auto fixed_center = foveation_center_from_geometry(fixed, rw, rh);
    AfwGazeBounds bounds;
    FoveationMask mask{};
    bool tracking{};
    const bool preview_fallback = gaze_fallback_preview_enabled(settings);
    const bool focus_lost = loaded && !(snapshot.status_flags & CHEEKY_GAZE_STATUS_SESSION_FOCUSED);
    for (unsigned eye = 0; eye < 2; ++eye) {
        if (focus_lost) afw.temporal[eye] = {};
        const auto eye_fallback = source_known ? afw_project_between_eyes(fixed_center,
            projection.projections[settings.afw_source_eye], projection.projections[eye]) : fixed_center;
        const auto filtered = update_gaze_temporal_policy(afw.temporal[eye],
            {seconds_between(now, 0), snapshot.predicted_display_time, raw[eye].u, raw[eye].v,
                eye_fallback.u, eye_fallback.v, settings.gaze_smoothing_ms, gaze_hold_seconds(settings), gaze_return_seconds, valid});
        if (preview_fallback) {
            diagnostics.views[eye].center_u = eye_fallback.u;
            diagnostics.views[eye].center_v = eye_fallback.v;
            continue;
        }
        tracking |= filtered.using_gaze;
        bounds.include({filtered.center_u, filtered.center_v, 1}, settings.afw_gaze_width, settings.afw_gaze_height);
        afw_mask_include(mask, {filtered.center_u, filtered.center_v, 1}, settings.afw_gaze_width, settings.afw_gaze_height,
            settings.afw_warp_margin, &projection, eye, settings.afw_source_eye);
        // Filtering never cuts the actual fresh gaze out of the sharp region.
        if (valid) {
            bounds.include(raw[eye], settings.afw_gaze_width, settings.afw_gaze_height);
            afw_mask_include(mask, raw[eye], settings.afw_gaze_width, settings.afw_gaze_height, settings.afw_warp_margin,
                &projection, eye, settings.afw_source_eye);
        }
        diagnostics.views[eye].center_u = filtered.center_u; diagnostics.views[eye].center_v = filtered.center_v;
    }
    if (tracking) bounds.pad(settings.afw_warp_margin);
    else {
        bounds = {};
        bounds.include(fixed_center, static_cast<float>(fixed.input_width) / rw, static_cast<float>(fixed.input_height) / rh);
    }
    state.afw_mask = tracking ? mask : settings.afw_mask;
    if (source_known && state.afw_mask.count) {
        const auto b = afw_mask_extent(state.afw_mask, &projection, settings.afw_source_eye);
        bounds = {b.left, b.top, b.right, b.bottom};
    }
    // An allocation chosen without source-eye metadata spans both eyes'
    // unmapped regions, wider by the lens asymmetry. Replace it once, when
    // the source eye becomes known.
    if (afw.allocated_width && !afw.allocated_with_source && source_known) afw.allocated_width = afw.allocated_height = 0;
    if (!afw.allocated_width) {
        // Source-eye metadata can briefly disappear. That changes placement,
        // not the allocation chosen when this gaze session began.
        afw.allocated_with_source = source_known;
        const auto budget = afw_gaze_budget(settings, projection);
        afw.allocated_width = afw_gaze_size(budget.width, rw, settings.gaze_quantization_pixels);
        afw.allocated_height = afw_gaze_size(budget.height, rh, settings.gaze_quantization_pixels);
    }
    // Prefer fresh gaze when smoothing lags outside the fixed budget. Never
    // enlarge the allocation to span a saccade or a tracking-loss transition.
    if (valid && !preview_fallback) {
        FoveationMask fresh_mask{};
        for (unsigned eye = 0; eye < 2; ++eye)
            afw_mask_include(fresh_mask, raw[eye], settings.afw_gaze_width, settings.afw_gaze_height,
                settings.afw_warp_margin, &projection, eye, settings.afw_source_eye);
        const auto fresh_bounds = afw_mask_extent(fresh_mask);
        const auto fit = [](float center, float lo, float hi, float size) {
            if (hi - lo >= size) return (lo + hi) * .5F;
            return std::clamp(center, hi - size * .5F, lo + size * .5F);
        };
        const float u = fit((bounds.left + bounds.right) * .5F, fresh_bounds.left, fresh_bounds.right, float(afw.allocated_width) / rw);
        const float v = fit((bounds.top + bounds.bottom) * .5F, fresh_bounds.top, fresh_bounds.bottom, float(afw.allocated_height) / rh);
        bounds = {u, v, u, v};
    }
    const auto x = afw_gaze_start((bounds.left + bounds.right) * .5F, rw, afw.allocated_width, settings.gaze_quantization_pixels);
    const auto y = afw_gaze_start((bounds.top + bounds.bottom) * .5F, rh, afw.allocated_height, settings.gaze_quantization_pixels);
    auto parameters = foveation_parameters(settings);
    parameters.width = static_cast<float>(afw.allocated_width) / rw;
    parameters.height = static_cast<float>(afw.allocated_height) / rh;
    if (valid && !preview_fallback && settings.show_next_jump_target && settings.center_mode == FoveationCenterMode::simulated_gaze &&
            (settings.simulation_pattern == 2U || settings.simulation_pattern == 3U)) {
        AfwGazeBounds next;
        FoveationMask next_mask{};
        bool next_valid = true;
        for (unsigned eye = 0; eye < 2; ++eye) {
            FoveationCenter target;
            const auto& source = snapshot.views[eye];
            const bool projected = (source.flags & CHEEKY_GAZE_VIEW_NEXT_JUMP_VALID) &&
                afw_project_gaze(source, projection.projections[eye], source.next_jump_u, source.next_jump_v, target);
            next_valid &= projected;
            if (projected) {
                next.include(target, settings.afw_gaze_width, settings.afw_gaze_height);
                afw_mask_include(next_mask, target, settings.afw_gaze_width, settings.afw_gaze_height, settings.afw_warp_margin,
                    &projection, eye, settings.afw_source_eye);
            }
        }
        if (next_valid) {
            next.pad(settings.afw_warp_margin);
            const auto nw = afw.allocated_width, nh = afw.allocated_height;
            if (source_known) {
                const auto b = afw_mask_extent(next_mask, &projection, settings.afw_source_eye);
                next = {b.left, b.top, b.right, b.bottom};
            }
            const auto nx = afw_gaze_start((next.left + next.right) * .5F, rw, nw, settings.gaze_quantization_pixels);
            const auto ny = afw_gaze_start((next.top + next.bottom) * .5F, rh, nh, settings.gaze_quantization_pixels);
            CropGeometry preview{nx, ny, nw, nh};
            state.next_jump_visible = true;
            state.next_jump_offsets = foveation_offsets_from_geometry(preview, rw, rh);
            state.next_jump_width = static_cast<float>(nw) / rw;
            state.next_jump_height = static_cast<float>(nh) / rh;
        }
    }
    diagnostics.using_gaze = tracking;
    return finish(calculate_foveation_geometry_at_center(parameters,
        {(x + afw.allocated_width * .5F) / rw, (y + afw.allocated_height * .5F) / rh, 1},
        rw, rh, ow, oh, ox, oy, crop), valid, epoch);
}

}  // namespace

void sync_openxr_gaze_settings(const Settings& settings) noexcept {
    if (const auto module = GetModuleHandleW(L"CheekyOpenXRLayer.dll")) {
        using SetSimulationFn = void(__cdecl*)(std::uint32_t);
        const auto set_simulation = reinterpret_cast<SetSimulationFn>(
            GetProcAddress(module, "CheekyOpenXR_SetSimulatedGaze"));
        const auto set_pattern = reinterpret_cast<SetSimulationFn>(
            GetProcAddress(module, "CheekyOpenXR_SetSimulationPattern"));
        const auto set_independent = reinterpret_cast<SetSimulationFn>(
            GetProcAddress(module, "CheekyOpenXR_SetIndependentGaze"));
        if (set_independent) set_independent(settings.independent_openxr_gaze ? 1U : 0U);
        if (set_pattern != nullptr) set_pattern(settings.simulation_pattern);
        if (set_simulation != nullptr) {
            set_simulation(settings.center_mode == FoveationCenterMode::simulated_gaze ? 1U : 0U);
        }
    }
}

// When a game DLSS call last placed its focus area, which fills in `diagnostics`.
std::atomic<std::uint64_t> last_placement_tick{};

thread_local const ScopedCoordinatedCrop* coordinated_crop_override{};
ScopedCoordinatedCrop::ScopedCoordinatedCrop(DlssViewId view, const CropGeometry& value,
    bool reset_history, const FoveationCenter* resolved_center) noexcept : view_id(view), crop(value), reset(reset_history),
    center(resolved_center ? *resolved_center : FoveationCenter{}), has_center(resolved_center != nullptr),
    previous(coordinated_crop_override) { coordinated_crop_override = this; }
ScopedCoordinatedCrop::~ScopedCoordinatedCrop() { coordinated_crop_override = previous; }

bool calculate_coordinated_crop(
    const Settings& settings,
    const DlssViewId view_id,
    IUnknown* const output_resource,
    const std::uint32_t render_width,
    const std::uint32_t render_height,
    const std::uint32_t output_width,
    const std::uint32_t output_height,
    const std::uint32_t output_origin_x,
    const std::uint32_t output_origin_y,
    CropGeometry& crop,
    bool& reset_history,
    const CheekyGazeSnapshotV1* supplied_snapshot,
    FoveationCenter* resolved_center,
    std::uint64_t native_resource_identity
) noexcept {
    // A quad projection view is already a complete center/peripheral image.
    // Bypass two-eye placement, gaze mapping and any cached crop overrides.
    if(const auto full=settings_for_view(settings,view_id);full.quad_view_mode){
        reset_history=false;
        if(resolved_center)*resolved_center={.5F,.5F};
        return calculate_crop(full,render_width,render_height,output_width,output_height,
            output_origin_x,output_origin_y,crop);
    }
    if (coordinated_crop_override && coordinated_crop_override->view_id == view_id && view_id != 0U) {
        crop = coordinated_crop_override->crop;
        reset_history = coordinated_crop_override->reset;
        if (resolved_center) *resolved_center = coordinated_crop_override->has_center
            ? coordinated_crop_override->center
            : foveation_center_from_geometry(crop, render_width, render_height);
        // The crop was placed earlier (DLSS-NR), before this evaluation's
        // inputs were known; the checks see them only here. Each check counts
        // an evaluation once, so a second call does not count twice.
        observe_eye_identity(view_id, stereo_eye_assignment(view_id));
        return true;
    }
    last_placement_tick.store(GetTickCount64(), std::memory_order_relaxed);
    reset_history = false;
    auto fixed_settings = settings_for_view(settings, view_id);
    const bool use_gaze = settings.center_mode != FoveationCenterMode::fixed;
    const bool automatic = settings.auto_stereo_alignment;
    const auto aligned_offset = placement_height_offset(settings, true);
    if (use_gaze) fixed_settings.height_offset = settings.gaze_fallback_fixed_offset;
    if (resolved_center) *resolved_center = fixed_center(fixed_settings, render_width, render_height);
    const auto eye_assignment = stereo_eye_assignment(view_id);
    observe_eye_identity(view_id, eye_assignment);
    sync_openxr_gaze_settings(settings);
    if (settings.eye_independent_coverage) {
        return calculate_afw_crop(settings, view_id, output_resource, render_width, render_height,
            output_width, output_height, output_origin_x, output_origin_y, crop, reset_history, supplied_snapshot, resolved_center);
    }
    {
        std::lock_guard lock(coordinator_mutex);
        diagnostics.afw_bilateral = false;
        diagnostics.afw_fresh_sample = false;
    }
    if (!uses_coordinated_center(settings)) {
        std::lock_guard lock(coordinator_mutex);
        diagnostics.alignment_source = 0U;
        diagnostics.using_gaze = false;
        if (eye_assignment.assigned && eye_assignment.eye_index < diagnostics.views.size()) {
            auto& view = diagnostics.views[eye_assignment.eye_index];
            const auto center = fixed_center(fixed_settings, render_width, render_height);
            view.alignment_source = 0U;
            view.aligned_u = center.u; view.aligned_v = center.v;
        }
        return calculate_foveation_geometry(
            foveation_parameters(fixed_settings), render_width, render_height,
            output_width, output_height, output_origin_x, output_origin_y, crop
        );
    }

    std::lock_guard lock(coordinator_mutex);
    state_for_view(view_id).next_jump_visible = false;
    const auto camera = active_gaze_projection.view == view_id ?
        active_gaze_projection.projection : GazeProjection{};
    // A projection belongs to the current DLSS view, so this route does not
    // depend on guessed left/right evaluation order. Require stereo and a
    // full local view; packed subrect projections need explicit XR mapping.
    bool calibrated_vertical_flip{};
    const auto aligned_center = [&](const CheekyGazeViewV1* xr_view) {
        auto center = fixed_center(fixed_settings, render_width, render_height);
        float u{}, v{};
        unsigned source{};
        if (automatic && xr_view && (xr_view->flags & CHEEKY_GAZE_VIEW_FORWARD_VALID) != 0U &&
            std::isfinite(xr_view->forward_u) && std::isfinite(xr_view->forward_v)) {
            u = xr_view->forward_u;
            v = calibrated_vertical_flip ? 1.F - xr_view->forward_v : xr_view->forward_v;
            source = (diagnostics.status_flags & CHEEKY_GAZE_STATUS_LIBOVR) != 0U ? 4U :
                (diagnostics.status_flags & CHEEKY_GAZE_STATUS_OPENVR) != 0U ? 3U : 2U;
        } else if (automatic && has_multiple_stereo_views() && output_origin_x == 0U && output_origin_y == 0U &&
            projection_forward_center(camera, u, v)) {
            source = 1U;
        }
        diagnostics.alignment_source = source;
        if (source != 0U) center = {u, v, 1U};
        if (automatic && (!use_gaze || source != 0U)) {
            center.v = std::clamp(center.v + 0.5F * aligned_offset, 0.F, 1.F);
            center.quantization_pixels = 1U;
        }
        const auto index = xr_view ? xr_view->view_index : eye_assignment.eye_index;
        if ((xr_view || eye_assignment.assigned) && index < diagnostics.views.size()) {
            auto& view = diagnostics.views[index];
            view.alignment_source = source;
            view.aligned_u = center.u; view.aligned_v = center.v;
            if (xr_view && eye_assignment.shared_source) {
                auto& other = diagnostics.views[1 - index];
                other.alignment_source = source;
                other.aligned_u = center.u; other.aligned_v = center.v;
            }
        }
        return center;
    };
    const auto auto_crop = [&](const CheekyGazeViewV1* xr_view, bool remapped = false) {
        const auto center = aligned_center(xr_view);
        if (resolved_center) *resolved_center = center;
        const bool valid = diagnostics.alignment_source == 0U && (use_gaze || !automatic || aligned_offset == 0.F)
            ? calculate_foveation_geometry(foveation_parameters(fixed_settings), render_width, render_height, output_width,
                output_height, output_origin_x, output_origin_y, crop)
            : calculate_foveation_geometry_at_center(foveation_parameters(fixed_settings),
                center, render_width, render_height, output_width, output_height,
                output_origin_x, output_origin_y, crop);
        diagnostics.using_gaze = false;
        if (valid) {
            auto& state = state_for_view(view_id);
            // The backend's crop-motion correction handles alignment changes
            // that move the crop while keeping its size and view mapping.
            const auto decision = evaluate_gaze_reset(
                {state.last_crop.input_base_x, state.last_crop.input_base_y,
                    state.last_crop.input_width, state.last_crop.input_height, state.has_crop},
                {crop.input_base_x, crop.input_base_y, crop.input_width, crop.input_height, true},
                false, remapped);
            reset_history |= decision.reason != GazeResetReason::none;
            if (reset_history) {
                diagnostics.last_reset_reason = decision.reason;
                trace_event("VR alignment history reset view=%llu reason=%u",
                    static_cast<unsigned long long>(view_id), static_cast<unsigned>(decision.reason));
            }
            state.last_crop = crop;
            state.has_crop = true;
        }
        return valid;
    };
    if (qpc_frequency == 0U) {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        qpc_frequency = static_cast<std::uint64_t>(frequency.QuadPart);
    }
    CheekyGazeSnapshotV1 snapshot{};
    // Callers can supply a frame snapshot; otherwise read the live layer.
    bool loaded = supplied_snapshot
        ? (snapshot = *supplied_snapshot, snapshot.abi_version == CHEEKY_GAZE_ABI_VERSION &&
            snapshot.structure_size >= sizeof(snapshot))
        : load_snapshot(snapshot);
    if (!supplied_snapshot && (!loaded || snapshot.session_generation == 0U)) {
        if (read_native_gaze(settings, output_resource, snapshot, native_resource_identity, view_id)) {
            loaded = true;
            diagnostics.layer_present = true; // Runtime adapter present; UI labels this generically.
            diagnostics.abi_compatible = true;
        }
    }
    if (!loaded) return auto_crop(nullptr);
    diagnostics.status_flags = snapshot.status_flags;
    static_cast<void>(strncpy_s(
        diagnostics.runtime_name, snapshot.runtime_name, _TRUNCATE
    ));
    const auto now = qpc_now();
    diagnostics.mapping_ambiguous =
        (snapshot.status_flags & CHEEKY_GAZE_STATUS_AMBIGUOUS_RESOURCE) != 0U;

    const auto resource_identity = native_resource_identity?native_resource_identity:canonical_identity(output_resource);
    if (resource_identity) eye_calibration_observe_output(snapshot, output_width, output_height, native_resource_identity != 0);
    std::uint32_t matched_index{UINT32_MAX};
    std::uint32_t match_count{};
    bool packed_stereo_match{};
    bool layout_stereo_match{};
    bool copy_match{};
    bool projection_match{};
    const bool openvr_snapshot = (snapshot.status_flags & CHEEKY_GAZE_STATUS_OPENVR) != 0U;
    const bool marker_match = eye_assignment.calibrated && snapshot.view_count == 2U &&
        (openvr_snapshot ? eye_assignment.calibration_session == 0 :
            eye_assignment.calibration_session != 0 && eye_assignment.calibration_session == snapshot.session_generation);
    if (marker_match) {
        const auto& crop_mapping = eye_assignment.source_crops[eye_assignment.eye_index];
        if (!crop_mapping.valid || crop_mapping.source_width != output_width ||
            crop_mapping.source_height != output_height ||
            (eye_assignment.shared_source && !eye_assignment.source_crops[1].valid)) {
            // Identity may outlive geometric verification. Never treat stale
            // submitted UVs as source UVs while reacquiring the crop.
            state_for_view(view_id).temporal = {};
            return auto_crop(nullptr);
        }
        for (unsigned eye = 0; eye < 2; ++eye) {
            const auto& p = eye_assignment.source_crops[eye];
            auto& v = snapshot.views[eye];
            const auto map = [&](float& u, float& y) {
                u = p.x + u * p.width;
                y = p.y + (eye_assignment.vertical_flip ? 1.F-y : y) * p.height;
            };
            map(v.center_u, v.center_v);
            map(v.forward_u, v.forward_v);
            map(v.next_jump_u, v.next_jump_v);
        }
    }
    // The calibrated transform above already includes the vertical flip.
    calibrated_vertical_flip = false;
    const bool shared_source = marker_match && eye_assignment.shared_source;
    // Both submitted images were verified to contain the same source. That
    // source gets one binocular center, not an arbitrary left/right role.
    CheekyGazeViewV1 shared_view = snapshot.views[0];
    if (shared_source) {
        const auto& other = snapshot.views[1];
        shared_view.flags &= other.flags;
        shared_view.center_u = (shared_view.center_u + other.center_u) * .5F;
        shared_view.center_v = (shared_view.center_v + other.center_v) * .5F;
        shared_view.forward_u = (shared_view.forward_u + other.forward_u) * .5F;
        shared_view.forward_v = (shared_view.forward_v + other.forward_v) * .5F;
        shared_view.next_jump_u = (shared_view.next_jump_u + other.next_jump_u) * .5F;
        shared_view.next_jump_v = (shared_view.next_jump_v + other.next_jump_v) * .5F;
    }
    if (marker_match) { matched_index = eye_assignment.eye_index; match_count = 1U; }
    std::array<GazeProjection, 2> xr_projections{};
    for (unsigned i = 0; i < (std::min)(snapshot.view_count, CHEEKY_GAZE_MAX_VIEWS); ++i) {
        const auto& v = snapshot.views[i];
        xr_projections[i] = {std::tan(v.fov_left), std::tan(v.fov_right),
            std::tan(v.fov_up), std::tan(v.fov_down), (v.flags & CHEEKY_GAZE_VIEW_FOV_VALID) != 0U};
    }
    if (snapshot.view_count == 2U) note_eye_identity_xr(xr_projections);
    observe_eye_identity_resource(view_id, eye_assignment, snapshot, resource_identity,
        output_origin_x, output_origin_y, output_width, output_height);
    for (std::uint32_t index{};
         index < (std::min)(snapshot.view_count, CHEEKY_GAZE_MAX_VIEWS);
         ++index) {
        if (marker_match) break;
        if (exact_view_match(
                snapshot.views[index], resource_identity,
                output_origin_x, output_origin_y,
                output_width, output_height
            )) {
            matched_index = index;
            ++match_count;
        }
    }
    if (match_count == 0U) {
        const GazeCopyRegion source{resource_identity, 0U, output_origin_x,
            output_origin_y, output_width, output_height};
        for (std::uint32_t index{}; index < (std::min)(snapshot.view_count, CHEEKY_GAZE_MAX_VIEWS); ++index) {
            const auto& target = snapshot.views[index];
            if ((target.flags & CHEEKY_GAZE_VIEW_RESOURCE_VALID) == 0U ||
                target.array_index != 0U || target.image_rect_x < 0 || target.image_rect_y < 0) continue;
            if (copy_graph.reaches(source, {target.resource_identity, 0U,
                    static_cast<std::uint32_t>(target.image_rect_x),
                    static_cast<std::uint32_t>(target.image_rect_y),
                    target.image_rect_width, target.image_rect_height}, GetTickCount64())) {
                matched_index = index;
                ++match_count;
                copy_match = true;
            }
        }
    }
    if (match_count == 0U && camera.valid && snapshot.view_count == 2 &&
        xr_projections[0].valid && xr_projections[1].valid &&
        output_origin_x == 0 && output_origin_y == 0 &&
        (snapshot.status_flags & CHEEKY_GAZE_STATUS_MAPPING_READY) != 0U &&
        (snapshot.status_flags & CHEEKY_GAZE_STATUS_UNSUPPORTED_VIEW_CONFIG) == 0U) {
        const auto projection_result = match_gaze_projection_eyes(camera, xr_projections);
        match_count = projection_result.count;
        matched_index = projection_result.index;
        if (match_count == 1U) {
            const auto& v = snapshot.views[matched_index];
            if (v.image_rect_width == output_width && v.image_rect_height == output_height)
                projection_match = true;
            else match_count = 0U;
        }
    }
    if (match_count == 0U && eye_assignment.assigned &&
        (snapshot.status_flags & CHEEKY_GAZE_STATUS_MAPPING_READY) != 0U &&
        (snapshot.status_flags &
         CHEEKY_GAZE_STATUS_UNSUPPORTED_VIEW_CONFIG) == 0U) {
        PackedStereoMappingInput packed_input{};
        packed_input.view_count = snapshot.view_count;
        packed_input.dlss_eye_index = eye_assignment.eye_index;
        packed_input.output_origin_x = output_origin_x;
        packed_input.output_origin_y = output_origin_y;
        packed_input.output_width = output_width;
        packed_input.output_height = output_height;
        for (std::uint32_t index{}; index < 2U; ++index) {
            const auto& source = snapshot.views[index];
            packed_input.views[index] = {
                source.image_rect_x,
                source.image_rect_y,
                source.image_rect_width,
                source.image_rect_height,
                source.array_index,
                source.resource_identity,
                source.swapchain_identity,
                (source.flags & CHEEKY_GAZE_VIEW_RESOURCE_VALID) != 0U,
            };
        }
        const auto packed_index = select_packed_stereo_gaze_view(packed_input);
        if (packed_index != unmapped_gaze_view) {
            matched_index = packed_index;
            match_count = 1U;
            packed_stereo_match = true;
        }
    }
    // Explicit manual fallback: dimensions cannot prove eye identity or UV geometry.
    // Never reuse calibrated roles after their session/backend proof was rejected.
    if (settings.manual_stereo_mapping && match_count == 0U &&
        eye_assignment.assigned && !eye_assignment.calibrated && snapshot.view_count == 2U &&
        snapshot.session_generation != 0 &&
        (snapshot.status_flags & CHEEKY_GAZE_STATUS_MAPPING_READY) != 0U &&
        (snapshot.status_flags & (CHEEKY_GAZE_STATUS_UNSUPPORTED_VIEW_CONFIG |
            CHEEKY_GAZE_STATUS_AMBIGUOUS_RESOURCE)) == 0U) {
        std::uint32_t layout_views{};
        for (std::uint32_t index{}; index < 2U; ++index) {
            const auto& view = snapshot.views[index];
            if ((view.flags & CHEEKY_GAZE_VIEW_RESOURCE_VALID) == 0U || !view.resource_identity) continue;
            if (view.array_index != 0U) continue;
            if (view.image_rect_x != static_cast<std::int32_t>(output_origin_x) ||
                view.image_rect_y != static_cast<std::int32_t>(output_origin_y) ||
                view.image_rect_width != output_width ||
                view.image_rect_height != output_height) continue;
            ++layout_views;
        }
        if (layout_views == 2U) {
            const bool distinct_swapchains =
                snapshot.views[0].swapchain_identity != snapshot.views[1].swapchain_identity;
            if (distinct_swapchains && snapshot.views[0].swapchain_identity &&
                snapshot.views[1].swapchain_identity &&
                snapshot.views[0].resource_identity != snapshot.views[1].resource_identity) {
                matched_index = eye_assignment.eye_index; // right-first is applied to the eye already
                match_count = 1U;
                layout_stereo_match = true;
            }
        }
    }
    diagnostics.mapping_ambiguous = diagnostics.mapping_ambiguous ||
        match_count > 1U;
    auto& state = state_for_view(view_id);
    const auto mapping_backend = snapshot.status_flags & (CHEEKY_GAZE_STATUS_OPENVR | CHEEKY_GAZE_STATUS_LIBOVR);
    const bool manual_policy_changed = state.manual_mapping != settings.manual_stereo_mapping ||
        state.manual_right_first != settings.manual_stereo_right_first;
    if (manual_policy_changed || state.mapping_session != snapshot.session_generation ||
        state.mapping_backend != mapping_backend) {
        state.mapping = {};
        state.temporal = {};
        state.manual_mapping = settings.manual_stereo_mapping;
        state.manual_right_first = settings.manual_stereo_right_first;
        state.mapping_session = snapshot.session_generation;
        state.mapping_backend = mapping_backend;
        reset_history = state.has_crop;
    }
    const auto current_crops = marker_match ? eye_assignment.source_crops : std::array<StereoSourceCrop, 2>{};
    const bool calibration_changed = state.calibrated_vertical_flip != (marker_match && eye_assignment.vertical_flip) ||
        state.shared_source != shared_source || state.source_crops != current_crops;
    if (calibration_changed) {
        state.calibrated_vertical_flip = marker_match && eye_assignment.vertical_flip;
        state.source_crops = current_crops;
        state.shared_source = shared_source;
        state.temporal = {};
    }
    const bool mapping_ready = (snapshot.status_flags & CHEEKY_GAZE_STATUS_MAPPING_READY) != 0U;
    if (mapping_ready != state.logged_mapping_ready) {
        state.logged_mapping_ready = mapping_ready;
        state.mapping_log_count = 0U;
    }
    // Capture actual inputs on a bounded schedule, including intermediate outputs.
    if (match_count != 1U && state.mapping_log_count < 8U &&
        (state.mapping_log_count == 0U || seconds_between(now, state.last_mapping_log_qpc) >= 2.0)) {
        ++state.mapping_log_count;
        state.last_mapping_log_qpc = now;
        trace_event("Gaze projection view=%llu valid=%u tangents=(%.6f,%.6f,%.6f,%.6f) XR0 valid=%u tangents=(%.6f,%.6f,%.6f,%.6f) XR1 valid=%u tangents=(%.6f,%.6f,%.6f,%.6f)",
            static_cast<unsigned long long>(view_id), camera.valid ? 1U : 0U,
            camera.left, camera.right, camera.up, camera.down,
            xr_projections[0].valid ? 1U : 0U, xr_projections[0].left, xr_projections[0].right, xr_projections[0].up, xr_projections[0].down,
            xr_projections[1].valid ? 1U : 0U, xr_projections[1].left, xr_projections[1].right, xr_projections[1].up, xr_projections[1].down);
        trace_event("Gaze mapping rejected DLSS view=%llu resource=0x%llX rect=(%u,%u %ux%u) stereo_assigned=%u eye=%u flags=0x%X views=%u",
            static_cast<unsigned long long>(view_id), static_cast<unsigned long long>(resource_identity),
            output_origin_x, output_origin_y, output_width, output_height,
            eye_assignment.assigned ? 1U : 0U, eye_assignment.eye_index, snapshot.status_flags, snapshot.view_count);
        for (unsigned i = 0; i < (std::min)(snapshot.view_count, CHEEKY_GAZE_MAX_VIEWS); ++i) {
            const auto& v = snapshot.views[i];
            trace_event("Gaze mapping XR eye=%u resource=0x%llX swapchain=0x%llX rect=(%d,%d %ux%u) array=%u flags=0x%X",
                i, static_cast<unsigned long long>(v.resource_identity), static_cast<unsigned long long>(v.swapchain_identity),
                v.image_rect_x, v.image_rect_y, v.image_rect_width, v.image_rect_height, v.array_index, v.flags);
        }
        // One bounded graph dump per view after VR has settled. This captures
        // intermediate resources as well as the two endpoints; a total-copy
        // counter alone cannot explain why a route was rejected.
        if (mapping_ready && state.mapping_log_count == 4U) {
            const auto copy_now = GetTickCount64();
            const auto& edges = copy_graph.recent_edges(copy_now);
            trace_event("Gaze copy graph view=%llu retained=%llu capacity=512 pending=%llu pendingCapacity=2048 submitted=%llu maxAgeMs=500 maxHops=4",
                static_cast<unsigned long long>(view_id),
                static_cast<unsigned long long>(edges.size()),
                static_cast<unsigned long long>(pending_copies.size()),
                static_cast<unsigned long long>(diagnostics.submitted_copies));
            for (const auto& edge : edges) {
                const auto& s = edge.source; const auto& d = edge.destination;
                trace_event("Gaze copy edge seq=%llu ageMs=%llu src=0x%llX sub=%u rect=(%u,%u %ux%u) dst=0x%llX sub=%u rect=(%u,%u %ux%u)",
                    static_cast<unsigned long long>(edge.sequence),
                    static_cast<unsigned long long>(copy_now - edge.time_ms),
                    static_cast<unsigned long long>(s.resource), s.subresource, s.x, s.y, s.width, s.height,
                    static_cast<unsigned long long>(d.resource), d.subresource, d.x, d.y, d.width, d.height);
            }
        }
    }
    if (state.last_snapshot_display_time != snapshot.predicted_display_time) {
        state.last_snapshot_display_time = snapshot.predicted_display_time;
        state.last_snapshot_qpc = now;
    }
    const auto sample_age_seconds = seconds_between(
        now, state.last_snapshot_qpc
    );
    diagnostics.sample_age_ms = static_cast<float>(
        sample_age_seconds * 1000.0
    );
    const bool mapping_was_stable = state.mapping.view_index <
            CHEEKY_GAZE_MAX_VIEWS &&
        state.mapping.consecutive_matches >= 2U;
    const auto mapping_result = update_gaze_mapping(
        state.mapping,
        match_count,
        matched_index,
        snapshot.swapchain_generation,
        snapshot.predicted_display_time
    );
    if (mapping_result.invalidated) {
        trace_event(
            "VR gaze mapping invalidated view=%llu",
            static_cast<unsigned long long>(view_id)
        );
    } else if (mapping_result.changed) {
        if (marker_match) state.temporal = {};
        trace_event(
            "VR gaze mapping changed view=%llu eye=%u generation=%llu",
            static_cast<unsigned long long>(view_id),
            state.mapping.view_index,
            static_cast<unsigned long long>(state.mapping.generation)
        );
    } else if (mapping_result.stable && !mapping_was_stable) {
        trace_event(
            "VR gaze mapping established view=%llu eye=%u route=%s",
            static_cast<unsigned long long>(view_id),
            state.mapping.view_index,
            marker_match ? "pixel-marker" : projection_match ? "camera-projection" : copy_match ? "submitted-copy" : packed_stereo_match ? "packed-stereo" : layout_stereo_match ? "manual-stereo-layout" : "exact-resource"
        );
    }

    for (std::uint32_t index{}; index < CHEEKY_GAZE_MAX_VIEWS; ++index) {
        update_diagnostics_view(index, snapshot);
        if (diagnostics.views[index].dlss_view_id == view_id) {
            diagnostics.views[index].resource_mapped = false;
            diagnostics.views[index].stable_matches = 0U;
            diagnostics.views[index].packed_stereo_mapping = false;
            diagnostics.views[index].copy_mapping = false;
            diagnostics.views[index].projection_mapping = false;
            diagnostics.views[index].marker_mapping = false;
            diagnostics.views[index].layout_mapping = false;
        }
    }
    if (eye_assignment.assigned && eye_assignment.eye_index < CHEEKY_GAZE_MAX_VIEWS) {
        auto& candidate = diagnostics.views[eye_assignment.eye_index];
        candidate.has_candidate = true;
        candidate.candidate_view = view_id; candidate.candidate_resource = resource_identity;
        candidate.candidate_x = output_origin_x; candidate.candidate_y = output_origin_y;
        candidate.candidate_width = output_width; candidate.candidate_height = output_height;
    }
    for (unsigned index = 0; index < CHEEKY_GAZE_MAX_VIEWS; ++index) {
        if (index != state.mapping.view_index && !shared_source) continue;
        auto& view_diagnostics = diagnostics.views[index];
        view_diagnostics.dlss_view_id = state.view_id;
        view_diagnostics.stable_matches = state.mapping.consecutive_matches;
        view_diagnostics.resource_mapped = mapping_result.stable;
        view_diagnostics.packed_stereo_mapping = packed_stereo_match;
        view_diagnostics.layout_mapping = layout_stereo_match;
        view_diagnostics.copy_mapping = copy_match;
        view_diagnostics.projection_mapping = projection_match;
        view_diagnostics.marker_mapping = marker_match;
        const auto& projected = snapshot.views[index];
        view_diagnostics.submitted_projection = (projected.flags & CHEEKY_GAZE_VIEW_SUBMITTED_PROJECTION) != 0;
        view_diagnostics.fov_tangents = {std::tan(projected.fov_left), std::tan(projected.fov_right),
            std::tan(projected.fov_up), std::tan(projected.fov_down)};
    }
    const bool mapping_stable = mapping_result.stable &&
        state.mapping.view_index < CHEEKY_GAZE_MAX_VIEWS;
    // Alignment is independent of gaze availability. The packed bridge route
    // uses the existing eye roles (and manual inversion override).
    // Forward alignment describes the stereo optics, not a live gaze sample.
    // Slow NR frames and menu focus changes must not alternate between this
    // center and the manual offsets. Keep validating the mapping and view
    // configuration; only gaze requires a fresh, focused publication.
    const bool alignment_usable = mapping_stable && snapshot.view_count == 2U &&
            ((snapshot.status_flags & CHEEKY_GAZE_STATUS_MAPPING_READY) != 0U || marker_match) &&
            (snapshot.status_flags & CHEEKY_GAZE_STATUS_UNSUPPORTED_VIEW_CONFIG) == 0U &&
            ((snapshot.status_flags & CHEEKY_GAZE_STATUS_AMBIGUOUS_RESOURCE) == 0U || marker_match);
    const bool usable = alignment_usable &&
            (snapshot.status_flags & CHEEKY_GAZE_STATUS_SESSION_FOCUSED) != 0U &&
            snapshot.predicted_display_time != 0 && snapshot.publication_qpc != 0U &&
            now >= snapshot.publication_qpc &&
            seconds_between(now, snapshot.publication_qpc) <= gaze_stale_seconds &&
            sample_age_seconds <= gaze_stale_seconds;
    const auto* alignment_view = alignment_usable ?
        (shared_source ? &shared_view : &snapshot.views[state.mapping.view_index]) : nullptr;
    if (settings.center_mode == FoveationCenterMode::fixed)
        return auto_crop(alignment_view,
            mapping_result.changed || mapping_result.invalidated || calibration_changed);
    const bool source_matches =
        ((snapshot.status_flags & CHEEKY_GAZE_STATUS_SIMULATED) != 0U) ==
        (settings.center_mode == FoveationCenterMode::simulated_gaze);
    const bool snapshot_valid = usable && source_matches &&
        (snapshot.status_flags & CHEEKY_GAZE_STATUS_GAZE_VALID) != 0U &&
        (snapshot.status_flags & CHEEKY_GAZE_STATUS_MAPPING_READY) != 0U &&
        (snapshot.status_flags & CHEEKY_GAZE_STATUS_SESSION_FOCUSED) != 0U &&
        sample_age_seconds <= gaze_stale_seconds;
    const bool use_sample = mapping_stable && snapshot_valid && (!shared_source ||
        (std::isfinite(shared_view.center_u) && std::isfinite(shared_view.center_v)));
    const bool preview_fallback = gaze_fallback_preview_enabled(settings);
    if (use_sample && !preview_fallback && settings.show_next_jump_target &&
        settings.center_mode == FoveationCenterMode::simulated_gaze &&
        (settings.simulation_pattern == 2U || settings.simulation_pattern == 3U)) {
        const auto& target = shared_source ? shared_view : snapshot.views[state.mapping.view_index];
        CropGeometry next_crop{};
        if ((target.flags & CHEEKY_GAZE_VIEW_NEXT_JUMP_VALID) != 0U &&
            calculate_foveation_geometry_at_center(foveation_parameters(fixed_settings),
                {target.next_jump_u, calibrated_vertical_flip ? 1.F - target.next_jump_v : target.next_jump_v,
                    settings.gaze_quantization_pixels},
                render_width, render_height, output_width, output_height,
                output_origin_x, output_origin_y, next_crop)) {
            state.next_jump_visible = true;
            state.next_jump_offsets = foveation_offsets_from_geometry(next_crop, render_width, render_height);
        }
    }
    const auto fallback = aligned_center(alignment_view);
    float raw_u = fallback.u;
    float raw_v = fallback.v;
    if (use_sample) {
        const auto& source = shared_source ? shared_view : snapshot.views[state.mapping.view_index];
        raw_u = source.center_u;
        raw_v = calibrated_vertical_flip ? 1.F - source.center_v : source.center_v;
    }
    const auto temporal_result = update_gaze_temporal_policy(
        state.temporal,
        {
            seconds_between(now, 0U),
            snapshot.predicted_display_time,
            raw_u,
            raw_v,
            fallback.u,
            fallback.v,
            settings.gaze_smoothing_ms,
            gaze_hold_seconds(settings),
            gaze_return_seconds,
            use_sample,
        }
    );
    diagnostics.using_gaze = temporal_result.using_gaze;
    if (preview_fallback || !temporal_result.using_gaze) {
        return auto_crop(alignment_view,
            mapping_result.changed || mapping_result.invalidated || calibration_changed);
    }

    if (resolved_center) *resolved_center = {temporal_result.center_u, temporal_result.center_v,
        settings.gaze_quantization_pixels};
    if (!calculate_foveation_geometry_at_center(
            foveation_parameters(fixed_settings),
            {
                temporal_result.center_u,
                temporal_result.center_v,
                settings.gaze_quantization_pixels
            },
            render_width, render_height, output_width, output_height,
            output_origin_x, output_origin_y, crop
        )) {
        return false;
    }

    const auto reset_result = evaluate_gaze_reset(
        {
            state.last_crop.input_base_x,
            state.last_crop.input_base_y,
            state.last_crop.input_width,
            state.last_crop.input_height,
            state.has_crop,
        },
        {
            crop.input_base_x,
            crop.input_base_y,
            crop.input_width,
            crop.input_height,
            true,
        },
        use_sample,
        mapping_result.changed || calibration_changed
    );
    reset_history |= reset_result.reason != GazeResetReason::none;
    if (reset_history) {
        diagnostics.last_reset_reason = reset_result.reason;
        trace_event(
            "VR gaze history reset view=%llu reason=%u",
            static_cast<unsigned long long>(view_id),
            static_cast<unsigned int>(reset_result.reason)
        );
    }
    if (eye_assignment.assigned && eye_assignment.eye_index < CHEEKY_GAZE_MAX_VIEWS) {
        auto& candidate = diagnostics.views[eye_assignment.eye_index];
        candidate.has_candidate = true;
        candidate.candidate_view = view_id; candidate.candidate_resource = resource_identity;
        candidate.candidate_x = output_origin_x; candidate.candidate_y = output_origin_y;
        candidate.candidate_width = output_width; candidate.candidate_height = output_height;
    }
    if (state.mapping.view_index < CHEEKY_GAZE_MAX_VIEWS) {
        auto& view_diagnostics = diagnostics.views[state.mapping.view_index];
        view_diagnostics.crop_delta_x = static_cast<std::int32_t>(
            reset_result.delta_x
        );
        view_diagnostics.crop_delta_y = static_cast<std::int32_t>(
            reset_result.delta_y
        );
    }
    state.last_crop = crop;
    state.has_crop = true;
    return true;
}

bool calculate_coordinated_center(
    const Settings& settings, DlssViewId view_id, IUnknown* output_resource,
    std::uint32_t render_width, std::uint32_t render_height,
    std::uint32_t output_width, std::uint32_t output_height,
    std::uint32_t output_origin_x, std::uint32_t output_origin_y,
    FoveationCenter& center, bool& reset_history,
    const CheekyGazeSnapshotV1* supplied_snapshot) noexcept {
    CropGeometry placement{};
    if (!calculate_coordinated_crop(settings, view_id, output_resource,
            render_width, render_height, output_width, output_height,
            output_origin_x, output_origin_y, placement, reset_history, supplied_snapshot, &center)) return false;
    return true;
}

void apply_gaze_previews(Settings& settings, const DlssViewId view_id) noexcept {
    if (gaze_fallback_preview_enabled(settings) && (settings.width < 1.F || settings.height < 1.F))
        settings.alignment_border_enabled = true;
    settings.next_jump_visible = false;
    const bool preview = settings.show_next_jump_target && settings.center_mode == FoveationCenterMode::simulated_gaze;
    if (!preview && !settings.eye_independent_coverage) return;
    std::lock_guard lock(coordinator_mutex);
    for (const auto& state : view_states) if (state.view_id == view_id) {
        if (settings.eye_independent_coverage) settings.afw_mask = state.afw_mask;
        settings.next_jump_visible = preview && state.next_jump_visible;
        settings.next_jump_offset_x = state.next_jump_offsets.x;
        settings.next_jump_offset_y = state.next_jump_offsets.y;
        settings.next_jump_width = settings.eye_independent_coverage ? state.next_jump_width : settings.width;
        settings.next_jump_height = settings.eye_independent_coverage ? state.next_jump_height : settings.height;
        break;
    }
}

GazeDiagnostics gaze_diagnostics() noexcept {
    std::lock_guard lock(coordinator_mutex);
    auto result = diagnostics;
    // Frame Gen and DLSS 5 on the headset image follow the eyes inside the
    // OpenXR layer, in games without DLSS too. Nothing above is filled in then.
    const auto placed = last_placement_tick.load(std::memory_order_relaxed);
    CheekyGazeSnapshotV1 snapshot{};
    if ((!placed || GetTickCount64() - placed > 1000U) && load_snapshot(snapshot) && snapshot.session_generation) {
        const auto settings = current_settings();
        const auto submitted_copies = result.submitted_copies;
        result = {};
        result.live = result.layer_present = result.abi_compatible = true;
        result.submitted_copies = submitted_copies;
        result.status_flags = snapshot.status_flags;
        static_cast<void>(strncpy_s(result.runtime_name, snapshot.runtime_name, _TRUNCATE));
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        const auto now = qpc_now();
        if (snapshot.publication_qpc && now > snapshot.publication_qpc)
            result.sample_age_ms = static_cast<float>(1000. * static_cast<double>(now - snapshot.publication_qpc) / static_cast<double>(frequency.QuadPart));
        result.using_gaze = settings.center_mode != FoveationCenterMode::fixed && !gaze_fallback_preview_enabled(settings) &&
            (snapshot.status_flags & CHEEKY_GAZE_STATUS_GAZE_VALID) != 0U;
        for (std::size_t eye = 0; eye < result.views.size(); ++eye) {
            const auto& source = snapshot.views[eye];
            auto& view = result.views[eye];
            view.center_u = source.center_u; view.center_v = source.center_v;
            if (!settings.auto_stereo_alignment || !(source.flags & CHEEKY_GAZE_VIEW_FORWARD_VALID)) continue;
            view.aligned_u = source.forward_u; view.aligned_v = source.forward_v;
            view.alignment_source = result.alignment_source = 2U;
        }
    }
    // Read independently of DLSS evaluation, so support captures also diagnose
    // sessions where the SR interception path has not run yet.
    HMODULE module{};
    if (GetModuleHandleExW(0, L"CheekyOpenXRLayer.dll", &module)) {
        const auto get = reinterpret_cast<CheekyOpenXRGetGazeInputDiagnosticsFn>(
            GetProcAddress(module, "CheekyOpenXR_GetGazeInputDiagnostics"));
        if (get) {
            CheekyGazeInputDiagnosticsV1 input{};
            if (get(CHEEKY_GAZE_INPUT_DIAGNOSTICS_VERSION, &input, sizeof(input)) &&
                input.version == CHEEKY_GAZE_INPUT_DIAGNOSTICS_VERSION &&
                input.structure_size == sizeof(input)) result.input = input;
        }
        FreeLibrary(module);
    }
    return result;
}

std::string gaze_input_diagnostics_json(const CheekyGazeInputDiagnosticsV1& input) {
    if (input.version != CHEEKY_GAZE_INPUT_DIAGNOSTICS_VERSION) return "null";
    std::ostringstream out;
    out << "{\"session_generation\":" << input.session_generation;
#define INPUT_FIELD(name) out << ",\"" #name "\":" << input.name
    INPUT_FIELD(realvr_detected); INPUT_FIELD(host_action_sets_created);
    INPUT_FIELD(binding_submitted); INPUT_FIELD(action_attached);
    INPUT_FIELD(host_attach_calls); INPUT_FIELD(host_sync_calls);
    INPUT_FIELD(fallback_attach_calls); INPUT_FIELD(fallback_sync_calls);
#undef INPUT_FIELD
#define INPUT_RESULT(name) out << ",\"" #name "\":" << \
    (input.name == CHEEKY_GAZE_RESULT_NOT_CALLED ? "null" : std::to_string(input.name))
    INPUT_RESULT(binding_result); INPUT_RESULT(attach_result); INPUT_RESULT(sync_result);
    INPUT_RESULT(pose_result); INPUT_RESULT(space_result); INPUT_RESULT(locate_result);
#undef INPUT_RESULT
    return out.str() + "}";
}

void forget_gaze_view(const DlssViewId view_id) noexcept {
    std::lock_guard lock(coordinator_mutex);
    view_states.erase(
        std::remove_if(
            view_states.begin(), view_states.end(), [&](const auto& state) {
                return state.view_id == view_id || state.view_id == afw_nr_gaze_view(view_id);
            }
        ),
        view_states.end()
    );
    for (auto& view : diagnostics.views) {
        if (view.dlss_view_id == view_id) view = {};
    }
}

std::string eye_identity_shadow_summary() {
    std::string summary;
    const auto now = GetTickCount64();
    const bool acting = eye_identity_vote_allowed();
    {
        std::lock_guard lock(eye_identity_mutex);
        summary = eye_identity_ledger.summary();
        const auto scores = eye_identity_ledger.vote().scores(now);
        char line[480]{};
        std::snprintf(line, sizeof(line),
            "vote mode=%s decision=%s image=%.1f scene=%.1f camera=%.1f layout=%.1f order=%.1f total=%.1f "
            "swaps=%llu confirms=%llu would_swap=%llu settle_skipped=%llu inconsistent=%d image_swap_share=%.2f "
            "scene_swap_share=%.2f camera_swap_share=%.2f layout_swap_share=%.2f order_swap_share=%.2f provisional=%llu",
            acting ? "checks" : "markers", vote_last_decision == 1 ? "swap" : vote_last_decision == 0 ? "keep" : "none",
            scores.group[0], scores.group[1], scores.group[2], scores.group[3], scores.group[4], scores.total,
            static_cast<unsigned long long>(vote_swaps), static_cast<unsigned long long>(vote_confirms),
            static_cast<unsigned long long>(vote_would_swap),
            static_cast<unsigned long long>(eye_identity_ledger.settle_skipped()), scores.inconsistent ? 1 : 0,
            scores.swap_share[0], scores.swap_share[1], scores.swap_share[2], scores.swap_share[3], scores.swap_share[4],
            static_cast<unsigned long long>(vote_provisional));
        summary += "\n";
        summary += line;
    }
    summary += "\n" + eye_identity_burst.summary(now);
    const auto cost = eye_identity_gpu_cost_summary();
    return cost.empty() ? summary : summary + "\n" + cost;
}

void eye_identity_note_release(const std::uint32_t eye_mask, const std::uint64_t qpc) noexcept {
    if (eye_mask == 0U || eye_mask > 3U) return;
    const auto now_us = qpc ? eye_identity_us(qpc) : eye_identity_now_us();
    const auto now_ms = GetTickCount64();
    {
        std::lock_guard lock(eye_identity_mutex);
        eye_identity_ledger.set_now(now_ms);
        if (eye_identity_ledger.note_release(eye_mask, now_us))
            log_eye_identity_disagreement_locked("release", 0U, -1, false);
    }
    apply_eye_identity_vote(now_ms);
}

bool eye_identity_note_verdict(const EyeIdentitySignal signal, const std::uint64_t view, const std::uint64_t key,
    const int eye, const int assigned, const bool calibrated) noexcept {
    const auto now_ms = GetTickCount64();
    bool disagreement{};
    {
        std::lock_guard lock(eye_identity_mutex);
        eye_identity_ledger.set_now(now_ms);
        disagreement = eye_identity_ledger.record_view(signal, view, key, eye, assigned, calibrated);
        if (disagreement)
            log_eye_identity_disagreement_locked(eye_identity_signal_name(signal), view, assigned, calibrated);
        eye_identity_ledger.take_burst_request(); // GPU cycles report to the burst themselves
    }
    apply_eye_identity_vote(now_ms);
    return disagreement;
}

bool eye_identity_vote_inconsistent(const std::uint64_t now_ms) noexcept {
    std::lock_guard lock(eye_identity_mutex);
    return eye_identity_ledger.vote().scores(now_ms).inconsistent;
}

bool eye_identity_disagreed_since(const EyeIdentitySignal signal, const std::uint64_t since_ms) noexcept {
    std::lock_guard lock(eye_identity_mutex);
    return eye_identity_ledger.disagreed_since(signal, since_ms);
}

bool eye_identity_note_pair(const EyeIdentitySignal signal, const int left, const int assigned_first,
    const int assigned_second, const bool calibrated) noexcept {
    const auto now_ms = GetTickCount64();
    bool disagreement{};
    {
        std::lock_guard lock(eye_identity_mutex);
        eye_identity_ledger.set_now(now_ms);
        disagreement = eye_identity_ledger.record_pair(signal, left, assigned_first, assigned_second, calibrated);
        if (disagreement)
            log_eye_identity_disagreement_locked(eye_identity_signal_name(signal), 0U, assigned_first, calibrated);
        eye_identity_ledger.take_burst_request();
    }
    apply_eye_identity_vote(now_ms);
    return disagreement;
}

void eye_identity_note_shared_camera() noexcept {
    std::lock_guard lock(eye_identity_mutex);
    eye_identity_ledger.set_now(GetTickCount64());
    eye_identity_ledger.note_shared_camera();
    eye_identity_ledger.record(EyeIdentitySignal::depth_disparity, EyeIdentityVerdict::abstain, false);
}

void eye_identity_observe_passthrough(const DlssViewId view_id, const EyeIdentitySubrects& subrects,
    const GazeProjection& ngx_projection) noexcept {
    if (view_id == 0U) return;
    // Assigns this view an evaluation-order role, as Cheeky's SR does per
    // evaluation; quad views and manual eyes keep their own rules inside.
    const auto settings = current_settings();
    if (settings_for_view(settings, view_id).quad_view_mode) return;
    const ScopedEyeIdentityInputs scope(view_id, subrects, ngx_projection);
    observe_eye_identity(view_id, stereo_eye_assignment(view_id));
}

bool eye_identity_forward_window(const DlssViewId view_id, const GazeProjection& ngx_projection,
    const std::uint32_t width, const std::uint32_t height, std::uint32_t& x, std::uint32_t& y, std::uint32_t& w,
    std::uint32_t& h) noexcept {
    if (width < 128U || height < 128U) return false;
    auto projection = ngx_projection;
    if (!projection.valid) {
        const int eye = eye_identity_assigned_eye(stereo_eye_assignment(view_id));
        std::lock_guard lock(eye_identity_mutex);
        if (eye >= 0 && eye_identity_ledger.xr_fresh(GetTickCount64()))
            projection = eye_identity_ledger.xr_projections()[static_cast<unsigned>(eye)];
    }
    float u{}, v{};
    if (!projection_forward_center(projection, u, v)) return false;
    w = width / 2U;
    h = height / 2U;
    const auto place = [](float center, std::uint32_t size, std::uint32_t window) {
        const float start = std::clamp(center, 0.F, 1.F) * static_cast<float>(size) - static_cast<float>(window) / 2.F;
        return static_cast<std::uint32_t>(std::clamp(start, 0.F, static_cast<float>(size - window)));
    };
    x = place(u, width, w);
    y = place(v, height, h);
    return true;
}

int eye_identity_assigned_eye_for(const DlssViewId view_id, bool* calibrated) noexcept {
    const auto assignment = stereo_eye_assignment(view_id);
    if (calibrated) *calibrated = assignment.calibrated;
    return eye_identity_assigned_eye(assignment);
}

void reset_gaze_foveation() noexcept {
    {
        std::lock_guard lock(eye_identity_mutex);
        eye_identity_ledger.reset();
        eye_identity_disagreements = 0;
        eye_identity_role_revision = 0;
        vote_swaps = vote_confirms = vote_would_swap = vote_last_swap_ms = 0;
        vote_reported_key = ~0ULL;
        vote_last_decision = -1;
    }
    eye_identity_burst.reset();
    std::lock_guard lock(coordinator_mutex);
    view_states.clear();
    copy_graph.clear();
    pending_copies.clear();
    diagnostics = {};
    snapshot_function = nullptr;
    if (snapshot_module != nullptr) {
        static_cast<void>(FreeLibrary(snapshot_module));
        snapshot_module = nullptr;
    }
}

void record_gaze_copy(std::uint64_t command_list, GazeCopyEdge edge) noexcept {
    std::lock_guard lock(coordinator_mutex);
    pending_copies.push_back({command_list, edge});
    if (pending_copies.size() > 2048U) pending_copies.pop_front();
}
void submit_gaze_copies(std::uint64_t command_list) noexcept {
    std::lock_guard lock(coordinator_mutex);
    const auto now = GetTickCount64();
    // Closed lists can be submitted again without being recorded again.
    // Retain their edges until reset/destruction, subject to the bounded cache.
    for (const auto& pending : pending_copies) {
        if (pending.command_list == command_list) {
            copy_graph.record(pending.edge, now);
            ++diagnostics.submitted_copies;
        }
    }
}
void reset_gaze_copies(std::uint64_t command_list) noexcept {
    std::lock_guard lock(coordinator_mutex);
    std::erase_if(pending_copies, [=](const auto& p) { return p.command_list == command_list; });
}
void forget_gaze_resource(std::uint64_t resource) noexcept {
    std::lock_guard lock(coordinator_mutex);
    copy_graph.forget(resource);
    std::erase_if(pending_copies, [=](const auto& p) {
        return p.edge.source.resource == resource || p.edge.destination.resource == resource;
    });
}

}  // namespace cheeky::foveated_dlss

// Optional export for the OpenXR layer: the host released an eye image. The
// layer passes the eyes that the released swapchain carried in the last
// submitted frame. Shadow eye identity only.
extern "C" __declspec(dllexport) void __cdecl CheekyEyeIdentity_ObserveReleaseV1(
    std::uint64_t, std::uint32_t eye_mask, std::uint64_t qpc) noexcept {
    cheeky::foveated_dlss::eye_identity_note_release(eye_mask, qpc);
}

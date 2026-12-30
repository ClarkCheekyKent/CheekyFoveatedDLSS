#include "cheeky_gaze_abi.h"
#include "d3d12_ngx_dispatch.hpp"
#include "afw_compatibility.hpp"
#include "afw_gaze.hpp"
#include "afw_eye_identity.hpp"
#include "crop_motion.hpp"
#include "afw_warp_abi.hpp"
#include "afw_warp_runtime.hpp"
#include "ngx_runtime_discovery.hpp"
#include "rr_contract.hpp"
#include "d3d12_output_contract.hpp"
#include "diagnostics.hpp"
#include "dlss_nr_contract.hpp"
#include "foveation.hpp"
#include "fg_sr_region.hpp"
#include "gaze_foveation.hpp"
#include "gaze_math.hpp"
#include "gaze_policy.hpp"
#include "streamline_viewport.hpp"
#include "streamline_create_extent.hpp"
#include "openvr_gaze.hpp"
#include "openvr_gaze_math.hpp"
#include "libovr_gaze.hpp"
#include "libovr_gaze_math.hpp"
#include "transport_geometry.hpp"
#include "native_gaze_selection.hpp"
#include "eye_calibration.hpp"
#include "eye_identity_ledger.hpp"
#include "openvr_menu.hpp"
#include "graphics_observer.hpp"
#include "ngx_evaluation_extent.hpp"
#include "motion_region.hpp"
#include "mock_ngx_parameters.hpp"

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <vector>
#include <filesystem>

namespace cheeky::foveated_dlss {
// The core GPU harness explicitly drives post-submit/reset notifications.
NativeObserverStatus native_observer_status() noexcept { return {true}; }
bool ensure_native_observer(ID3D12GraphicsCommandList*) noexcept { return true; }
std::uint64_t observe_native_resource(ID3D12Resource* resource) noexcept { return reinterpret_cast<std::uint64_t>(resource); }
bool initialize_native_observer(ID3D12Device*, ID3D12CommandQueue*) noexcept { return true; }

void trace_event(const char*, ...) noexcept {}
// Runtime discovery is excluded from deterministic coordinator tests. Live
// OpenVR acquisition is tested separately, with snapshots exercising shared policy here.
const CheekyGazeSnapshotV1* test_openvr_snapshot{};
bool read_openvr_gaze(const Settings&, IUnknown*, CheekyGazeSnapshotV1& output, std::uint64_t) noexcept {
    if (!test_openvr_snapshot) return false;
    output=*test_openvr_snapshot;
    return true;
}
const CheekyGazeSnapshotV1* test_libovr_snapshot{};
bool read_libovr_gaze(const Settings&, IUnknown*, CheekyGazeSnapshotV1& output, std::uint64_t) noexcept {
    if (!test_libovr_snapshot) return false;
    output=*test_libovr_snapshot;
    return true;
}

}  // namespace cheeky::foveated_dlss

namespace {

int failures{};

struct D3D12DispatchHarness {
    int original_calls{};
    int processor_calls{};
    bool nest_core_evaluation{};
    bool active_during_processor{};
    cheeky::foveated_dlss::D3D12NgxRoute observed_route{
        cheeky::foveated_dlss::D3D12NgxRoute::unknown
    };
};

D3D12DispatchHarness* dispatch_harness{};

cheeky::foveated_dlss::NgxResult fake_d3d12_original(
    ID3D12GraphicsCommandList*,
    const cheeky::foveated_dlss::NgxHandle*,
    const cheeky::foveated_dlss::NgxParameters*,
    cheeky::foveated_dlss::NgxProgressCallback
) {
    ++dispatch_harness->original_calls;
    return 0x100U;
}

cheeky::foveated_dlss::NgxResult fake_d3d12_processor(
    const cheeky::foveated_dlss::D3D12NgxEvaluationCall& call,
    cheeky::foveated_dlss::D3D12NgxEvaluateFn original,
    void* const context
) {
    using namespace cheeky::foveated_dlss;
    auto& harness = *static_cast<D3D12DispatchHarness*>(context);
    ++harness.processor_calls;
    harness.active_during_processor = d3d12_ngx_interception_active();
    harness.observed_route = call.route;
    if (harness.nest_core_evaluation) {
        AfwPrivateWorkScope private_work;
        const D3D12NgxEvaluationCall nested{
            D3D12NgxRoute::core_runtime,
            call.command_list,
            call.handle,
            call.parameters,
            call.callback,
        };
        return dispatch_d3d12_ngx_evaluation(
            nested, original, &fake_d3d12_processor, context
        );
    }
    return 0x200U;
}

void expect(const bool condition, const char* const message) {
    if (condition) return;
    ++failures;
    std::cerr << "FAIL: " << message << '\n';
}

void expect_near(
    const float actual,
    const float expected,
    const float tolerance,
    const char* const message
) {
    expect(std::fabs(actual - expected) <= tolerance, message);
}

void test_sr_crop_dimensions_during_gaze() {
    using namespace cheeky::foveated_dlss;
    // Include the reported 99% crop, fractional scaling, unity scaling,
    // packed-output origins, and full-size crops at both image boundaries.
    for (const auto output_width : {3072U, 1782U, 1001U}) {
        for (const float size : {0.99F, 0.68F, 1.0F}) {
            for (const unsigned quantum : {1U, 8U}) {
                FoveationParameters parameters{};
                parameters.width = parameters.height = size;
                FoveationGeometry first{};
                expect(calculate_foveation_geometry_at_center(parameters,
                    {0.0F, 0.0F, quantum}, 1782, 1894, output_width, 3264,
                    3072, 17, first), "SR initial crop is valid");
                for (unsigned step = 0; step <= 4096; ++step) {
                    const float center = step / 4096.0F;
                    FoveationGeometry crop{};
                    expect(calculate_foveation_geometry_at_center(parameters,
                        {center, center, quantum}, 1782, 1894, output_width, 3264,
                        3072, 17, crop), "SR gaze sweep crop is valid");
                    expect(crop.input_width == first.input_width &&
                        crop.input_height == first.input_height &&
                        crop.output_width == first.output_width &&
                        crop.output_height == first.output_height,
                        "SR dimensions stay constant throughout gaze sweep");
                    expect(crop.output_base_x >= 3072 && crop.output_base_y >= 17 &&
                        crop.output_base_x + crop.output_width <= 3072 + output_width &&
                        crop.output_base_y + crop.output_height <= 17 + 3264,
                        "SR moving crop stays inside its output viewport");
                    const auto enlarged = supersampled_crop(crop, 1.5F);
                    const auto first_enlarged = supersampled_crop(first, 1.5F);
                    expect(enlarged.output_width == first_enlarged.output_width &&
                        enlarged.output_height == first_enlarged.output_height,
                        "supersampled SR dimensions stay constant during movement");
                    if (step == 4096 && quantum == 1U) {
                        expect(crop.output_base_x + crop.output_width == 3072 + output_width &&
                            crop.output_base_y + crop.output_height == 17 + 3264,
                            "SR crop reaches right and bottom edges without shrinking");
                    }
                }
                FoveationGeometry fixed{};
                expect(calculate_foveation_geometry(parameters, 1782, 1894,
                    output_width, 3264, 3072, 17, fixed) &&
                    fixed.output_width == first.output_width && fixed.output_height == first.output_height,
                    "fixed and gaze modes use the same SR dimensions");
                if (size == 0.99F && output_width == 3072U) {
                    expect(first.output_width == 3041 && first.output_height == 3232,
                        "reported SR crop retains its expected output size");
                }
            }
        }
    }
}

void test_openvr_menu_focus() {
    struct Overlay {
        bool dashboard{}, visible{true}, found{true};
        std::uint32_t pid{123}, flags{vr::VROverlayFlags_MakeOverlaysInteractiveIfVisible};
        vr::VROverlayInputMethod input{vr::VROverlayInputMethod_Mouse};
        bool IsDashboardVisible() { return dashboard; }
        vr::EVROverlayError FindOverlay(const char* key, vr::VROverlayHandle_t* handle) {
            if (!found || std::strcmp(key, "cheeky.foveated_dlss.menu.123") != 0) return vr::VROverlayError_UnknownOverlay;
            *handle = 1; return vr::VROverlayError_None;
        }
        std::uint32_t GetOverlayRenderingPid(vr::VROverlayHandle_t) { return pid; }
        bool IsOverlayVisible(vr::VROverlayHandle_t) { return visible; }
        vr::EVROverlayError GetOverlayFlags(vr::VROverlayHandle_t, std::uint32_t* out) { *out = flags; return vr::VROverlayError_None; }
        vr::EVROverlayError GetOverlayInputMethod(vr::VROverlayHandle_t, vr::VROverlayInputMethod* out) { *out = input; return vr::VROverlayError_None; }
    } overlay;
    auto allowed = [&] { return cheeky::openvr_menu_allows_gaze(overlay, 123); };
    expect(allowed(), "Our interactive menu allows gaze during controller capture");
    overlay.dashboard = true;
    expect(!allowed(), "Dashboard blocks the own-menu gaze exception");
    overlay.dashboard = false; overlay.visible = false;
    expect(!allowed(), "Hidden menu cannot grant gaze focus");
    overlay.visible = true; overlay.pid = 456;
    expect(!allowed(), "Foreign overlay cannot grant gaze focus");
    overlay.pid = 123; overlay.found = false;
    expect(!allowed(), "Missing menu cannot grant gaze focus");
    overlay.found = true; overlay.input = vr::VROverlayInputMethod_None;
    expect(!allowed(), "Noninteractive menu cannot grant gaze focus");
    overlay.input = vr::VROverlayInputMethod_Mouse; overlay.flags = 0;
    expect(!allowed(), "Menu without laser capture cannot grant gaze focus");
}

void test_simulated_gaze() {
    using namespace cheeky::gaze_math;
    const Fov fov{-0.8F, 0.8F, 0.8F, -0.8F};
    const Pose head{{0.0F, 0.70710678F, 0.0F, 0.70710678F}, {}};
    float u{}, v{}, turned_u{}, turned_v{};
    for (int step = 0; step <= 32; ++step) {
        const double t = step * 0.25;
        expect(project_gaze_to_view(simulated_gaze_pose({}, t), {}, fov, u, v),
            "mock projects throughout its loop");
        expect(project_gaze_to_view(simulated_gaze_pose(head, t), head, fov, turned_u, turned_v),
            "mock projects with head rotation");
        expect_near(u, turned_u, 0.0001F, "mock horizontal motion follows head");
        expect_near(v, turned_v, 0.0001F, "mock vertical motion follows head");
        expect(u > 0.0F && u < 1.0F && v > 0.0F && v < 1.0F, "mock stays in view");
    }
    expect_near(u, 0.5F, 0.0001F, "mock loop returns to horizontal center");
    expect_near(v, 0.5F, 0.0001F, "mock loop returns to vertical center");
    expect(project_gaze_to_view(simulated_gaze_pose({}, 1.0), {}, fov, u, v), "mock motion projects");
    expect(std::fabs(u - 0.5F) > 0.05F && std::fabs(v - 0.5F) > 0.05F,
        "mock moves on both axes");
}

void test_simulation_patterns() {
    using namespace cheeky::gaze_math;
    for (unsigned pattern : {2U, 3U}) {
        const double interval = pattern == 2U ? 2.0 : 8.0;
        expect(next_simulated_jump_time(0.0, pattern) == interval, "preview selects first upcoming jump");
        expect(next_simulated_jump_time(interval - 0.001, pattern) == interval, "preview stays at upcoming target until jump");
        expect(next_simulated_jump_time(interval, pattern) == interval * 2.0, "preview advances when jump occurs");
        const auto preview = simulated_gaze_pose({}, next_simulated_jump_time(interval * 4.0, pattern), pattern).orientation;
        expect_near(preview.w, 1.0F, 0.00001F, "preview wraps to center after last corner");
        const auto start = simulated_gaze_pose({}, 0.0, pattern).orientation;
        const auto held = simulated_gaze_pose({}, interval - 0.001, pattern).orientation;
        const auto jumped = simulated_gaze_pose({}, interval, pattern).orientation;
        expect_near(start.y, held.y, 0.00001F, "jump target stays still for requested interval");
        expect(std::fabs(jumped.y - held.y) > 0.1F, "jump happens at interval boundary");
        const auto repeat = simulated_gaze_pose({}, interval * 5.0, pattern).orientation;
        expect_near(start.y, repeat.y, 0.00001F, "five targets repeat");
    }
    const auto sweep = simulated_gaze_pose({}, 5.0, 1U).orientation;
    expect(std::fabs(sweep.y) > 0.1F, "slow sweep reaches side after five seconds");
    expect_near(sweep.x, 0.0F, 0.00001F, "slow sweep stays horizontal");
    const auto center = simulated_gaze_pose({}, 7.0, 5U).orientation;
    expect_near(center.w, 1.0F, 0.00001F, "center pattern holds forward gaze");
    expect(simulated_gaze_valid(3.999, 4U), "tracking stays valid before dropout");
    expect(!simulated_gaze_valid(4.0, 4U), "tracking drops at four seconds");
    expect(!simulated_gaze_valid(4.999, 4U), "dropout lasts one second");
    expect(simulated_gaze_valid(5.0, 4U), "tracking recovers at five seconds");
    expect(simulated_gaze_valid(4.5, 0U), "ordinary figure eight does not drop tracking");
}

void test_eye_identity_ledger() {
    using namespace cheeky::foveated_dlss;
    const float right_axis[3]{1.F, 0.F, 0.F};
    const float left_pos[3]{-3.15F, 170.F, 20.F}, right_pos[3]{3.15F, 170.F, 20.F};
    const auto left_pose = gaze_camera_pose(left_pos, right_axis);
    const auto right_pose = gaze_camera_pose(right_pos, right_axis);
    expect(left_view_from_camera_positions(left_pose, right_pose) == 0, "camera to the left is the left eye");
    expect(left_view_from_camera_positions(right_pose, left_pose) == 1, "second camera to the left is the left eye");
    expect(left_view_from_camera_positions(left_pose, left_pose) < 0, "shared camera abstains");
    const float forward_pos[3]{-3.15F, 170.F, 30.F};
    expect(left_view_from_camera_positions(left_pose, gaze_camera_pose(forward_pos, right_axis)) < 0,
        "non-lateral camera offset abstains");
    const float zero[3]{};
    expect(!gaze_camera_pose(left_pos, zero).valid, "missing right vector is not a pose");

    // Typical headset: each eye's frustum extends further to its outer side.
    const std::array<GazeProjection, 2> xr{GazeProjection{-1.2F, 0.9F, 1.F, -1.F, true},
        GazeProjection{-0.9F, 1.2F, 1.F, -1.F, true}};
    expect(eye_from_projection_center(xr[0], xr) == 0, "left frustum matches the left XR eye");
    expect(eye_from_projection_center(xr[1], xr) == 1, "right frustum matches the right XR eye");
    expect(eye_from_projection_center(GazeProjection{-1.F, 1.F, 1.F, -1.F, true}, xr) < 0,
        "symmetric game frustum abstains");
    const std::array<GazeProjection, 2> symmetric{GazeProjection{-1.F, 1.F, 1.F, -1.F, true},
        GazeProjection{-1.F, 1.F, 1.F, -1.F, true}};
    expect(eye_from_projection_center(xr[0], symmetric) < 0, "symmetric headset abstains");

    EyeIdentityLedger ledger;
    ledger.set_xr_projections(xr, 1000);
    // Correct assignment: view 10 left, view 11 right, same frame.
    expect(!ledger.observe({10, 0x100, 1000, xr[0], left_pose, 0, true}), "left observation agrees");
    expect(!ledger.observe({11, 0x100, 1001, xr[1], right_pose, 1, true}), "right observation agrees");
    expect(ledger.counts(EyeIdentitySignal::camera_position).agree == 1, "camera pair agreement counted");
    expect(ledger.counts(EyeIdentitySignal::camera_position).calibrated_agree == 1, "calibrated agreement counted");
    expect(ledger.counts(EyeIdentitySignal::projection).agree == 2, "projection agreement counted per view");
    // A repeat pass over the same evaluation is ignored.
    expect(!ledger.observe({11, 0x100, 1002, xr[1], right_pose, 1, true}), "repeat pass is ignored");
    expect(ledger.counts(EyeIdentitySignal::projection).agree == 2, "repeat pass is not counted");
    // Swapped assignment on the next frame is reported as a disagreement.
    ledger.observe({10, 0x200, 1011, xr[0], left_pose, 1, false});
    expect(ledger.observe({11, 0x200, 1012, xr[1], right_pose, 0, false}), "swapped eyes disagree");
    expect(ledger.counts(EyeIdentitySignal::camera_position).disagree == 1, "camera disagreement counted");
    expect(ledger.counts(EyeIdentitySignal::camera_position).calibrated_disagree == 0,
        "uncalibrated disagreement is kept apart");
    // Different frames never pair; stale XR FOVs stop the projection signal.
    ledger.observe({10, 0x300, 3000, xr[0], left_pose, 0, false});
    ledger.observe({11, 0x301, 3001, xr[1], right_pose, 1, false});
    expect(ledger.counts(EyeIdentitySignal::camera_position).agree == 1, "cameras from different frames do not pair");
    expect(ledger.counts(EyeIdentitySignal::projection).agree == 2, "stale XR FOVs are not used");
    expect(ledger.summary().find("camera_position agree=1 disagree=1") != std::string::npos, "summary lists counts");
    for (unsigned i = 0; i < eye_identity_signal_count; ++i)
        expect(ledger.summary().find(eye_identity_signal_name(static_cast<EyeIdentitySignal>(i))) != std::string::npos,
            "summary lists every signal");
}

void test_eye_identity_vote_gate() {
    using namespace cheeky::foveated_dlss;
    using Signal = EyeIdentitySignal;
    const auto add = [](EyeIdentityVote& vote, Signal signal, unsigned swaps, unsigned keeps, std::uint64_t start) {
        for (unsigned i = 0; i < swaps + keeps; ++i)
            vote.add(signal, i < swaps ? EyeIdentityVerdict::disagree : EyeIdentityVerdict::agree, start + i);
    };
    const auto image = static_cast<unsigned>(EyeIdentityGroup::image);
    EyeIdentityVote consistent;
    add(consistent, Signal::thumbnail_match, 16, 0, 1000);
    add(consistent, Signal::atlas_subrect, 16, 0, 1000);
    expect(consistent.decision(1100) == 1 && !consistent.scores(1100).inconsistent, "Two consistent groups swap the eyes");
    expect(consistent.scores(1100).swap_share[image] == 1.F, "The swap share is reported per group");

    EyeIdentityVote split;
    add(split, Signal::thumbnail_match, 13, 3, 1000); // 81%: leans to swap, but not consistently
    add(split, Signal::atlas_subrect, 16, 0, 1000);
    const auto scores = split.scores(1100);
    expect(scores.group[image] >= EyeIdentityVote::group_clear, "The split group still leans towards a swap");
    expect(scores.swap_groups == 1U && scores.inconsistent && split.decision(1100) == -1,
        "A group under 85% cannot push a swap");

    EyeIdentityVote even; // AC Rally before the fix: atlas and image about half and half
    add(even, Signal::thumbnail_match, 7, 9, 1000);
    add(even, Signal::atlas_subrect, 9, 7, 1000);
    expect(even.decision(1100) == -1 && even.scores(1100).inconsistent, "Even checks decide nothing and count as split");

    EyeIdentityVote keep;
    add(keep, Signal::thumbnail_match, 0, 16, 1000);
    add(keep, Signal::atlas_subrect, 0, 16, 1000);
    expect(keep.decision(1100) == 0 && !keep.scores(1100).inconsistent, "Consistent checks keep the eyes");

    EyeIdentityVote few;
    add(few, Signal::thumbnail_match, 2, 1, 1000);
    expect(!few.scores(1100).inconsistent, "Fewer than four verdicts are not a split");

    // Hogwarts: each eye has its own texture, so only image match answers at first.
    EyeIdentityVote alone;
    add(alone, Signal::thumbnail_match, 0, EyeIdentityVote::keep_alone - 1U, 1000);
    expect(alone.decision(1100) == -1, "One group needs four unanimous verdicts to keep the eyes");
    add(alone, Signal::thumbnail_match, 0, 1, 1010);
    expect(alone.decision(1100) == 0, "Four unanimous image verdicts keep the eyes");
    add(alone, Signal::depth_disparity, 2, 0, 1020);
    expect(alone.decision(1100) != 0, "A group against it stops a one-group keep");
    EyeIdentityVote depth_alone;
    add(depth_alone, Signal::depth_disparity, 0, 4, 1000);
    expect(depth_alone.decision(1100) == 0, "Any reliable group may keep alone");
    add(depth_alone, Signal::depth_disparity, 1, 0, 1004);
    expect(depth_alone.decision(1100) == -1, "Not when it is split");
    EyeIdentityVote swap_alone;
    add(swap_alone, Signal::thumbnail_match, EyeIdentityVote::swap_alone - 1U, 0, 1000);
    expect(swap_alone.decision(1100) == -1, "Image match alone needs six verdicts to swap");
    add(swap_alone, Signal::thumbnail_match, 1, 0, 1010);
    expect(swap_alone.decision(1100) == 1, "Six unanimous image verdicts swap the eyes");
    add(swap_alone, Signal::depth_disparity, 0, 2, 1020);
    expect(swap_alone.decision(1100) != 1, "Not when another group keeps them");
    EyeIdentityVote atlas_alone;
    add(atlas_alone, Signal::atlas_subrect, 16, 0, 1000);
    expect(atlas_alone.decision(1100) == -1, "Other groups still need a second one to swap");

    EyeIdentityVote image_veto;
    add(image_veto, Signal::thumbnail_match, 0, 16, 1000);
    add(image_veto, Signal::atlas_subrect, 16, 0, 1000);
    add(image_veto, Signal::camera_position, 16, 0, 1000);
    expect(image_veto.decision(1100) != 1, "The image group vetoes a swap it contradicts");

    consistent.restart(1100);
    expect(consistent.decision(1100) == -1, "A restart drops verdicts given against the old mapping");
    add(consistent, Signal::thumbnail_match, 16, 0, 1200);
    add(consistent, Signal::atlas_subrect, 16, 0, 1200);
    expect(consistent.decision(1300) == 1 && consistent.decision(1216 + EyeIdentityVote::window_ms + 1) == -1,
        "Verdicts older than the window stop counting");
    expect(consistent.weight(Signal::motion_vector_vote) == 0.F, "Motion vectors do not vote");
}

void test_eye_identity_burst() {
    using namespace cheeky::foveated_dlss;
    EyeIdentityBurst burst;
    burst.trigger(EyeIdentityBurstReason::disagreement, 1000);
    expect(burst.active(1000), "A disagreement starts a burst");
    burst.inconsistent(1100);
    expect(!burst.active(1100) && burst.summary(1100).find("inconsistent=1") != std::string::npos,
        "Split checks end the burst");
    burst.trigger(EyeIdentityBurstReason::disagreement, 1200);
    expect(!burst.active(1200), "More disagreements do not restart it at once");
    burst.trigger(EyeIdentityBurstReason::size_changed, 1300);
    expect(burst.active(1300), "A new size or place starts one");
    for (unsigned i = 0; i < EyeIdentityBurst::clean_cycles - 1U; ++i) burst.cycle_finished(true, false, 1310 + i);
    burst.cycle_finished(true, true, 1320);
    for (unsigned i = 0; i < EyeIdentityBurst::clean_cycles - 1U; ++i) burst.cycle_finished(true, false, 1330 + i);
    expect(burst.active(1340), "A disagreement restarts the clean count");
    burst.cycle_finished(false, false, 1341);
    expect(burst.active(1341), "A cycle without a verdict is not clean");
    burst.cycle_finished(true, false, 1342);
    expect(!burst.active(1342) && burst.summary(1342).find("settled=1") != std::string::npos,
        "Five clean cycles settle the burst");
    burst.trigger(EyeIdentityBurstReason::remapped, 2000);
    expect(!burst.active(2000 + EyeIdentityBurst::limit_ms + 1) &&
        burst.summary(2000 + EyeIdentityBurst::limit_ms + 1).find("timeouts=1") != std::string::npos,
        "A burst runs out after its limit");
    burst.swapped(5000);
    expect(burst.active(5000) && burst.summary(5000).find("swap_ms_last=0") != std::string::npos,
        "A swap keeps a burst going until it settles");

    EyeIdentityLedger ledger;
    const EyeIdentitySubrects right_half{1000, 800, 2000, 1600, 0, 0, 0, 1000, true};
    ledger.set_now(500);
    ledger.observe_atlas(1, 1, 500, right_half, 0, false);
    expect(ledger.disagreed_since(EyeIdentitySignal::atlas_subrect, 499) &&
        !ledger.disagreed_since(EyeIdentitySignal::atlas_subrect, 500), "Atlas disagreements are timed for burst settling");
    ledger.set_now(600);
    ledger.observe_atlas(1, 2, 600, right_half, 1, false);
    expect(!ledger.disagreed_since(EyeIdentitySignal::atlas_subrect, 500), "An agreeing atlas leaves the time alone");
}

// AC Rally: the first view evaluated each frame draws on the right half.
void test_eye_order_roles() {
    using namespace cheeky::foveated_dlss;
    const auto saved = configured_settings();
    clear_stereo_calibration(); reset_gaze_foveation();
    constexpr std::uint64_t a = 7301, b = 7302;
    register_stereo_view(a); register_stereo_view(b);
    Settings s{}; s.x_offset = -.3F; s.auto_stereo_alignment = false;
    update_settings(s);
    const auto eye = [](std::uint64_t view) { return stereo_eye_assignment(view).eye_index; };
    const auto status = [] { return std::string_view(eye_calibration_status(EyeCalibrationStats{})); };
    (void)settings_for_view(s, a); (void)settings_for_view(s, b);
    expect(eye(a) == 0U && eye(b) == 1U, "Consensus starts from evaluation order");
    expect(stereo_eye_vote_state() == -1 && status() == "Guess: render order", "Nothing is decided yet");
    expect(!note_stereo_view_output(a, 2080, 3114).swapped, "One output alone does not tell");
    const auto place = note_stereo_view_output(b, 0, 3114);
    expect(place.swapped && place.left_role == 0, "The left output takes the left eye at once");
    expect(eye(b) == 0U && eye(a) == 1U && stereo_eye_assignment(b).voted, "The swapped roles count as decided eyes");
    expect(stereo_eye_vote_state() == 1 && status() == "Swapped", "The status says the eyes were swapped");
    expect(settings_for_view(s, b).x_offset == s.x_offset && settings_for_view(s, a).x_offset == -s.x_offset,
        "The stereo offset follows the physical eye");
    expect(!swap_stereo_eye_roles(place.role_revision), "The vote cannot overrule the output order");
    expect(!note_stereo_view_output(a, 2080, 3114).swapped && !note_stereo_view_output(b, 0, 3114).swapped,
        "A steady order stays");
    expect(note_stereo_view_output(a, 0, 3114).moved && note_stereo_view_output(a, 0, 3114).left_role < 0,
        "Outputs at one place do not tell");
    (void)note_stereo_view_output(a, 2080, 3114);

    // Manual with the right eye first: the same physical eyes, from evaluation order.
    s.manual_stereo_mapping = s.manual_stereo_right_first = true;
    update_settings(s);
    expect(eye(a) == 1U && eye(b) == 0U && !stereo_eye_assignment(a).voted,
        "Manual right-first gives the eyes the outputs gave, without the vote");
    expect(stereo_eye_vote_state() == -1, "Switching to Manual drops the vote's swap");
    expect(!provisional_swap_stereo_eye_roles(stereo_eye_assignment(a).role_revision, 0U), "Manual takes no provisional swap");
    expect(settings_for_view(s, a).x_offset == -s.x_offset && settings_for_view(s, b).x_offset == s.x_offset,
        "Right-first moves the stereo offset too");
    for (const auto& detail : stereo_view_details())
        if (detail.view_id == a) expect(detail.second_eye, "The view list shows the physical eye");
    expect(!note_stereo_view_output(b, 0, 3114).swapped && !note_stereo_view_output(a, 2080, 3114).swapped,
        "Manual ignores the output order");
    s.manual_stereo_right_first = false;
    update_settings(s);
    expect(eye(a) == 0U && eye(b) == 1U, "Manual left-first is evaluation order");

    // Marker (Legacy) ignores the right-first switch.
    s.manual_stereo_mapping = false; s.eye_marker_calibration = true; s.manual_stereo_right_first = true;
    update_settings(s);
    expect(eye(a) == 0U && eye(b) == 1U, "Marker ignores right-first");
    expect(!note_stereo_view_output(b, 0, 3114).swapped, "Markers own the mapping, not the outputs");

    // Back to Consensus: right-first is ignored and the outputs decide again.
    s.eye_marker_calibration = false;
    update_settings(s);
    expect(eye(a) == 0U, "Consensus ignores right-first");
    // Separate eye textures: no output order, so one check may swap provisionally.
    (void)note_stereo_view_output(a, 0, 3114); (void)note_stereo_view_output(b, 0, 3114);
    const auto before = stereo_eye_assignment(a).role_revision;
    const auto provisional = provisional_swap_stereo_eye_roles(before, static_cast<unsigned>(EyeIdentitySignal::thumbnail_match));
    expect(provisional && eye(a) == 1U && !stereo_eye_assignment(a).voted && eye_identity_deciding(),
        "A provisional swap moves the eyes but leaves them undecided");
    expect(stereo_eye_vote_state() == 2 && status() == "Provisional (image match)", "The status names the check");
    expect(!provisional_swap_stereo_eye_roles(provisional, 0U), "Once per role change");
    expect(confirm_stereo_eye_roles(provisional) && stereo_eye_vote_state() == 1 && status() == "Swapped" && !eye_identity_deciding(),
        "The vote confirms the provisional swap");
    expect(swap_stereo_eye_roles(provisional) && eye(a) == 0U && status() == "Confirmed", "Or puts render order back");
    expect(note_stereo_view_output(a, 2080, 3114).swapped && eye(b) == 0U, "Consensus finds the eyes from the outputs again");
    unregister_stereo_view(a); unregister_stereo_view(b);
    clear_stereo_calibration(); reset_gaze_foveation();
    update_settings(saved);
}

void test_eye_identity_gpu_decoders() {
    using namespace cheeky::foveated_dlss;
    expect(eye_identity_thumb_height(1920U, 1080U, eye_identity_depth_width, 8U) == 144U, "depth thumbnail keeps aspect");
    expect(eye_identity_thumb_height(100U, 1000U, eye_identity_gradient_width) == eye_identity_gradient_width,
        "tall thumbnail is clamped");
    expect(eye_identity_thumb_height(1000U, 10U, eye_identity_gradient_width) == 0U && eye_identity_thumb_height(0U, 10U, 96U) == 0U,
        "unusable thumbnail rectangles");

    // Synthetic disparity tiles: near tiles (high nearness) match at shift
    // near_shift, far tiles at far_shift. Costs grow away from the best shift.
    const auto tiles = [](int near_shift, int far_shift, unsigned count, bool edge) {
        std::vector<float> t(static_cast<std::size_t>(count) * eye_identity_disparity_stride);
        for (unsigned i = 0; i < count; ++i) {
            float* c = t.data() + static_cast<std::size_t>(i) * eye_identity_disparity_stride;
            const float mean = static_cast<float>(i) / static_cast<float>(count);
            const int best = (edge ? -32 : (mean >= 0.5F ? near_shift : far_shift)) + 32;
            for (int s = 0; s < 65; ++s) c[s] = 0.1F + 0.01F * static_cast<float>(std::abs(s - best));
            c[65] = mean;
            c[66] = 0.01F;
        }
        return t;
    };
    auto t = tiles(-6, -1, 32U, false);
    auto d = eye_identity_aggregate_disparity(t.data(), 32U);
    expect(d.valid && d.near_shift == -6.F && d.far_shift == -1.F && d.near_margin > 0.05F, "disparity tiles aggregate");
    expect(left_view_from_depth_disparity(d).left == 0, "nearer surface further left in B: A is left");
    t = tiles(5, 1, 32U, false);
    expect(left_view_from_depth_disparity(eye_identity_aggregate_disparity(t.data(), 32U)).left == 1,
        "nearer surface further right in B: B is left");
    t = tiles(0, 0, 32U, false);
    const auto shared = left_view_from_depth_disparity(eye_identity_aggregate_disparity(t.data(), 32U));
    expect(shared.left < 0 && shared.shared_camera, "identical depth is one shared camera");
    t = tiles(-6, -1, 32U, true);
    expect(!eye_identity_aggregate_disparity(t.data(), 32U).valid, "best shift at the search edge is ignored");
    t = tiles(-6, -1, 6U, false);
    expect(!eye_identity_aggregate_disparity(t.data(), 6U).valid, "too few informative tiles abstain");
    t = tiles(-6, -1, 32U, false);
    for (unsigned i = 0; i < 32U; ++i) t[static_cast<std::size_t>(i) * eye_identity_disparity_stride + 66U] = 0.F;
    expect(!eye_identity_aggregate_disparity(t.data(), 32U).valid, "flat tiles abstain");

    const std::uint32_t votes[]{1U | (2U << 4U), 2U, 1U << 4U, 0U, 3U};
    const auto counts = eye_identity_sum_votes(votes, 5U);
    expect(counts.own[0] == 1U && counts.other[0] == 1U && counts.own[1] == 1U && counts.other[1] == 1U,
        "motion vector vote codes");

    using S = EyeIdentityGpuStep;
    EyeIdentityGpuSchedule schedule;
    expect(schedule.on_evaluation(1U, 100U, 80U, 1000U, false) == S::none, "schedule waits for idle resources");
    expect(schedule.on_evaluation(1U, 100U, 80U, 1000U) == S::first_a && schedule.cycle() == 1U, "cycle starts with A");
    expect(schedule.on_evaluation(2U, 120U, 80U, 1005U) == S::none, "B must match A's size");
    expect(schedule.on_evaluation(2U, 100U, 80U, 1010U) == S::first_b && schedule.view_b() == 2U, "same-size B follows");
    expect(schedule.want_submission(0U, 1020U) && !schedule.want_submission(0U, 1021U) &&
        schedule.want_submission(1U, 1022U), "each eye image is wanted once");
    expect(schedule.on_evaluation(2U, 100U, 80U, 1030U) == S::none, "frame 2 starts with A");
    expect(schedule.on_evaluation(1U, 100U, 80U, 1031U) == S::second_a &&
        schedule.on_evaluation(2U, 100U, 80U, 1040U) == S::second_b, "frame 2 samples both views");
    expect(schedule.on_evaluation(1U, 100U, 80U, 1600U) == S::none, "one cycle per period");
    expect(schedule.on_evaluation(1U, 100U, 80U, 2001U) == S::first_a && schedule.cycle() == 2U, "next period starts a cycle");
    expect(schedule.on_evaluation(1U, 100U, 80U, 2050U) == S::none, "A again within the pair window waits for B");
    expect(schedule.on_evaluation(2U, 100U, 80U, 2001U + EyeIdentityGpuSchedule::pair_window_ms + 1U) == S::none,
        "late B is not paired");
    expect(schedule.on_evaluation(1U, 100U, 80U, 2103U) == S::abandon, "A after a lost B abandons the cycle");
    expect(schedule.on_evaluation(1U, 100U, 80U, 2104U) == S::first_a, "A restarts frame 1 at once");
    expect(!schedule.want_submission(0U, 2105U), "no eye images before frame 1 completes");
    schedule.cancel();
    expect(schedule.on_evaluation(1U, 100U, 80U, 2150U) == S::none, "cancelled cycle waits for the next period");
    expect(schedule.on_evaluation(1U, 100U, 80U, 2160U, true, true) == S::first_a, "a burst does not wait for the period");

    // A complete cycle ends once its results are in, not at the one-second timeout.
    EyeIdentityGpuSchedule quick;
    expect(quick.on_evaluation(1U, 100U, 80U, 1000U) == S::first_a && quick.on_evaluation(2U, 100U, 80U, 1001U) == S::first_b &&
        quick.on_evaluation(1U, 100U, 80U, 1010U) == S::second_a && quick.on_evaluation(2U, 100U, 80U, 1011U) == S::second_b,
        "a full cycle");
    expect(quick.on_evaluation(1U, 100U, 80U, 1020U, false, true) == S::none, "results still pending");
    expect(quick.on_evaluation(1U, 100U, 80U, 1030U, true, true) == S::first_a && quick.cycle() == 2U,
        "a burst starts the next cycle as soon as the last one is in");
    for (std::uint64_t t : {1031ULL, 1040ULL, 1041ULL}) (void)quick.on_evaluation(t == 1040U ? 1U : 2U, 100U, 80U, t);
    expect(quick.on_evaluation(1U, 100U, 80U, 1200U, true, false, true) == S::none,
        "while deciding, cycles wait the short period");
    expect(quick.on_evaluation(1U, 100U, 80U, 1030U + EyeIdentityGpuSchedule::quick_period_ms, true, false, true) == S::first_a,
        "while deciding, cycles come every 250 ms");
    for (std::uint64_t t : {1281ULL, 1290ULL, 1291ULL}) (void)quick.on_evaluation(t == 1290U ? 1U : 2U, 100U, 80U, t);
    expect(quick.on_evaluation(1U, 100U, 80U, 1600U) == S::none && quick.on_evaluation(1U, 100U, 80U, 2030U) == S::first_a,
        "decided eyes go back to the normal period");
}

void test_eye_identity_signals() {
    using namespace cheeky::foveated_dlss;
    using V = EyeIdentityVerdict;
    expect(eye_identity_view_verdict(0, 0) == V::agree && eye_identity_view_verdict(1, 0) == V::disagree &&
        eye_identity_view_verdict(-1, 0) == V::abstain && eye_identity_view_verdict(1, -1) == V::unassigned,
        "view verdicts");
    expect(eye_identity_pair_verdict(0, 0, 1) == V::agree && eye_identity_pair_verdict(1, 0, 1) == V::disagree &&
        eye_identity_pair_verdict(0, 1, 1) == V::unassigned && eye_identity_pair_verdict(-1, 0, 1) == V::abstain,
        "pair verdicts");

    // NGX projection: row-vector and column-vector layouts of one asymmetric frustum.
    const float l = -1.2F, r = 0.9F, u = 1.F, d = -0.8F;
    float row[16]{};
    row[0] = 2.F / (r - l); row[5] = 2.F / (u - d);
    row[8] = -(r + l) / (r - l); row[9] = -(u + d) / (u - d);
    row[10] = 1.F; row[11] = 1.F; row[14] = -0.1F;
    float column[16]{};
    for (unsigned i = 0; i < 4; ++i) for (unsigned j = 0; j < 4; ++j) column[j * 4 + i] = row[i * 4 + j];
    const auto from_row = gaze_projection_from_ngx_matrix(row);
    const auto from_column = gaze_projection_from_ngx_matrix(column);
    expect(from_row.valid && std::abs(from_row.left - l) < 1e-4F && std::abs(from_row.right - r) < 1e-4F &&
        std::abs(from_row.up - u) < 1e-4F && std::abs(from_row.down - d) < 1e-4F, "row-vector NGX matrix");
    expect(gaze_projection_matches(from_row, from_column), "column-vector NGX matrix matches its transpose");
    float sheared[16]{};
    std::copy(std::begin(row), std::end(row), std::begin(sheared));
    sheared[1] = 0.3F;
    expect(!gaze_projection_from_ngx_matrix(sheared).valid, "arbitrary NGX matrix is rejected");
    expect(!gaze_projection_from_ngx_matrix(nullptr).valid, "missing NGX matrix is rejected");

    // Atlas subrects.
    const EyeIdentitySubrects full{1000, 800, 2000, 1600, 0, 0, 0, 0, true};
    const EyeIdentitySubrects right_half{1000, 800, 2000, 1600, 1000, 1000, 1000, 2000, true};
    expect(eye_from_atlas_subrect(full) < 0, "full-frame view at X=0 abstains");
    expect(eye_from_atlas_subrect(right_half) == 1, "right half of an atlas is the right eye");
    expect(left_view_from_atlas_offsets(full, right_half) == 0 && left_view_from_atlas_offsets(right_half, full) == 1,
        "atlas offsets order left to right");
    const EyeIdentitySubrects other_size{500, 400, 2000, 1600, 1000, 0, 0, 0, true};
    expect(left_view_from_atlas_offsets(full, other_size) < 0, "different view sizes never pair");
    EyeIdentityLedger atlas;
    atlas.observe_atlas(1, 1, 100, full, 0, true);
    atlas.observe_atlas(2, 2, 101, right_half, 1, true);
    expect(atlas.counts(EyeIdentitySignal::atlas_subrect).agree == 2, "atlas single and pair verdicts agree");
    expect(atlas.counts(EyeIdentitySignal::atlas_subrect).abstain == 1, "X=0 view abstains alone");
    expect(!atlas.observe_atlas(2, 2, 102, right_half, 1, true), "atlas repeat pass is ignored");
    atlas.observe_atlas(1, 3, 110, full, 1, false);
    atlas.observe_atlas(2, 4, 111, right_half, 0, false);
    expect(atlas.counts(EyeIdentitySignal::atlas_subrect).disagree == 2, "swapped atlas eyes disagree");

    // Release order: one evaluation before each eye's release.
    EyeIdentityLedger order;
    order.note_release(2, 0);
    order.note_evaluation(10, 10, 0, true);
    order.note_release(1, 20);
    order.note_evaluation(11, 30, 1, true);
    order.note_release(2, 40);
    expect(order.counts(EyeIdentitySignal::release_order).agree == 2, "evaluations before each release agree");
    order.note_evaluation(10, 50, 0, true);
    order.note_evaluation(11, 55, 1, true);
    order.note_release(1, 60);
    order.note_release(2, 70);
    expect(order.counts(EyeIdentitySignal::release_order).abstain == 2, "both views before either release abstain");
    order.note_evaluation(10, 80, 1, false);
    expect(order.note_release(1, 90), "evaluation released with the other eye disagrees");
    order.note_evaluation(10, 100, 0, false);
    order.note_release(3, 110);
    expect(order.counts(EyeIdentitySignal::release_order).abstain == 3, "side-by-side release abstains");
    order.note_evaluation(10, 2'000'000, 0, false);
    order.note_release(1, 2'000'010);
    expect(order.counts(EyeIdentitySignal::release_order).agree == 2, "stale release gap abstains silently");

    // Single handle alternation: one view seen on both eyes.
    EyeIdentityLedger single;
    single.note_release(2, 0);
    single.note_evaluation(7, 10, 0, true);
    single.note_release(1, 20);
    expect(single.view_eyes(7) == 1U, "handle seen on the left eye");
    expect(single.counts(EyeIdentitySignal::single_handle_alternation).agree == 0, "no prediction before both eyes");
    single.note_evaluation(7, 30, 1, true);
    single.note_release(2, 40);
    expect(single.view_eyes(7) == 3U, "handle seen on both eyes");
    single.note_evaluation(7, 50, 0, true);
    expect(single.counts(EyeIdentitySignal::single_handle_alternation).agree == 1, "alternation predicts the next eye");
    single.note_release(1, 60);
    expect(single.note_evaluation(7, 70, 0, true), "wrong alternation disagrees");

    // Depth disparity: near surfaces shift further left in the right view.
    EyeIdentityDisparity disparity{-6.F, -1.F, 0.2F, 0.1F, 20, 20, true};
    expect(left_view_from_depth_disparity(disparity).left == 0, "first view is left when near shifts left");
    disparity.near_shift = 4.F; disparity.far_shift = 0.F;
    expect(left_view_from_depth_disparity(disparity).left == 1, "second view is left when near shifts right");
    disparity.near_shift = 0.F; disparity.far_shift = 0.F;
    const auto shared = left_view_from_depth_disparity(disparity);
    expect(shared.left < 0 && shared.shared_camera, "zero near disparity is a shared camera");
    disparity.near_shift = -6.F; disparity.near_tiles = 3;
    expect(left_view_from_depth_disparity(disparity).left < 0, "too few near tiles abstain");
    disparity.near_tiles = 20; disparity.near_margin = 0.01F;
    expect(left_view_from_depth_disparity(disparity).left < 0, "flat cost curve abstains");

    // Thumbnail match.
    std::vector<float> a(64 * 36), b(64 * 36);
    for (unsigned y = 0; y < 36; ++y) for (unsigned x = 0; x < 64; ++x) {
        a[y * 64 + x] = std::sin(x * 0.4F) * std::cos(y * 0.3F);
        b[y * 64 + x] = std::cos(x * 0.25F + y * 0.5F);
    }
    expect(eye_identity_thumbnail_ncc(a.data(), a.data(), 64, 36) > 0.99F, "identical thumbnails correlate");
    std::vector<float> shifted(64 * 36);
    for (unsigned y = 0; y < 36; ++y) for (unsigned x = 0; x < 64; ++x)
        shifted[y * 64 + x] = a[y * 64 + (x + 1 < 64 ? x + 1 : x)];
    expect(eye_identity_thumbnail_ncc(a.data(), shifted.data(), 64, 36) > 0.95F, "small offset is searched");
    std::vector<float> flat(64 * 36, 0.5F);
    expect(eye_identity_thumbnail_ncc(a.data(), flat.data(), 64, 36) < -0.5F, "flat thumbnail has no score");
    expect(eye_from_thumbnail_scores({{{0.9F, 0.2F}, {0.3F, 0.95F}}}) == 0, "straight thumbnail assignment");
    expect(eye_from_thumbnail_scores({{{0.2F, 0.9F}, {0.95F, 0.3F}}}) == 1, "crossed thumbnail assignment");
    expect(eye_from_thumbnail_scores({{{0.9F, 0.88F}, {0.9F, 0.91F}}}) < 0, "shared content abstains");
    expect(eye_from_thumbnail_scores({{{0.3F, 0.1F}, {0.1F, 0.2F}}}) < 0, "weak thumbnail match abstains");

    // Motion vector vote.
    expect(motion_vector_vote(90, 10) == 1, "own vectors win");
    expect(motion_vector_vote(10, 90) == 0, "other view's vectors win");
    expect(motion_vector_vote(50, 50) < 0, "tied vectors abstain");
    expect(motion_vector_vote(5, 1) < 0, "few differing pixels abstain");
}

void test_projection() {
    using namespace cheeky::gaze_math;
    const Pose identity{};
    constexpr float quarter_pi = 0.78539816339F;
    float u{};
    float v{};
    expect(project_gaze_to_view(
        identity, identity,
        {-quarter_pi, quarter_pi, quarter_pi, -quarter_pi}, u, v
    ), "center gaze projects into a symmetric view");
    expect_near(u, 0.5F, 0.0001F, "symmetric projection has centered U");
    expect_near(v, 0.5F, 0.0001F, "symmetric projection has centered V");

    expect(project_gaze_to_view(
        identity, identity,
        {-0.9F, 0.6F, 0.7F, -0.5F}, u, v
    ), "center gaze projects into an asymmetric view");
    const auto expected_u = -std::tan(-0.9F) /
        (std::tan(0.6F) - std::tan(-0.9F));
    const auto expected_v = std::tan(0.7F) /
        (std::tan(0.7F) - std::tan(-0.5F));
    expect_near(u, expected_u, 0.0001F, "asymmetric FOV changes center U");
    expect_near(v, expected_v, 0.0001F, "asymmetric FOV changes center V");

    Pose backwards{};
    backwards.orientation = {0.0F, 1.0F, 0.0F, 0.0F};
    expect(!project_gaze_to_view(
        backwards, identity,
        {-quarter_pi, quarter_pi, quarter_pi, -quarter_pi}, u, v
    ), "gaze behind the view is rejected");

    const auto sine = std::sin(quarter_pi * 0.5F);
    const auto cosine = std::cos(quarter_pi * 0.5F);
    Pose gaze{};
    Pose view{};
    gaze.orientation = {0.0F, sine, 0.0F, cosine};
    view.orientation = gaze.orientation;
    expect(project_gaze_to_view(
        gaze, view,
        {-quarter_pi, quarter_pi, quarter_pi, -quarter_pi}, u, v
    ), "matching gaze and view poses transform into view space");
    expect_near(u, 0.5F, 0.0001F, "pose transform preserves centered U");
}

void test_geometry() {
    using namespace cheeky::foveated_dlss;
    FoveationParameters parameters{};
    parameters.width = 0.5F;
    parameters.height = 0.5F;
    parameters.x_offset = 0.25F;
    parameters.y_offset = -0.5F;
    FoveationGeometry fixed{};
    FoveationGeometry explicit_center{};
    expect(calculate_foveation_geometry(
        parameters, 1000U, 800U, 2000U, 1600U, 17U, 23U, fixed
    ), "fixed geometry succeeds");
    const float center_u = (fixed.input_base_x + fixed.input_width * 0.5F) /
        1000.0F;
    const float center_v = (fixed.input_base_y + fixed.input_height * 0.5F) /
        800.0F;
    expect(calculate_foveation_geometry_at_center(
        parameters, {center_u, center_v, 1U},
        1000U, 800U, 2000U, 1600U, 17U, 23U, explicit_center
    ), "explicit-center geometry succeeds");
    expect(fixed.input_base_x == explicit_center.input_base_x &&
        fixed.input_base_y == explicit_center.input_base_y &&
        fixed.output_base_x == explicit_center.output_base_x &&
        fixed.output_base_y == explicit_center.output_base_y,
        "fixed-mode geometry remains bit compatible");
    const auto resolved_offsets = foveation_offsets_from_geometry(
        fixed, 1000U, 800U
    );
    expect_near(resolved_offsets.x, parameters.x_offset, 0.0021F,
        "geometry recovers the composite X offset");
    expect_near(resolved_offsets.y, parameters.y_offset, 0.0026F,
        "geometry recovers the composite Y offset");

    FoveationGeometry clamped{};
    expect(calculate_foveation_geometry_at_center(
        parameters, {-2.0F, 4.0F, 8U},
        1000U, 800U, 2000U, 1600U, 0U, 0U, clamped
    ), "out-of-range center is clamped");
    expect(clamped.input_base_x == 0U,
        "left-clamped center starts at the left edge");
    expect(clamped.input_base_y == 400U,
        "bottom-clamped center starts at the bottom edge");

    FoveationGeometry quantized{};
    expect(calculate_foveation_geometry_at_center(
        parameters, {0.613F, 0.427F, 8U},
        1000U, 800U, 2000U, 1600U, 0U, 0U, quantized
    ), "quantized geometry succeeds");
    expect(quantized.input_base_x % 8U == 0U &&
        quantized.input_base_y % 8U == 0U,
        "crop origins are quantized to eight render pixels");
}

void test_mapping_policy() {
    using namespace cheeky::foveated_dlss;
    GazeMappingPolicyState state{};
    auto result = update_gaze_mapping(state, 1U, 0U, 1U, 100);
    expect(!result.stable && state.consecutive_matches == 1U,
        "first exact resource match is provisional");
    result = update_gaze_mapping(state, 1U, 0U, 1U, 100);
    expect(!result.stable && state.consecutive_matches == 1U,
        "repeated evaluation in one display frame does not stabilize mapping");
    result = update_gaze_mapping(state, 1U, 0U, 1U, 101);
    expect(result.stable, "two display-frame matches stabilize mapping");
    result = update_gaze_mapping(state, 0U, unmapped_gaze_view, 1U, 102);
    expect(result.invalidated && state.view_index == unmapped_gaze_view,
        "resource mismatch invalidates mapping immediately");
    static_cast<void>(update_gaze_mapping(state, 1U, 0U, 1U, 103));
    result = update_gaze_mapping(state, 1U, 1U, 2U, 104);
    expect(result.changed && !result.stable,
        "swapchain generation or eye change requires remapping");
}

void test_packed_stereo_mapping_policy() {
    using namespace cheeky::foveated_dlss;
    PackedStereoMappingInput input{};
    input.view_count = 2U;
    input.dlss_eye_index = 0U;
    input.output_width = 3894U;
    input.output_height = 3126U;
    input.views[0] = {
        0, 0, 3894U, 3126U, 0U, 0x100U, 0x200U, true
    };
    input.views[1] = {
        3894, 0, 3894U, 3126U, 0U, 0x100U, 0x200U, true
    };
    expect(select_packed_stereo_gaze_view(input) == 0U,
        "packed stereo maps the first DLSS role to OpenXR eye zero");
    GazeMappingPolicyState state{};
    auto mapping = update_gaze_mapping(
        state, 1U, select_packed_stereo_gaze_view(input), 7U, 100
    );
    expect(!mapping.stable,
        "first packed-stereo display-frame match is provisional");
    mapping = update_gaze_mapping(
        state, 1U, select_packed_stereo_gaze_view(input), 7U, 101
    );
    expect(mapping.stable,
        "two packed-stereo display-frame matches stabilize mapping");
    input.dlss_eye_index = 1U;
    expect(select_packed_stereo_gaze_view(input) == 1U,
        "packed stereo maps the second DLSS role to OpenXR eye one");
    input.output_origin_x = 3894U;
    expect(select_packed_stereo_gaze_view(input) == 1U,
        "packed stereo accepts the second eye's packed output origin");

    input.output_origin_x = 0U;
    input.views[1].resource_identity = 0x101U;
    expect(select_packed_stereo_gaze_view(input) == unmapped_gaze_view,
        "separate OpenXR resources do not use the packed fallback");
    input.views[1].swapchain_identity = 0x201U;
    expect(select_packed_stereo_gaze_view(input) == 1U,
        "ACC split swapchains preserve the second eye's packed layout");
    input.dlss_eye_index = 0U;
    expect(select_packed_stereo_gaze_view(input) == 0U,
        "ACC split swapchains map the first stereo role");
    input.views[1].rect_x = 0;
    expect(select_packed_stereo_gaze_view(input) == unmapped_gaze_view,
        "split swapchains still require complementary packed rectangles");
    input.views[1].rect_x = 3894;
    input.views[1].array_index = 1U;
    expect(select_packed_stereo_gaze_view(input) == unmapped_gaze_view,
        "split swapchains reject unsupported array slices");
    input.views[1].array_index = 0U;
    input.views[1].swapchain_identity = 0x200U;
    input.views[1].resource_identity = 0x100U;
    input.views[1].rect_x = 4000;
    expect(select_packed_stereo_gaze_view(input) == unmapped_gaze_view,
        "gapped OpenXR rectangles do not use the packed fallback");
    mapping = update_gaze_mapping(
        state, 0U, select_packed_stereo_gaze_view(input), 7U, 102
    );
    expect(mapping.invalidated,
        "invalid packed layout immediately invalidates a stable mapping");
    input.views[1].rect_x = 3894;
    input.output_width = 3800U;
    expect(select_packed_stereo_gaze_view(input) == unmapped_gaze_view,
        "mismatched DLSS dimensions do not use the packed fallback");
    input.output_width = 3894U;
    input.output_origin_x = 1U;
    expect(select_packed_stereo_gaze_view(input) == unmapped_gaze_view,
        "subrect DLSS output does not use the packed fallback");
}

void test_temporal_policy() {
    using namespace cheeky::foveated_dlss;
    GazeTemporalPolicyState clamp_state{};
    const auto clamped = update_gaze_temporal_policy(
        clamp_state, {0.5, 1, -1.0F, 2.0F, 0.5F, 0.5F, 0.0F,
                      0.100, 0.150, true}
    );
    expect_near(clamped.center_u, 0.0F, 0.0001F,
        "gaze U is clamped to the view");
    expect_near(clamped.center_v, 1.0F, 0.0001F,
        "gaze V is clamped to the view");

    GazeTemporalPolicyState state{};
    auto result = update_gaze_temporal_policy(
        state, {1.0, 1, 0.2F, 0.8F, 0.5F, 0.5F, 20.0F,
                0.100, 0.150, true}
    );
    expect(result.using_gaze, "first valid sample starts gaze tracking");
    expect_near(result.center_u, 0.2F, 0.0001F,
        "first valid sample is not delayed");

    result = update_gaze_temporal_policy(
        state, {1.020, 2, 0.8F, 0.2F, 0.5F, 0.5F, 20.0F,
                0.100, 0.150, true}
    );
    expect(result.center_u > 0.5F && result.center_u < 0.8F,
        "twenty millisecond filter smooths a saccade");
    const auto held_u = result.center_u;
    result = update_gaze_temporal_policy(
        state, {1.100, 2, 0.0F, 0.0F, 0.5F, 0.5F, 20.0F,
                0.100, 0.150, false}
    );
    expect_near(result.center_u, held_u, 0.0001F,
        "tracking loss holds the last gaze for 100 ms");
    result = update_gaze_temporal_policy(
        state, {1.195, 2, 0.0F, 0.0F, 0.5F, 0.5F, 20.0F,
                0.100, 0.150, false}
    );
    expect(result.center_u < held_u && result.center_u > 0.5F,
        "tracking loss interpolates toward fixed center");
    result = update_gaze_temporal_policy(
        state, {1.280, 2, 0.0F, 0.0F, 0.5F, 0.5F, 20.0F,
                0.100, 0.150, false}
    );
    expect(!result.using_gaze && std::abs(result.center_u - 0.5F) < 0.0001F,
        "an extended tracking loss finishes the move to fixed placement");
    result = update_gaze_temporal_policy(
        state, {1.300, 3, 0.25F, 0.75F, 0.5F, 0.5F, 20.0F,
                0.100, 0.150, true}
    );
    expect(result.using_gaze && result.center_u < 0.5F,
        "a new sample resumes gaze placement after the fallback");

    GazeTemporalPolicyState blink{};
    result = update_gaze_temporal_policy(blink, {2.0, 1, 0.2F, 0.3F, 0.5F, 0.5F, 0.0F, 0.400, 0.150, true});
    result = update_gaze_temporal_policy(blink, {2.3, 1, 0.0F, 0.0F, 0.5F, 0.5F, 0.0F, 0.400, 0.150, false});
    expect(result.using_gaze && std::abs(result.center_u - 0.2F) < 0.0001F,
        "a 300 ms blink within a 400 ms hold keeps the last gaze");
    result = update_gaze_temporal_policy(blink, {2.35, 2, 0.21F, 0.3F, 0.5F, 0.5F, 0.0F, 0.400, 0.150, true});
    expect(result.using_gaze && std::abs(result.center_u - 0.21F) < 0.0001F,
        "a new sample resumes gaze placement after a held blink");
}

void test_reset_policy() {
    using namespace cheeky::foveated_dlss;
    const GazeCropPolicyState none{};
    const GazeCropPolicyState first{100U, 100U, 400U, 300U, true};
    auto result = evaluate_gaze_reset(
        none, first, true, false
    );
    expect(result.reason == GazeResetReason::first_valid,
        "first valid gaze resets history");
    const GazeCropPolicyState small_move{140U, 120U, 400U, 300U, true};
    result = evaluate_gaze_reset(
        first, small_move, true, false
    );
    expect(result.reason == GazeResetReason::none,
        "small gaze motion preserves history");
    const GazeCropPolicyState non_overlapping{500U, 100U, 400U, 300U, true};
    result = evaluate_gaze_reset(
        first, non_overlapping, true, false
    );
    expect(result.reason == GazeResetReason::none && result.delta_x == 400U,
        "crop movement preserves history and reports displacement even without overlap");
    const GazeCropPolicyState resized{100U, 100U, 420U, 300U, true};
    result = evaluate_gaze_reset(
        first, resized, true, false
    );
    expect(result.reason == GazeResetReason::crop_size_changed,
        "crop-size change resets history");
    result = evaluate_gaze_reset(
        first, first, true, true
    );
    expect(result.reason == GazeResetReason::remapped,
        "view remapping resets history");
}

void test_abi() {
    static_assert(CHEEKY_GAZE_MAX_VIEWS == 2U);
    static_assert(sizeof(CheekyGazeViewV1) == 88U);
    static_assert(sizeof(CheekyGazeSnapshotV1) == 368U);
    CheekyGazeSnapshotV1 snapshot{};
    snapshot.abi_version = CHEEKY_GAZE_ABI_VERSION;
    snapshot.structure_size = sizeof(snapshot);
    expect(snapshot.abi_version == 4U &&
        snapshot.structure_size >= sizeof(CheekyGazeSnapshotV1),
        "snapshot ABI version and size are self-describing");
}

void test_core_d3d12_evaluation_is_intercepted() {
    using namespace cheeky::foveated_dlss;
    D3D12DispatchHarness harness{};
    dispatch_harness = &harness;
    const D3D12NgxEvaluationCall call{
        D3D12NgxRoute::core_runtime, nullptr, nullptr, nullptr, nullptr
    };
    const auto result = dispatch_d3d12_ngx_evaluation(
        call, &fake_d3d12_original, &fake_d3d12_processor, &harness
    );
    expect(result == 0x200U,
        "core D3D12 evaluation returns the processor result");
    expect(harness.processor_calls == 1,
        "core D3D12 evaluation enters the Cheeky processor once");
    expect(harness.original_calls == 0,
        "core D3D12 evaluation is not forwarded before processing");
    expect(harness.active_during_processor,
        "core D3D12 processing runs inside an interception scope");
    expect(harness.observed_route == D3D12NgxRoute::core_runtime,
        "core D3D12 processing retains its runtime route");
    dispatch_harness = nullptr;
}

void test_selectable_d3d12_hook_path() {
    using namespace cheeky::foveated_dlss;
    expect(Settings{}.d3d12_lower_hook && d3d12_lower_hook_enabled(), "Lower hook is the startup default without VR detection");
    D3D12DispatchHarness harness{};
    dispatch_harness = &harness;
    const auto lower = +[](ID3D12GraphicsCommandList* list, const NgxHandle* handle,
        const NgxParameters* params, NgxProgressCallback callback) -> NgxResult {
        return dispatch_d3d12_ngx_evaluation({D3D12NgxRoute::public_runtime, list, handle, params, callback},
            fake_d3d12_original, fake_d3d12_processor, dispatch_harness);
    };
    for (const bool use_lower : {true, false}) {
        configure_d3d12_hook_path(use_lower); // Simulate startup in each configuration.
        harness = {};
        expect(dispatch_d3d12_ngx_evaluation({D3D12NgxRoute::core_runtime}, lower,
            fake_d3d12_processor, &harness) == 0x200U && harness.processor_calls == 1 &&
            harness.observed_route == (use_lower ? D3D12NgxRoute::public_runtime : D3D12NgxRoute::core_runtime),
            "Selected hook alone owns a core-to-feature evaluation");
        auto settings = configured_settings(); settings.d3d12_lower_hook = !use_lower;
        update_settings(settings);
        expect(d3d12_lower_hook_enabled() == use_lower && d3d12_hook_restart_required(settings.d3d12_lower_hook),
            "Saving a hook toggle cannot change live ownership");
    }
    configure_d3d12_hook_path(true);
    harness = {};
    expect(dispatch_d3d12_ngx_evaluation({D3D12NgxRoute::public_runtime}, fake_d3d12_original,
        fake_d3d12_processor, &harness) == 0x200U && harness.processor_calls == 1,
        "Standalone feature-runtime calls work without an outer core call");
    harness = {};
    expect(dispatch_d3d12_ngx_evaluation({D3D12NgxRoute::core_runtime}, fake_d3d12_original,
        fake_d3d12_processor, &harness) == 0x100U && harness.processor_calls == 0 && harness.original_calls == 1,
        "Missing lower hook passes through without secretly processing higher");
    harness = {}; harness.nest_core_evaluation = true;
    expect(dispatch_d3d12_ngx_evaluation({D3D12NgxRoute::public_runtime}, fake_d3d12_original,
        fake_d3d12_processor, &harness) == 0xBAD00007U && harness.original_calls == 0,
        "Lower private work cannot leak into an upstream core hook");
    configure_d3d12_hook_path(false);
    enable_afw_compatibility();
    harness = {};
    expect(dispatch_d3d12_ngx_evaluation({D3D12NgxRoute::core_runtime}, lower,
        fake_d3d12_processor, &harness) == 0x200U && harness.observed_route == D3D12NgxRoute::core_runtime,
        "Runtime detection does not override the user's higher hook choice");
    dispatch_harness = nullptr;
}

void test_nested_d3d12_evaluation_is_forwarded_once() {
    using namespace cheeky::foveated_dlss;
    D3D12DispatchHarness harness{};
    harness.nest_core_evaluation = true;
    dispatch_harness = &harness;
    const D3D12NgxEvaluationCall call{
        D3D12NgxRoute::public_runtime, nullptr, nullptr, nullptr, nullptr
    };
    const auto result = dispatch_d3d12_ngx_evaluation(
        call, &fake_d3d12_original, &fake_d3d12_processor, &harness
    );
    expect(result == 0x100U,
        "nested core evaluation returns the original NGX result");
    expect(harness.processor_calls == 1,
        "public-to-core evaluation enters the Cheeky processor once");
    expect(harness.original_calls == 1,
        "nested core evaluation forwards to NGX exactly once");
    expect(!d3d12_ngx_interception_active(),
        "D3D12 interception scope is released after evaluation");
    dispatch_harness = nullptr;
}

void test_d3d12_route_names() {
    using namespace cheeky::foveated_dlss;
    expect(std::strcmp(
        d3d12_ngx_route_name(D3D12NgxRoute::public_runtime),
        "Public nvngx_dlss.dll"
    ) == 0, "public D3D12 NGX route has a diagnostic label");
    expect(std::strcmp(
        d3d12_ngx_route_name(D3D12NgxRoute::core_runtime),
        "Core _nvngx.dll"
    ) == 0, "core D3D12 NGX route has a diagnostic label");
}

void test_nested_d3d12_lifecycle_scope_is_passthrough() {
    using namespace cheeky::foveated_dlss;
    expect(!d3d12_ngx_interception_active(),
        "D3D12 lifecycle starts outside interception");
    {
        D3D12NgxInterceptionScope outer;
        expect(outer.outermost(),
            "first D3D12 lifecycle hook owns interception");
        expect(d3d12_ngx_interception_active(),
            "D3D12 lifecycle scope marks interception active");
        D3D12NgxInterceptionScope nested;
        expect(!nested.outermost(),
            "nested D3D12 lifecycle hook is passthrough");
    }
    expect(!d3d12_ngx_interception_active(),
        "D3D12 lifecycle scope restores thread state");
}

void test_core_d3d12_route_is_published_to_diagnostics() {
    using namespace cheeky::foveated_dlss;
    diagnostic_note_d3d12_ngx_route(D3D12NgxRoute::core_runtime);
    expect(
        diagnostic_snapshot(DiagnosticApi::d3d12).d3d12_ngx_route ==
            D3D12NgxRoute::core_runtime,
        "core D3D12 route is visible in diagnostics"
    );
}

void test_multimip_game_output_uses_single_mip_private_output() {
    using namespace cheeky::foveated_dlss;
    D3D12_RESOURCE_DESC game_output{};
    game_output.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    game_output.Width = 8824U;
    game_output.Height = 3542U;
    game_output.DepthOrArraySize = 1U;
    game_output.MipLevels = 4U;
    game_output.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    game_output.SampleDesc.Count = 1U;
    game_output.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    const auto plan = plan_d3d12_output(game_output, 2206U, 886U);
    expect(plan.compatible,
        "multi-mip game output is compatible with foveated D3D12 processing");
    expect(plan.private_description.Width == 2206U &&
            plan.private_description.Height == 886U,
        "private D3D12 output uses the requested foveated dimensions");
    expect(plan.private_description.MipLevels == 1U,
        "private D3D12 output contains only the DLSS mip");
    expect(plan.private_description.Format == DXGI_FORMAT_R11G11B10_FLOAT,
        "private D3D12 output preserves the game output format");
}

void test_multimip_game_output_is_dlss_nr_compatible() {
    using namespace cheeky::foveated_dlss;
    D3D12_RESOURCE_DESC game_output{};
    game_output.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    game_output.Width = 10380U;
    game_output.Height = 4168U;
    game_output.DepthOrArraySize = 1U;
    game_output.MipLevels = 4U;
    game_output.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    game_output.SampleDesc.Count = 1U;
    game_output.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    expect(is_dlss_nr_output_compatible(game_output),
        "DLSS-NR accepts the multi-mip mip-zero output used by ACE");
}

void test_msfs_array_output_contract() {
    using namespace cheeky::foveated_dlss;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 3024;
    desc.Height = 2836;
    desc.MipLevels = 12;
    desc.DepthOrArraySize = 2;
    desc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    for (const auto slices : {2U, 4U}) {
        desc.DepthOrArraySize = static_cast<UINT16>(slices);
        const auto plan = plan_d3d12_output(desc, 1664, 1276);
        expect(plan.compatible, "MSFS array output accepted for SR");
        expect(plan.private_description.DepthOrArraySize == 1 &&
            plan.private_description.MipLevels == 1 &&
            plan.private_description.Width == 1664 &&
            plan.private_description.Height == 1276,
            "SR scratch is a single-slice single-mip crop");
        expect(!is_dlss_nr_output_compatible(desc),
            "SR array support does not silently enable unsupported NR arrays");
    }
    desc.SampleDesc.Count = 2;
    expect(!plan_d3d12_output(desc, 1664, 1276).compatible, "MSAA stays rejected");
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    expect(!plan_d3d12_output(desc, 1664, 1276).compatible, "missing UAV stays rejected");
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    expect(!plan_d3d12_output(desc, 1664, 1276).compatible, "3D output stays rejected");
}

void test_streamline_supersampling_creation() {
    using namespace cheeky::foveated_dlss;
    struct Parameters {
        unsigned width{688}, height{288}, output_width{1376}, output_height{576};
        unsigned writes{};
        bool missing_height{};
        NgxResult Get(const char* name, unsigned* value) const {
            if (std::strcmp(name, "Height") == 0 && missing_height) return 0xBAD00005U;
            *value = std::strcmp(name, "Width") == 0 ? width : height;
            return 1U;
        }
        void Set(const char* name, unsigned value) {
            ++writes;
            (std::strcmp(name, "Width") == 0 ? width : height) = value;
        }
    } parameters;
    // MSFS Performance mode at 2x: SL proposes 688x288, but the input crop
    // (including low-resolution motion) still contains only 344x144 pixels.
    {
        StreamlineCreateExtentScope scope(&parameters, 344U, 144U);
        expect(parameters.width == 344U && parameters.height == 144U,
            "scaled SL feature uses actual color/depth/low-res MV input dimensions");
        expect(parameters.output_width == 1376U && parameters.output_height == 576U,
            "scaled SL feature retains supersampled output dimensions");
        {
            StreamlineCreateExtentScope nested(&parameters, 0U, 0U);
            expect(parameters.width == 344U, "inactive nested override leaves creation untouched");
        }
    }
    expect(parameters.width == 688U && parameters.height == 288U,
        "SL shared parameters restored after feature creation");
    parameters.writes = 0;
    { StreamlineCreateExtentScope off(&parameters, 0U, 0U); }
    expect(parameters.writes == 0, "1x and unrelated evaluations do not write creation dimensions");
    parameters.missing_height = true;
    { StreamlineCreateExtentScope invalid(&parameters, 344U, 144U); }
    expect(parameters.writes == 0, "unreadable creation dimensions are not partially overridden");
}

void test_streamline_private_sr_viewport() {
    using namespace cheeky::foveated_dlss;
    struct Viewport {
        void* next{};
        std::uint32_t struct_type{1};
        std::uint32_t value{};
    };
    for (const auto id : {0U, 32U}) {
        Viewport host{nullptr, 1, id}, other{nullptr, 2, 77}, cropped{};
        const void* inputs[]{&other, &host};
        std::array<const void*, 2> redirected{};
        expect(prepare_streamline_sr_inputs(inputs, 2, host, cropped, redirected),
            "MSFS viewports route to private SR instances");
        expect(redirected[0] == &other && redirected[1] == &cropped &&
            inputs[1] == &host && host.value == id,
            "redirect only the viewport input, leaving host and other inputs intact");
        expect(cropped.value != host.value &&
            cropped.value != (host.value ^ 0x40000000U),
            "cropped constants do not collide with host or peripheral constants");
        // Model a runtime where a second write to the same frame/viewport fails.
        std::array<std::uint32_t, 3> written{};
        std::size_t used{};
        const auto submit = [&](std::uint32_t viewport) {
            for (std::size_t i{}; i < used; ++i) if (written[i] == viewport) return false;
            written[used++] = viewport;
            return true;
        };
        expect(submit(host.value) && !submit(host.value),
            "same-frame host constants cannot be overwritten");
        expect(submit(cropped.value), "cropped constants can be submitted independently");
        expect(static_cast<const Viewport*>(redirected[1])->value == written[1],
            "evaluation consumes the viewport that received cropped constants");
        Viewport mismatch{nullptr, 1, id + 1U};
        const void* mismatched[]{&mismatch};
        expect(!prepare_streamline_sr_inputs(mismatched, 1, host, cropped, redirected),
            "stale viewport cache is rejected before modifying Streamline state");
        const void* duplicate[]{&host, &host};
        expect(!prepare_streamline_sr_inputs(duplicate, 2, host, cropped, redirected),
            "ambiguous viewport inputs are rejected");
    }
}

void test_dlss_nr_stable_crop_and_history() {
    using namespace cheeky::foveated_dlss;
    // Sweep every pixel, including both edges and a non-aligned capacity.
    for (const auto extent : {400U, 403U, 999U, 1003U}) {
        const auto expected = (std::min)(1003U, (extent + 7U) / 8U * 8U);
        for (unsigned position = 0U; position <= 1003U - extent; ++position) {
            const auto axis = dlss_nr_aligned_axis(position, extent, 1003U);
            expect(axis.extent == expected, "NR extent stays constant throughout gaze sweep");
            expect(axis.base + axis.extent <= 1003U, "NR stays in bounds at image edges");
        }
    }
    DlssNrHistory previous{80U, 160U, 400U, 240U, 2000U, 1200U, 200U, 120U, 2.0F, -4.0F};
    auto current = previous;
    current.x += 8U;
    current.y -= 8U;
    float x{}, y{};
    expect(dlss_nr_motion_offset(previous, current, x, y), "small NR crop move preserves history");
    expect_near(x, 8.0F / 400.0F, 0.0001F, "NR origin motion uses region UVs");
    expect_near(y, -8.0F / 240.0F, 0.0001F, "NR origin motion is independent of signed vector scale");
    // Static scene point: current-local + corrected MV = previous-local,
    // including a half-resolution NR working texture.
    expect_near((100.0F - 8.0F) * 0.5F + x * current.working_width,
        100.0F * 0.5F, 0.0001F, "NR reprojects overlapping static pixels at working scale");
    expect(dlss_nr_motion_offset(current, current, x, y) && x == 0.0F && y == 0.0F,
        "stationary NR region needs no correction");
    current = previous;
    current.width += 8U;
    expect(!dlss_nr_motion_offset(previous, current, x, y), "NR dimension change resets history");
    current = previous;
    current.working_width += 8U;
    expect(!dlss_nr_motion_offset(previous, current, x, y), "NR working dimension change resets history");
    current = previous;
    current.output_width += 8U;
    expect(!dlss_nr_motion_offset(previous, current, x, y), "NR output dimension change resets history");
    current = previous;
    current.x += current.width;
    expect(!dlss_nr_motion_offset(previous, current, x, y), "nonoverlapping NR jump resets history");
    current = previous;
    current.scale_x *= 2.0F;
    expect(!dlss_nr_motion_offset(previous, current, x, y), "changed NR motion scale resets history");
    previous.scale_x = 0.0F;
    current = previous;
    current.x += 8U;
    expect(dlss_nr_motion_offset(previous, current, x, y), "zero NR motion scale still corrects crop motion");
    expect_near(x, 8.0F / 400.0F, 0.0001F, "zero scene motion does not suppress gaze displacement");
}

void test_dlss_nr_maps_right_eye_region_into_packed_output() {
    using namespace cheeky::foveated_dlss;
    const auto base = dlss_nr_resource_base(
        2544U, 928U, 5190U, 0U, false
    );
    expect(base.x == 7734U && base.y == 928U,
        "right-eye DLSS-NR region includes the packed output base");
    const auto isolated_eye = dlss_nr_resource_base(
        2544U, 928U, 0U, 0U, false
    );
    expect(isolated_eye.x == 2544U && isolated_eye.y == 928U,
        "uncropped isolated eye retains the NR crop offset");
}

void test_dlss_nr_transport_crop_fits_resource() {
    using namespace cheeky::foveated_dlss;
    // Transport copies only the NR region into a texture of this exact size.
    // Its original position in the eye image must not be applied a second time.
    constexpr std::uint32_t width = 2120U;
    constexpr std::uint32_t height = 1848U;
    const auto cropped = dlss_nr_resource_base(452U, 494U, 0U, 0U, true);
    expect(cropped.x == 0U && cropped.y == 0U,
        "pre-cropped transport color begins at the resource origin");
    expect(cropped.x + width <= width && cropped.y + height <= height,
        "NR region fits the transport texture without double-applying the crop");
}

void test_dlss_nr_reuses_live_sr_crop_center() {
    using namespace cheeky::foveated_dlss;
    Settings settings{};
    settings.nr_use_sr_foveation = true;
    settings.width = 0.5F;
    settings.height = 0.5F;
    settings.x_offset = -0.8F;
    settings.height_offset = -0.8F;
    const FoveationGeometry live_sr_crop{
        1000U, 600U, 1000U, 800U,
        2000U, 1200U, 2000U, 1600U,
    };
    const auto expected = foveation_offsets_from_geometry(
        live_sr_crop, 3000U, 2000U
    );
    const auto parameters = dlss_nr_foveation_parameters(
        settings, &live_sr_crop, 3000U, 2000U
    );
    expect_near(parameters.x_offset, expected.x, 0.0001F,
        "DLSS-NR follows the live SR horizontal center");
    expect_near(parameters.y_offset, expected.y, 0.0001F,
        "DLSS-NR follows the live SR vertical center");
}

void test_dlss_nr_independent_size_shares_sr_center() {
    using namespace cheeky::foveated_dlss;
    Settings settings{};
    settings.nr_use_sr_foveation = false;
    settings.width = 0.5F;
    settings.height = 0.6F;
    settings.height_offset = -0.25F;
    settings.nr_width = 0.7F;
    settings.nr_height = 0.3F;
    settings.nr_roundness = 0.4F;
    settings.nr_transition_width = 0.12F;
    for (const float eye_offset : {-0.3F, 0.3F}) {
        settings.x_offset = eye_offset;
        const auto nr = dlss_nr_foveation_parameters(settings, nullptr, 0U, 0U);
        expect_near(nr.width, 0.7F, 0.0001F, "NR retains independent width");
        expect_near(nr.height, 0.3F, 0.0001F, "NR retains independent height");
        expect_near(nr.roundness, 0.4F, 0.0001F, "NR retains independent roundness");
        expect_near(nr.transition_width, 0.12F, 0.0001F, "NR retains independent transition");
        expect_near(nr.x_offset * (1.F - nr.width), eye_offset * (1.F - settings.width),
            0.0001F, "different NR width preserves each SR eye center");
        expect_near(nr.y_offset * (1.F - nr.height), -0.1F,
            0.0001F, "different NR height preserves SR vertical center");
    }
    const FoveationGeometry live{900U, 300U, 1000U, 800U};
    const auto nr = dlss_nr_foveation_parameters(settings, &live, 3000U, 2000U);
    expect_near(nr.x_offset * (1.F - nr.width), 2800.F / 3000.F - 1.F,
        0.0001F, "independent NR follows live horizontal center");
    expect_near(nr.y_offset * (1.F - nr.height), -0.3F,
        0.0001F, "independent NR follows live vertical center");
    settings.nr_width = settings.nr_height = 1.F;
    const auto full = dlss_nr_foveation_parameters(settings, &live, 3000U, 2000U);
    expect(full.x_offset == 0.F && full.y_offset == 0.F,
        "full-frame NR uses zero offsets without division by zero");
}

void test_nr_only_center(bool openvr) {
    using namespace cheeky::foveated_dlss;
    reset_gaze_foveation();
    register_stereo_view(1901); register_stereo_view(1902);
    Settings settings{};
    settings.enabled = false;
    settings.nr_enabled = settings.nr_foveated = true;
    settings.width = settings.height = 0.4F;
    settings.nr_width = 0.6F; settings.nr_height = 0.3F;
    settings.nr_use_sr_foveation = false;
    settings.center_mode = FoveationCenterMode::openxr_gaze;
    settings.gaze_smoothing_ms = 0;
    settings.gaze_quantization_pixels = 1;
    CheekyGazeSnapshotV1 snapshot{};
    snapshot.abi_version = CHEEKY_GAZE_ABI_VERSION;
    snapshot.structure_size = sizeof(snapshot);
    snapshot.view_count = 2;
    snapshot.session_generation = 765;
    snapshot.swapchain_generation = 1;
    snapshot.status_flags = CHEEKY_GAZE_STATUS_MAPPING_READY | CHEEKY_GAZE_STATUS_SESSION_FOCUSED |
        CHEEKY_GAZE_STATUS_GAZE_VALID;
    if (openvr) snapshot.status_flags |= CHEEKY_GAZE_STATUS_OPENVR;
    const std::array<StereoSourceCrop, 2> source_crops{{{0, 0, 1, 1, 2400, 2000, true}, {0, 0, 1, 1, 2400, 2000, true}}};
    expect(publish_stereo_calibration(1901, 1902, stereo_view_generation(1901), stereo_view_generation(1902),
        5000, GetTickCount64(), nullptr, openvr ? 0 : snapshot.session_generation, false, false, &source_crops), "NR-only eye mapping publishes");
    for (unsigned eye = 0; eye < 2; ++eye) {
        auto& v = snapshot.views[eye];
        v.view_index = eye;
        v.flags = CHEEKY_GAZE_VIEW_RESOURCE_VALID | CHEEKY_GAZE_VIEW_FORWARD_VALID;
        v.image_rect_width = 2400; v.image_rect_height = 2000;
        v.resource_identity = 100 + eye; v.swapchain_identity = 200 + eye;
        v.forward_u = eye ? 0.45F : 0.55F; v.forward_v = 0.5F;
        v.center_u = eye ? 0.4F : 0.6F; v.center_v = 0.55F;
    }
    if (openvr) test_openvr_snapshot = &snapshot;
    FoveationCenter centers[2];
    const auto step = [&]() {
        LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
        snapshot.publication_qpc = now.QuadPart;
        ++snapshot.predicted_display_time;
        for (unsigned eye = 0; eye < 2; ++eye) {
            bool reset{};
            expect(calculate_coordinated_center(settings, 1901 + eye, nullptr, 1200, 1000, 2400, 2000,
                0, 0, centers[eye], reset, openvr ? nullptr : &snapshot), "NR-only placement resolves without SR");
        }
    };
    step(); step(); step();
    expect(gaze_diagnostics().using_gaze, "NR-only path updates live gaze diagnostics");
    for (unsigned eye = 0; eye < 2; ++eye) {
        expect_near(centers[eye].u, snapshot.views[eye].center_u, 0.002F, "NR-only uses correct eye gaze");
        const auto parameters = dlss_nr_foveation_parameters(settings, &centers[eye]);
        FoveationGeometry nr{};
        expect(calculate_foveation_geometry(parameters, 2400, 2000, 2400, 2000, 0, 0, nr), "NR geometry resolves");
        expect_near((nr.input_base_x + nr.input_width * 0.5F) / 2400.F, centers[eye].u, 0.002F,
            "Independent NR width preserves resolved center");
        expect_near(parameters.width, settings.nr_width, 0.0001F, "Independent NR size retained");
    }
    const float previous = centers[0].u;
    snapshot.views[0].center_u = 0.45F;
    step();
    expect(centers[0].u < previous - 0.1F, "NR-only region follows moving gaze");
    settings.width = settings.height = 1.F;
    step();
    expect_near(centers[0].u, 0.45F, 0.002F, "Full-frame SR size does not pin NR gaze to the middle");
    settings.width = settings.height = 0.4F;
    settings.enabled = true;
    step();
    CropGeometry sr{}; bool reset{};
    expect(calculate_coordinated_crop(settings, 1901, nullptr, 1200, 1000, 2400, 2000,
        0, 0, sr, reset, openvr ? nullptr : &snapshot), "SR placement resolves when enabled");
    expect_near(foveation_center_from_geometry(sr, 1200, 1000).u, centers[0].u, 0.002F,
        "SR and independent NR share center");
    settings.enabled = false;
    step();
    expect_near(centers[0].u, 0.45F, 0.002F, "Disabling SR does not interrupt NR gaze");
    settings.nr_use_sr_foveation = true;
    const auto linked = dlss_nr_foveation_parameters(settings, &centers[0]);
    expect_near(linked.width, settings.width, 0.0001F, "Link option changes size independently of SR enable");
    settings.center_mode = FoveationCenterMode::fixed;
    step();
    expect_near(centers[0].u, snapshot.views[0].forward_u, 0.002F, "NR-only fixed mode uses automatic alignment");
    snapshot.status_flags &= ~CHEEKY_GAZE_STATUS_GAZE_VALID;
    settings.center_mode = FoveationCenterMode::openxr_gaze;
    reset_gaze_foveation(); // No held sample: exercise unavailable-tracker fallback.
    step(); step(); step();
    expect(!gaze_diagnostics().using_gaze, "Unavailable gaze reports fallback in NR-only mode");
    expect_near(centers[0].u, snapshot.views[0].forward_u, 0.002F, "NR-only gaze fallback preserves alignment");
    settings.auto_stereo_alignment = false;
    settings.center_mode = FoveationCenterMode::fixed;
    step();
    expect(std::isfinite(centers[0].u), "NR-only manual placement resolves with SR disabled");
    test_openvr_snapshot = nullptr;
    unregister_stereo_view(1901); unregister_stereo_view(1902);
    clear_stereo_calibration(); reset_gaze_foveation();
}

void test_fg_sr_matching_size() {
    using namespace cheeky::foveated_dlss;
    const auto fallback=fg_sr_fallback_size(.55F,.45F,1308,1226,2616,2452);
    expect(std::lround(2616*fallback.first)==1438&&std::lround(2452*fallback.second)==1104,
        "FG fallback must match SR pixel rounding rather than the raw percentage");
    expect(std::lround(2616*.55F)==1439&&std::lround(2452*.45F)==1103,
        "Fixture reproduces the captured off-by-one fallback dimensions");
    FoveationGeometry crop{};crop.output_base_x=272;crop.output_base_y=437;
    crop.output_width=1438;crop.output_height=1104;
    for(unsigned i=0;i<12;++i) {
        fg_sr_begin_evaluation(8711);
        if(i%2)fg_sr_prepared(8711,crop,2616,2452,0,0);
        const auto prepared=fg_sr_prepared_for(8711,2616,2452);
        const auto width=prepared.valid?prepared.region_width:fallback.first;
        const auto height=prepared.valid?prepared.region_height:fallback.second;
        expect(std::lround(2616*width)==1438&&std::lround(2452*height)==1104,
            "Prepared/missing SR metadata must not change the 100-percent FG feature extent");
        expect(std::lround(2616*width*.5F)==719&&std::lround(2452*height*.5F)==552,
            "Prepared/missing SR metadata must not change the 50-percent FG feature extent");
    }
    fg_sr_begin_evaluation(8712);
    expect(!fg_sr_prepared_for(8711,2616,2452).valid,
        "Size fallback must not restore a stale prior-evaluation placement");
    const auto unknown=fg_sr_fallback_size(.55F,.45F,0,0,2616,2452);
    expect(unknown.first==.55F&&unknown.second==.45F,"Unknown render extent retains the existing fallback");
    std::cout<<"PASS FG matching-size fallback agrees with SR and preserves feature extents across missing metadata\n";
}

void test_manual_stereo_mapping() {
    using namespace cheeky::foveated_dlss;
    clear_stereo_calibration(); reset_gaze_foveation();
    register_stereo_view(5201); register_stereo_view(5202);
    Settings s{}; s.center_mode = FoveationCenterMode::openxr_gaze;
    s.width = s.height = .3F; s.gaze_smoothing_ms = 0; s.gaze_quantization_pixels = 1;
    CheekyGazeSnapshotV1 snapshot{};
    snapshot.abi_version = CHEEKY_GAZE_ABI_VERSION; snapshot.structure_size = sizeof(snapshot);
    snapshot.session_generation = 52; snapshot.swapchain_generation = 1; snapshot.view_count = 2;
    snapshot.status_flags = CHEEKY_GAZE_STATUS_MAPPING_READY | CHEEKY_GAZE_STATUS_SESSION_FOCUSED |
        CHEEKY_GAZE_STATUS_GAZE_VALID;
    for (unsigned eye = 0; eye < 2; ++eye) {
        auto& v = snapshot.views[eye]; v.view_index = eye;
        v.flags = CHEEKY_GAZE_VIEW_RESOURCE_VALID | CHEEKY_GAZE_VIEW_FORWARD_VALID |
            CHEEKY_GAZE_VIEW_ORIENTATION_VALID;
        v.resource_identity = 500 + eye; v.swapchain_identity = 600 + eye;
        v.image_rect_width = 2400; v.image_rect_height = 2000;
        v.center_u = eye ? .35F : .65F; v.center_v = .5F;
        v.forward_u = eye ? .45F : .55F; v.forward_v = .5F;
    }
    FoveationCenter centers[2]{};
    auto frame = [&] {
        LARGE_INTEGER now{}; QueryPerformanceCounter(&now); snapshot.publication_qpc = now.QuadPart;
        ++snapshot.predicted_display_time;
        for (unsigned eye = 0; eye < 2; ++eye) {
            bool reset{};
            expect(calculate_coordinated_center(s, 5201 + eye, nullptr, 1200, 1000, 2400, 2000,
                0, 0, centers[eye], reset, &snapshot), "Manual mapping coordinator evaluates");
        }
    };
    frame(); frame(); frame();
    expect(!gaze_diagnostics().using_gaze, "Matching dimensions alone must not enable gaze by default");
    const auto saved_settings = configured_settings();
    s.manual_stereo_mapping = true; update_settings(s); frame(); frame(); frame();
    expect(gaze_diagnostics().using_gaze && gaze_diagnostics().views[0].layout_mapping,
        "Explicit manual mapping activates the diagnosed fallback");
    expect_near(centers[0].u, .65F, .002F, "Left-first manual mapping uses left gaze");
    // MSFS evaluates a desktop view between the two VR views. Previously it
    // evicted an eye on every frame, reversing the roles at the next frame.
    register_stereo_view(5299);
    note_stereo_view_geometry(5201, 1200, 1000, 2400, 2000, {});
    note_stereo_view_geometry(5202, 1200, 1000, 2400, 2000, {});
    note_stereo_view_geometry(5299, 2560, 1440, 2560, 1440, {});
    for (unsigned cycle = 0; cycle < 12; ++cycle) {
        (void)settings_for_view(s, 5299);
        frame();
        expect(gaze_diagnostics().views[0].resource_mapped &&
            gaze_diagnostics().views[1].resource_mapped,
            "Interleaved desktop DLSS must not invalidate either manual eye mapping");
        expect_near(centers[0].u, .65F, .002F, "Desktop evaluation preserves the left center");
        expect_near(centers[1].u, .35F, .002F, "Desktop evaluation preserves the right center");
        expect(!stereo_eye_assignment(5299).assigned, "Desktop view is excluded from the manual pair");
    }
    unregister_stereo_view(5299);
    s.manual_stereo_right_first = true; update_settings(s); frame(); frame(); frame();
    expect_near(centers[0].u, .35F, .002F, "Right-first manual mapping swaps gaze");
    expect_near(centers[1].u, .65F, .002F, "Right-first maps the other eye independently");
    ++snapshot.session_generation; frame();
    expect(!gaze_diagnostics().using_gaze, "New session must reacquire manual mapping");
    frame(); frame();
    snapshot.status_flags |= CHEEKY_GAZE_STATUS_LIBOVR; frame();
    expect(!gaze_diagnostics().using_gaze, "Backend change must reacquire manual mapping");
    frame(); frame();
    s.manual_stereo_mapping = false; update_settings(s); frame();
    expect(!gaze_diagnostics().using_gaze, "Disabling manual mapping discards held gaze immediately");
    s.manual_stereo_mapping = true; update_settings(s); snapshot.views[1].swapchain_identity = 0; frame(); frame();
    expect(!gaze_diagnostics().using_gaze, "Missing swapchain identity cannot establish manual mapping");
    snapshot.views[1].swapchain_identity = 601;
    const std::array<StereoSourceCrop, 2> crops{{{0,0,1,1,2400,2000,true},{0,0,1,1,2400,2000,true}}};
    expect(publish_stereo_calibration(5201, 5202, stereo_view_generation(5201), stereo_view_generation(5202),
        5200, GetTickCount64(), nullptr, snapshot.session_generation - 1, false, false, &crops),
        "Foreign session proof fixture publishes");
    frame(); frame(); frame();
    expect(!gaze_diagnostics().using_gaze, "Manual opt-in cannot reuse foreign-session calibration");
    unregister_stereo_view(5201); unregister_stereo_view(5202);
    clear_stereo_calibration(); reset_gaze_foveation();
    update_settings(saved_settings);
}

void test_packed_alignment_coordinator(bool openvr = false) {
    using namespace cheeky::foveated_dlss;
    reset_gaze_foveation();
    register_stereo_view(951U); register_stereo_view(952U);
    Settings settings{};
    settings.center_mode = FoveationCenterMode::fixed;
    settings.width = settings.height = 0.4F;
    settings.gaze_smoothing_ms = 0.F;
    CheekyGazeSnapshotV1 snapshot{};
    snapshot.abi_version = CHEEKY_GAZE_ABI_VERSION;
    snapshot.structure_size = sizeof(snapshot);
    snapshot.view_count = 2U;
    snapshot.swapchain_generation = 1U;
    snapshot.session_generation = 987U;
    snapshot.status_flags = CHEEKY_GAZE_STATUS_MAPPING_READY | CHEEKY_GAZE_STATUS_SESSION_FOCUSED;
    if (openvr) snapshot.status_flags |= CHEEKY_GAZE_STATUS_OPENVR;
    if (openvr) test_openvr_snapshot=&snapshot;
    for (unsigned i = 0; i < 2; ++i) {
        auto& eye = snapshot.views[i];
        eye.view_index = i;
        eye.flags = CHEEKY_GAZE_VIEW_RESOURCE_VALID | CHEEKY_GAZE_VIEW_FORWARD_VALID;
        eye.image_rect_x = i * 3024;
        eye.image_rect_width = 3024U; eye.image_rect_height = 2836U;
        eye.resource_identity = 0x2AC4ED30820ULL + i * 0xC0ULL;
        eye.swapchain_identity = 100U + i;
        eye.forward_u = i == 0 ? 0.62F : 0.38F;
        eye.forward_v = 0.5F;
        eye.center_u = i == 0 ? 0.72F : 0.28F;
        eye.center_v = 0.6F;
    }
    CropGeometry crops[2]{};
    const auto frame = [&]() {
        LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
        snapshot.publication_qpc = now.QuadPart;
        ++snapshot.predicted_display_time;
        for (unsigned i = 0; i < 2; ++i) {
            bool reset{};
            expect(calculate_coordinated_crop(settings, 951U + i, nullptr,
                1512U, 1418U, 3024U, 2836U, 0U, 0U, crops[i], reset, openvr ? nullptr : &snapshot),
                "split packed bridge produces coordinated crop without matching resource or camera");
        }
    };
    frame(); frame(); frame();
    auto diagnostics = gaze_diagnostics();
    for (unsigned i = 0; i < 2; ++i) {
        expect(diagnostics.views[i].resource_mapped && diagnostics.views[i].packed_stereo_mapping,
            "screenshot split-texture layout stabilizes through packed mapping");
        expect(diagnostics.views[i].alignment_source == (openvr ? 3U : 2U),
            "fixed mode aligns through OpenXR without eye tracking support");
        const float actual = (crops[i].input_base_x + crops[i].input_width * 0.5F) / 1512.F;
        expect_near(actual, snapshot.views[i].forward_u, 0.001F, "each eye uses its own forward center");
    }
    settings.aligned_height_offset = -0.2F;
    frame();
    for (const auto& crop : crops) {
        expect_near((crop.input_base_y + crop.input_height * 0.5F) / 1418.F, 0.4F, 0.001F,
            "fixed automatic placement accepts upward user height bias");
    }
    settings.height = 0.6F;
    frame();
    expect_near((crops[0].input_base_y + crops[0].input_height * 0.5F) / 1418.F, 0.4F, 0.001F,
        "height bias keeps its screen position when fovea height changes");
    settings.height = 0.4F;
    settings.center_mode = FoveationCenterMode::openxr_gaze;
    settings.gaze_fallback_fixed_offset = -0.2F;
    frame();
    expect(gaze_diagnostics().alignment_source == (openvr ? 3U : 2U) && !gaze_diagnostics().using_gaze,
        "gaze mode uses automatic fixed fallback when tracker is unavailable");
    // NR can push a frame beyond the gaze freshness budget. Fixed optical
    // alignment must survive that delay and menu focus transitions, even when
    // the stale publication still claims a valid gaze sample.
    const auto stable_left = crops[0], stable_right = crops[1];
    settings.x_offset = 0.6F;
    settings.height_offset = -0.45F;
    LARGE_INTEGER frequency{}; QueryPerformanceFrequency(&frequency);
    for (const auto mode : {FoveationCenterMode::fixed, FoveationCenterMode::openxr_gaze}) {
        settings.center_mode = mode;
        for (unsigned cycle = 0; cycle < 12; ++cycle) {
            const auto saved_flags = snapshot.status_flags;
            snapshot.status_flags |= CHEEKY_GAZE_STATUS_GAZE_VALID;
            if (cycle % 2) snapshot.status_flags &= ~CHEEKY_GAZE_STATUS_SESSION_FOCUSED;
            LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
            snapshot.publication_qpc = now.QuadPart - frequency.QuadPart;
            for (unsigned i = 0; i < 2; ++i) {
                bool reset{};
                FoveationCenter center{};
                expect(calculate_coordinated_crop(settings, 951U + i, nullptr,
                    1512U, 1418U, 3024U, 2836U, 0U, 0U, crops[i], reset,
                    openvr ? nullptr : &snapshot, &center), "delayed NR frame resolves a center");
                const auto& stable = i ? stable_right : stable_left;
                expect(crops[i].input_base_x == stable.input_base_x &&
                    crops[i].input_base_y == stable.input_base_y && !reset,
                    "delayed or unfocused frame must not jump to manual offsets or reset history");
                expect_near(center.u, snapshot.views[i].forward_u, 0.001F,
                    "NR receives stable optical alignment on delayed frames");
            }
            expect(!gaze_diagnostics().using_gaze, "stale publication cannot activate live gaze");
            snapshot.status_flags = saved_flags;
            frame();
        }
    }
    expect_near((crops[0].input_base_y + crops[0].input_height * 0.5F) / 1418.F, 0.4F, 0.004F,
        "gaze fallback uses the saved fallback height");
    snapshot.status_flags |= CHEEKY_GAZE_STATUS_GAZE_VALID;
    frame();
    expect(gaze_diagnostics().using_gaze, "valid gaze remains active with automatic alignment enabled");
    for (unsigned i = 0; i < 2; ++i) {
        const float actual = (crops[i].input_base_x + crops[i].input_width * 0.5F) / 1512.F;
        expect_near(actual, snapshot.views[i].center_u, 0.004F, "gaze center is not offset a second time");
        expect_near((crops[i].input_base_y + crops[i].input_height * 0.5F) / 1418.F,
            snapshot.views[i].center_v, 0.004F, "Fixed offsets leave valid gaze at the tracked height");
    }
    settings.center_mode = FoveationCenterMode::simulated_gaze;
    snapshot.status_flags |= CHEEKY_GAZE_STATUS_SIMULATED;
    frame();
    expect(gaze_diagnostics().using_gaze, "simulated gaze coexists with automatic alignment");
    settings.center_mode = FoveationCenterMode::fixed;
    settings.auto_stereo_alignment = false;
    frame();
    CropGeometry manual{};
    expect(calculate_crop(settings_for_view(settings, 951U), 1512U, 1418U, 3024U, 2836U, 0U, 0U, manual) &&
        crops[0].input_base_x == manual.input_base_x, "manual override retains configured placement");
    settings.auto_stereo_alignment = true;
    snapshot.views[1].image_rect_x = 0;
    frame();
    expect(gaze_diagnostics().alignment_source == 0U, "invalid packed layout falls back instead of using stale mapping");
    {
        snapshot.views[1].image_rect_x = 3024;
        snapshot.status_flags |= CHEEKY_GAZE_STATUS_AMBIGUOUS_RESOURCE;
        snapshot.status_flags &= ~CHEEKY_GAZE_STATUS_MAPPING_READY;
        settings.manual_stereo_right_first = true; // A manual eye order must not invert a measured eye.
        const auto a = stereo_view_generation(951), b = stereo_view_generation(952);
        const auto calibration_session = openvr ? 0ULL : snapshot.session_generation;
        const std::array<StereoSourceCrop, 2> source_crops{{{0, 0, 1, 1, 3024, 2836, true}, {0, 0, 1, 1, 3024, 2836, true}}};
        expect(publish_stereo_calibration(952, 951, b, a, 1000, GetTickCount64(), nullptr, calibration_session, false, false, &source_crops), "Marker calibration accepts swapped pair");
        frame(); frame(); frame();
        for (unsigned i = 0; i < 2; ++i) {
            const float actual = (crops[i].input_base_x + crops[i].input_width * 0.5F) / 1512.F;
            expect_near(actual, snapshot.views[1 - i].forward_u, 0.001F, "Crop follows calibrated eye despite previous packed/manual role");
        }
        expect(publish_stereo_calibration(951, 952, a, b, 1001, GetTickCount64(), nullptr, calibration_session, false, false, &source_crops), "Marker calibration accepts a later eye transition");
        frame(); frame(); frame();
        for (unsigned i = 0; i < 2; ++i)
            expect_near((crops[i].input_base_x + crops[i].input_width * 0.5F) / 1512.F,
                snapshot.views[i].forward_u, 0.001F, "Crop follows corrected mapping after the next transition");
        // Issue #22 has intermediate DLSS outputs and a larger array swapchain.
        // A verified marker pair must drive gaze despite resource ambiguity.
        settings.center_mode = FoveationCenterMode::openxr_gaze;
        settings.gaze_smoothing_ms = 0;
        snapshot.status_flags &= ~CHEEKY_GAZE_STATUS_SIMULATED;
        snapshot.status_flags |= CHEEKY_GAZE_STATUS_GAZE_VALID | CHEEKY_GAZE_STATUS_MAPPING_READY;
        for (unsigned i = 0; i < 2; ++i) {
            snapshot.views[i].image_rect_x = 0;
            snapshot.views[i].image_rect_width = 4992;
            snapshot.views[i].image_rect_height = 5024;
            snapshot.views[i].resource_identity = 0x12345;
            snapshot.views[i].array_index = i;
        }
        frame(); frame(); frame();
        expect(gaze_diagnostics().using_gaze && gaze_diagnostics().views[0].marker_mapping &&
                   gaze_diagnostics().views[1].marker_mapping,
               "Verified markers must route gaze to scaled array submissions");
        for (unsigned i = 0; i < 2; ++i)
            expect_near((crops[i].input_base_x + crops[i].input_width * 0.5F) / 1512.F,
                        snapshot.views[i].center_u, 0.004F, "Array gaze must use the calibrated eye's center");
        expect(publish_stereo_calibration(951, 952, a, b, 1002, GetTickCount64(), nullptr,
            calibration_session, true, false, &source_crops), "Verified vertical transform publishes with eye pair");
        snapshot.views[0].center_v = 0.25F; snapshot.views[1].center_v = 0.7F;
        frame(); frame(); frame();
        for (unsigned i = 0; i < 2; ++i)
            expect_near((crops[i].input_base_y + crops[i].input_height * 0.5F) / 1418.F,
                1.F - snapshot.views[i].center_v, 0.004F, "Flipped submissions map live gaze into DLSS coordinates");
        settings.center_mode = FoveationCenterMode::fixed;
        settings.aligned_height_offset = 0;
        snapshot.views[0].forward_v = 0.3F; snapshot.views[1].forward_v = 0.65F;
        frame();
        for (unsigned i = 0; i < 2; ++i)
            expect_near((crops[i].input_base_y + crops[i].input_height * 0.5F) / 1418.F,
                1.F - snapshot.views[i].forward_v, 0.004F, "Flipped submissions must invert automatic forward alignment");
        settings.center_mode = FoveationCenterMode::fixed;
        snapshot.status_flags &= ~CHEEKY_GAZE_STATUS_MAPPING_READY;
        clear_stereo_calibration();
        frame(); frame();
        expect(gaze_diagnostics().alignment_source == 0U, "Ambiguous images require a live marker calibration");
        expect(publish_stereo_calibration(951, 952, a, b, 1002, GetTickCount64(), nullptr, calibration_session + 1, false, false, &source_crops),
            "Foreign-session test calibration publishes");
        frame(); frame();
        expect(gaze_diagnostics().alignment_source == 0U, "A calibration from another XR session cannot route crop coordinates");
        clear_stereo_calibration();
    }
    unregister_stereo_view(951U); unregister_stereo_view(952U);
    test_openvr_snapshot=nullptr;
    reset_gaze_foveation();
}

void test_mono_gaze_coordinator() {
    using namespace cheeky::foveated_dlss;
    reset_gaze_foveation(); clear_stereo_calibration();
    constexpr std::uint64_t view = 19901, session = 19902;
    register_stereo_view(view);
    const auto generation = stereo_view_generation(view);
    const std::array<StereoSourceCrop, 2> source_crops{{{0, 0, 1, 1, 1000, 1000, true}, {0, 0, 1, 1, 1000, 1000, true}}};
    expect(!publish_stereo_calibration(view, view, generation, generation, 1, GetTickCount64(), nullptr, session),
        "Stereo publication must not silently accept duplicated source IDs");
    expect(publish_stereo_calibration(view, view, generation, generation, 1, GetTickCount64(), nullptr, session, false, true, &source_crops),
        "Explicitly verified shared-source calibration publishes");
    expect(stereo_eye_assignment(view).shared_source && !has_multiple_stereo_views(),
        "Shared mono identity must not invent a second stereo source");
    Settings settings{};
    settings.width = settings.height = .2F;
    settings.x_offset = .6F;
    settings.gaze_smoothing_ms = 0;
    settings.gaze_quantization_pixels = 1;
    settings.auto_stereo_alignment = true;
    settings.gaze_fallback_fixed_offset = -.3F;
    settings.aligned_height_offset = .2F;
    expect(settings_for_view(settings, view).x_offset == 0, "Mono fallback must not inherit a stereo horizontal offset");
    CheekyGazeSnapshotV1 snapshot{};
    snapshot.abi_version = CHEEKY_GAZE_ABI_VERSION; snapshot.structure_size = sizeof(snapshot);
    snapshot.session_generation = session; snapshot.swapchain_generation = 1;
    snapshot.view_count = 2;
    snapshot.status_flags = CHEEKY_GAZE_STATUS_MAPPING_READY | CHEEKY_GAZE_STATUS_SESSION_FOCUSED |
        CHEEKY_GAZE_STATUS_GAZE_VALID;
    for (unsigned i = 0; i < 2; ++i) {
        auto& eye = snapshot.views[i];
        eye.view_index = i;
        eye.flags = CHEEKY_GAZE_VIEW_RESOURCE_VALID | CHEEKY_GAZE_VIEW_FORWARD_VALID | CHEEKY_GAZE_VIEW_NEXT_JUMP_VALID;
        eye.resource_identity = 19000 + i; eye.swapchain_identity = 19100 + i;
        eye.image_rect_width = eye.image_rect_height = 1000;
        eye.center_u = i ? .6F : .2F; eye.center_v = i ? .5F : .3F;
        eye.forward_u = i ? .65F : .45F; eye.forward_v = i ? .5F : .3F;
        eye.next_jump_u = i ? .8F : .4F; eye.next_jump_v = i ? .4F : .2F;
    }
    CropGeometry crop{};
    FoveationCenter center{};
    bool reset{};
    const auto frame = [&] {
        LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
        snapshot.publication_qpc = now.QuadPart; ++snapshot.predicted_display_time;
        expect(calculate_coordinated_crop(settings, view, nullptr, 1000, 1000, 1000, 1000, 0, 0,
            crop, reset, &snapshot, &center), "Mono gaze resolves a crop");
    };
    for (const auto mode : {FoveationCenterMode::openxr_gaze, FoveationCenterMode::simulated_gaze}) {
        settings.center_mode = mode;
        if (mode == FoveationCenterMode::simulated_gaze) snapshot.status_flags |= CHEEKY_GAZE_STATUS_SIMULATED;
        settings.simulation_pattern = 2;
        frame(); frame(); frame();
        expect(gaze_diagnostics().using_gaze, "Cold mono supports real and simulated gaze without prior stereo");
        expect_near(center.u, .4F, .002F, "Mono gaze uses the binocular horizontal center");
        expect_near(center.v, .4F, .002F, "Mono gaze uses the binocular vertical center");
        for (const auto& eye : gaze_diagnostics().views)
            expect(eye.resource_mapped && eye.marker_mapping && eye.dlss_view_id == view,
                "Both headset eyes must report the same verified mono source");
        if (mode == FoveationCenterMode::simulated_gaze) {
            auto preview = settings;
            apply_gaze_previews(preview, view);
            expect(preview.next_jump_visible, "Mono simulation retains the next-jump preview");
        }
    }
    settings.preview_gaze_fallback = true;
    frame();
    expect(!reset && !gaze_diagnostics().using_gaze, "Preview selects the fallback while tracking stays active");
    expect_near(center.v, .25F, .002F, "The fallback offset raises the aligned center");
    const auto preview_crop = crop;
    auto preview_settings = settings;
    apply_gaze_previews(preview_settings, view);
    expect(preview_settings.alignment_border_enabled && !preview_settings.next_jump_visible,
        "Fallback preview shows the red border and hides the simulated jump target");
    settings.preview_gaze_fallback = false;
    frame();
    expect(!reset && gaze_diagnostics().using_gaze, "Turning off preview immediately resumes live gaze");
    expect_near(center.v, .4F, .002F, "Fixed and fallback offsets leave valid gaze aligned");
    snapshot.status_flags &= ~CHEEKY_GAZE_STATUS_GAZE_VALID;
    frame();
    expect(!reset && gaze_diagnostics().using_gaze, "A held blink preserves mono crop history");
    settings.gaze_hold_ms = 0.0F;
    Sleep(180);
    frame();
    expect(!reset && !gaze_diagnostics().using_gaze, "An extended dropout reaches the fallback and preserves mono crop history");
    expect(crop.input_base_x == preview_crop.input_base_x && crop.input_base_y == preview_crop.input_base_y,
        "Tracking loss uses exactly the previewed crop position");
    snapshot.status_flags |= CHEEKY_GAZE_STATUS_GAZE_VALID;
    frame();
    expect(!reset && gaze_diagnostics().using_gaze, "Gaze returning after the hold expires preserves mono crop history");
    expect(publish_stereo_calibration(view, view, generation, generation, 2, GetTickCount64(), nullptr, session, true, true, &source_crops),
        "Shared-source vertical transform publishes");
    frame(); frame();
    expect_near(center.v, .6F, .002F, "Mono gaze applies the verified vertical flip after averaging");
    settings.center_mode = FoveationCenterMode::fixed;
    frame();
    expect_near(center.u, .55F, .002F, "Mono fixed alignment uses the binocular forward center");
    expect_near(center.v, .7F, .002F, "Fixed mode applies its own height offset to the transformed center");
    constexpr std::uint64_t other_view = 19903;
    register_stereo_view(other_view);
    expect(publish_stereo_calibration(view, other_view, generation, stereo_view_generation(other_view),
        3, GetTickCount64(), nullptr, session, false, false, &source_crops), "Stereo proof replaces mono gaze mapping");
    settings.center_mode = FoveationCenterMode::simulated_gaze;
    frame(); frame(); frame();
    expect_near(center.u, .2F, .002F, "Returning to stereo restores the individual eye's horizontal gaze");
    expect_near(center.v, .3F, .002F, "Returning to stereo discards the shared flipped gaze history");
    expect(publish_stereo_calibration(view, view, generation, generation, 4, GetTickCount64(), nullptr, session, false, true, &source_crops),
        "New mono proof replaces stereo gaze mapping");
    frame(); frame(); frame();
    expect_near(center.u, .4F, .002F, "Returning to mono restores binocular gaze");
    invalidate_stereo_crop();
    frame();
    expect(!gaze_diagnostics().using_gaze, "Eye identity without verified crop geometry must reject gaze");
    auto cropped = source_crops;
    for (auto& eye : cropped) eye = {.1F, .2F, .8F, .6F, 1000, 1000, true};
    expect(publish_stereo_calibration(view, view, generation, generation, 5, GetTickCount64(), nullptr,
        session, false, true, &cropped), "Verified cropped mono geometry publishes");
    frame(); frame(); frame();
    expect_near(center.u, .42F, .002F, "Mono gaze maps the binocular center through the verified source crop");
    expect_near(center.v, .44F, .002F, "Mono gaze preserves the verified vertical crop offset and scale");
    cropped[1].valid = false;
    expect(publish_stereo_calibration(view, view, generation, generation, 6, GetTickCount64(), nullptr,
        session, false, true, &cropped), "Incomplete geometry fixture publishes eye identity only");
    frame();
    expect(!gaze_diagnostics().using_gaze, "Shared-source gaze requires verified geometry for both eyes");
    cropped = source_crops; cropped[0].source_width = 999;
    expect(publish_stereo_calibration(view, view, generation, generation, 7, GetTickCount64(), nullptr,
        session, false, true, &cropped), "Stale source dimensions fixture publishes");
    frame();
    expect(!gaze_diagnostics().using_gaze, "Changed source dimensions must reject stale gaze geometry");
    settings.center_mode = FoveationCenterMode::fixed;
    snapshot.session_generation++;
    frame(); frame();
    expect(gaze_diagnostics().alignment_source == 0, "Foreign-session mono proof cannot route alignment");
    unregister_stereo_view(view); register_stereo_view(view);
    expect(!stereo_eye_assignment(view).calibrated, "Mono source recreation invalidates shared mapping");
    unregister_stereo_view(view); unregister_stereo_view(other_view);
    reset_gaze_foveation(); clear_stereo_calibration();
}
void test_auto_alignment_history(bool openvr) {
    using namespace cheeky::foveated_dlss;
    reset_gaze_foveation();
    register_stereo_view(1903U); register_stereo_view(1904U);
    Settings settings{};
    settings.center_mode = FoveationCenterMode::fixed;
    settings.auto_stereo_alignment = true;
    settings.width = .55F; settings.height = .45F;
    settings.x_offset = settings.height_offset = 0.F;
    settings.aligned_height_offset = -.11F;
    CheekyGazeSnapshotV1 snapshot{};
    snapshot.abi_version = CHEEKY_GAZE_ABI_VERSION;
    snapshot.structure_size = sizeof(snapshot);
    snapshot.view_count = 2U;
    snapshot.session_generation = snapshot.swapchain_generation = 1U;
    snapshot.status_flags = CHEEKY_GAZE_STATUS_MAPPING_READY | CHEEKY_GAZE_STATUS_SESSION_FOCUSED;
    if (openvr) snapshot.status_flags |= CHEEKY_GAZE_STATUS_OPENVR;
    // Avoid half-pixel ties from the support report's odd crop dimensions.
    constexpr float forward_center = .5002F;
    for (unsigned eye = 0; eye < 2; ++eye) {
        auto& view = snapshot.views[eye];
        view.view_index = eye;
        view.flags = CHEEKY_GAZE_VIEW_RESOURCE_VALID | CHEEKY_GAZE_VIEW_FORWARD_VALID;
        view.resource_identity = 1903U + eye;
        view.image_rect_width = view.image_rect_height = 2928U;
        view.forward_u = view.forward_v = forward_center;
    }
    CropGeometry crops[2]{};
    bool resets[2]{};
    const auto frame = [&]() {
        ++snapshot.predicted_display_time;
        for (unsigned eye = 0; eye < 2; ++eye) {
            expect(calculate_coordinated_crop(settings, 1903U + eye, nullptr,
                1464U, 1464U, 2928U, 2928U, 0U, 0U, crops[eye], resets[eye],
                &snapshot, nullptr, 1903U + eye), "Fixed alignment history fixture resolves both eyes");
        }
    };
    frame(); frame(); frame();
    expect(gaze_diagnostics().alignment_source == (openvr ? 3U : 2U),
        "Fixed history regression exercises runtime alignment");
    const auto initial = crops[0];
    for (unsigned cycle = 0; cycle < 16; ++cycle) {
        for (unsigned eye = 0; eye < 2; ++eye) {
            const float delta = cycle % 2 == 0 ? (eye == 0 ? 1.F : -1.F) / 1464.F : 0.F;
            snapshot.views[eye].forward_u = snapshot.views[eye].forward_v = forward_center + delta;
        }
        frame();
        for (unsigned eye = 0; eye < 2; ++eye) {
            const int delta = cycle % 2 == 0 ? (eye == 0 ? 1 : -1) : 0;
            expect(crops[eye].input_base_x == initial.input_base_x + delta &&
                crops[eye].input_base_y == initial.input_base_y + delta,
                "Fixed alignment still follows one-pixel movement in both axes");
            expect(!resets[eye], "One-pixel automatic alignment fluctuations must preserve DLSS history");
        }
    }
    // A new mapping must reset even when its crop is numerically identical.
    ++snapshot.swapchain_generation;
    frame();
    expect(resets[0] && resets[1] && crops[0].input_base_x == initial.input_base_x &&
        crops[0].input_base_y == initial.input_base_y, "Fixed alignment remapping resets unchanged crop history");
    frame(); frame();
    expect(!resets[0] && !resets[1], "Stable fixed mapping does not repeatedly reset");
    for (auto& view : snapshot.views) view.flags &= ~CHEEKY_GAZE_VIEW_RESOURCE_VALID;
    frame();
    expect(resets[0] && resets[1], "Losing a fixed eye mapping invalidates history");
    for (auto& view : snapshot.views) view.flags |= CHEEKY_GAZE_VIEW_RESOURCE_VALID;
    frame(); frame(); frame();
    const auto before_jump = crops[0];
    for (auto& view : snapshot.views) view.forward_u += .15F;
    frame();
    expect(!resets[0] && !resets[1] && crops[0].input_base_x > before_jump.input_base_x,
        "Large automatic alignment jumps move the crop and preserve history");
    frame();
    expect(!resets[0] && !resets[1], "Stable alignment preserves history after a large move");
    settings.width = .5F;
    frame();
    expect(resets[0] && resets[1], "Fixed aligned crop resizing still resets history");
    frame();
    expect(!resets[0] && !resets[1], "History settles after aligned crop resizing");
    unregister_stereo_view(1903U); unregister_stereo_view(1904U);
    reset_gaze_foveation();
}

void test_auto_alignment() {
    using namespace cheeky::foveated_dlss;
    using namespace cheeky::gaze_math;
    Pose head{};
    const Pose left{{0.F, std::sin(0.1F), 0.F, std::cos(0.1F)}, {}};
    const Pose right{{0.F, -std::sin(0.1F), 0.F, std::cos(0.1F)}, {}};
    expect(stereo_forward_pose(left, right, head), "canted stereo has shared forward");
    expect_near(head.orientation.y, 0.F, 0.0001F, "opposite eye cants cancel");
    Pose negative_right = right;
    negative_right.orientation.y *= -1.F;
    negative_right.orientation.w *= -1.F;
    Pose same_head{};
    expect(stereo_forward_pose(left, negative_right, same_head), "quaternion hemisphere is handled");
    expect_near(same_head.orientation.y, 0.F, 0.0001F, "quaternion sign does not change forward");
    float u{}, v{}, right_u{};
    const Fov fov{-0.8F, 0.8F, 0.8F, -0.8F};
    expect(project_gaze_to_view(head, left, fov, u, v) &&
        project_gaze_to_view(head, right, fov, right_u, v), "shared forward projects into both canted eyes");
    expect_near(u + right_u, 1.F, 0.0001F, "canted eyes receive opposite horizontal centers");
    expect(std::abs(u - 0.5F) > 0.05F, "cant correction differs from individual optical axis");

    reset_gaze_foveation();
    Settings settings{};
    settings.center_mode = FoveationCenterMode::fixed;
    settings.auto_stereo_alignment = true;
    settings.width = settings.height = 0.5F;
    update_settings(settings);
    expect(current_settings().auto_stereo_alignment, "automatic alignment survives settings validation");
    register_stereo_view(901U); register_stereo_view(902U);
    (void)settings_for_view(settings, 902U); // Right-first evaluation must not change projection placement.
    CropGeometry crop{};
    bool reset{};
    const auto calculate = [&]() { return calculate_coordinated_crop(settings, 901U, nullptr,
        1000U, 1000U, 2000U, 2000U, 0U, 0U, crop, reset); };
    {
        ScopedGazeProjection scope(901U, {-0.8F, 1.2F, 1.2F, -0.8F, true});
        expect(calculate(), "automatic Streamline crop needs no XR layer");
        expect(crop.input_base_x == 150U && crop.input_base_y == 350U,
            "asymmetric projection aligns both axes");
        expect(gaze_diagnostics().alignment_source == 1U, "projection alignment is reported");
        settings.manual_stereo_right_first = true;
        expect(calculate() && crop.input_base_x == 150U && !reset,
            "manual eye order does not affect automatic alignment");
        {
            ScopedGazeProjection moved(901U, {-0.802F, 1.198F, 1.202F, -0.798F, true});
            expect(calculate() && crop.input_base_x == 151U && crop.input_base_y == 351U && !reset,
                "One-pixel camera-projection alignment movement preserves history");
        }
        expect(calculate() && crop.input_base_x == 150U && crop.input_base_y == 350U && !reset,
            "Returning camera-projection alignment by one pixel preserves history");
        settings.width = 0.3F;
        expect(calculate() && crop.input_base_x == 250U && reset,
            "resizing preserves center and resets changed crop history");
        expect(calculate() && !reset, "stable auto placement keeps history");
        settings.width = 0.9F;
        expect(calculate() && crop.input_base_x == 0U,
            "large crop stays within texture bounds");
    }
    expect(calculate() && gaze_diagnostics().alignment_source == 0U && !reset,
        "missing projection returns to manual fallback and preserves history");
    const auto fallback = crop;
    {
        ScopedGazeProjection wrong_view(902U, {-0.8F, 1.2F, 1.2F, -0.8F, true});
        expect(calculate() && crop.input_base_x == fallback.input_base_x &&
            gaze_diagnostics().alignment_source == 0U, "another view's projection is rejected");
    }
    expect(!projection_forward_center({0.F, 0.F, 0.F, 0.F, true}, u, v),
        "invalid frustum cannot activate auto alignment");
    unregister_stereo_view(901U); unregister_stereo_view(902U);
    update_settings(Settings{});
    reset_gaze_foveation();
    // The quad-wait checkbox must survive the runtime's settings store.
    Settings toggles; toggles.d3d12_quad_compose_wait = false;
    update_settings(toggles);
    expect(!configured_settings().d3d12_quad_compose_wait, "quad-wait toggle is stored");
    update_settings(Settings{});
}

[[nodiscard]] bool run_openxr_gaze_lookup() {
    using namespace cheeky::foveated_dlss;
    Settings settings{};
    settings.center_mode = FoveationCenterMode::openxr_gaze;
    CropGeometry crop{};
    bool reset_history{};
    return calculate_coordinated_crop(
        settings,
        1U,
        nullptr,
        1000U,
        1000U,
        2000U,
        2000U,
        0U,
        0U,
        crop,
        reset_history
    );
}

void test_openxr_layer_is_retained_while_snapshot_export_is_cached() {
    using namespace cheeky::foveated_dlss;
    constexpr wchar_t layer_name[] = L"CheekyOpenXRLayer.dll";

    reset_gaze_foveation();
    expect(GetModuleHandleW(layer_name) == nullptr,
        "OpenXR layer starts unloaded in the test process");
    expect(run_openxr_gaze_lookup(),
        "gaze lookup falls back while the OpenXR layer is absent");
    expect(!gaze_diagnostics().layer_present,
        "absent OpenXR layer is reported as unavailable");

    const auto first_loader_reference = LoadLibraryW(layer_name);
    expect(first_loader_reference != nullptr,
        "test loads the real OpenXR layer DLL");
    if (first_loader_reference == nullptr) return;

    const auto snapshot_export = reinterpret_cast<CheekyOpenXRGetGazeSnapshotFn>(
        GetProcAddress(first_loader_reference, "CheekyOpenXR_GetGazeSnapshot"));
    expect(snapshot_export != nullptr, "layer exports the versioned snapshot function");
    if (snapshot_export) {
        CheekyGazeSnapshotV1 snapshot{};
        snapshot.sequence = 123;
        expect(snapshot_export(2U, &snapshot, 320U) == 0U && snapshot.sequence == 123,
            "old ABI buffer is rejected without being overwritten");
        expect(snapshot_export(3U, &snapshot, 352U) == 0U && snapshot.sequence == 123,
            "previous projection ABI is rejected without overwriting its buffer");
        expect(snapshot_export(4U, &snapshot, sizeof(snapshot)) != 0U && snapshot.abi_version == 4U,
            "new layer and add-on agree on projection snapshot ABI");
    }

    expect(run_openxr_gaze_lookup(),
        "gaze lookup caches the OpenXR layer snapshot export");
    expect(gaze_diagnostics().layer_present,
        "resolved OpenXR layer export is reported as present");
    expect(FreeLibrary(first_loader_reference) != FALSE,
        "simulated OpenXR loader releases its first layer reference");
    expect(GetModuleHandleW(layer_name) != nullptr,
        "cached snapshot export retains the OpenXR layer DLL");
    expect(run_openxr_gaze_lookup(),
        "cached snapshot export remains callable between instances");

    const auto second_loader_reference = LoadLibraryW(layer_name);
    expect(second_loader_reference != nullptr,
        "simulated recreated OpenXR instance reloads the layer");
    if (second_loader_reference != nullptr) {
        expect(run_openxr_gaze_lookup(),
            "cached snapshot export remains callable after instance recreation");
        expect(FreeLibrary(second_loader_reference) != FALSE,
            "simulated OpenXR loader releases its recreated layer reference");
    }
    expect(GetModuleHandleW(layer_name) != nullptr,
        "add-on reference retains the layer after recreated instance teardown");

    reset_gaze_foveation();
    // quad_view_module() pins the layer for the process once it is found.
    expect(GetModuleHandleW(layer_name) != nullptr,
        "quad-view bridge keeps the discovered layer loaded after gaze shutdown");
}

}  // namespace

void test_gaze_camera_projection() {
    using namespace cheeky::foveated_dlss;
    const GazeProjection left{-1.2F, 0.8F, 1.F, -0.9F, true};
    const GazeProjection right{-0.8F, 1.2F, 1.F, -0.9F, true};
    expect(match_gaze_projection_eyes(left, {left, right}).count == 1U &&
        match_gaze_projection_eyes(left, {left, right}).index == 0U,
        "two distinct XR projections give a unique eye match");
    const auto ambiguous = match_gaze_projection_eyes(left, {left, left});
    GazeMappingPolicyState mapping{};
    expect(!update_gaze_mapping(mapping, ambiguous.count, ambiguous.index, 1, 1).stable &&
        !update_gaze_mapping(mapping, ambiguous.count, ambiguous.index, 1, 2).stable,
        "identical eye projections never establish a stable eye mapping");
    expect(match_gaze_projection_eyes(left, {left, {}}).count == 0,
        "missing other eye projection cannot establish uniqueness");
    // Independent off-center perspective matrix, with a near=0.1 far=100 range.
    std::array<float, 16> matrix{1,0,0,0, 0,2.F/1.9F,0,0,
        0.2F,-0.1F/1.9F,100.F/99.9F,1, 0,0,-10.F/99.9F,0};
    auto camera = gaze_projection_from_matrix(matrix.data());
    expect(gaze_projection_matches(camera, left) && !gaze_projection_matches(camera, right),
        "asymmetric projection uniquely identifies left eye independent of viewport number");
    matrix[8] = -0.2F;
    camera = gaze_projection_from_matrix(matrix.data());
    expect(gaze_projection_matches(camera, right) && !gaze_projection_matches(camera, left),
        "opposite off-center projection identifies right eye");
    matrix[8] *= -1; matrix[9] *= -1; matrix[10] *= -1; matrix[11] = -1;
    expect(gaze_projection_matches(gaze_projection_from_matrix(matrix.data()), right),
        "right-handed projection retains physical eye identity");
    matrix[10] = 0; matrix[14] = 0.1F;
    expect(gaze_projection_matches(gaze_projection_from_matrix(matrix.data()), right),
        "reversed infinite depth does not change eye identification");
    matrix[8] = 0;
    expect(!gaze_projection_matches(gaze_projection_from_matrix(matrix.data()), left) &&
        !gaze_projection_matches(gaze_projection_from_matrix(matrix.data()), right),
        "symmetric desktop projection cannot match asymmetric VR eyes");
    matrix[11] = 0; matrix[15] = 1;
    expect(!gaze_projection_from_matrix(matrix.data()).valid, "orthographic matrix rejected");
    matrix[0] = std::numeric_limits<float>::quiet_NaN();
    expect(!gaze_projection_from_matrix(matrix.data()).valid, "non-finite matrix rejected");
    GazeProjectionCache cache;
    cache.record(42, 7, 100, left); cache.record(1, 7, 101, right);
    expect(gaze_projection_matches(cache.find(42, 7, 102), left),
        "another viewport's constants do not overwrite the eye projection");
    expect(!cache.find(42, 8, 102).valid && !cache.find(42, 7, 201).valid,
        "wrong frame index and stale constants rejected");
    cache.record(42, 8, 202, {});
    expect(!cache.find(42, 8, 203).valid, "rejected constants invalidate previous projection");
    {
        ScopedGazeProjection scope(43, left);
        expect(active_gaze_projection.view == 43, "projection scoped to actual evaluated view");
        { ScopedGazeProjection nested(2, right); }
        expect(active_gaze_projection.view == 43, "nested scope restores outer camera");
    }
    expect(!active_gaze_projection.projection.valid, "camera does not leak into other evaluation paths");
}

void test_gaze_copy_routes() {
    using namespace cheeky::foveated_dlss;
    const GazeCopyRegion source{1, 0, 0, 0, 100, 80};
    const GazeCopyRegion intermediate{2, 0, 10, 20, 100, 80};
    const GazeCopyRegion left{3, 0, 0, 0, 100, 80};
    const GazeCopyRegion right{4, 0, 0, 0, 100, 80};
    GazeCopyGraph graph;
    expect(!graph.reaches(source, left, 100), "same dimensions alone do not map an eye");
    graph.record({source, intermediate}, 100);
    graph.record({intermediate, left}, 101);
    expect(graph.reaches(source, left, 102), "submitted two-hop copy translates regions");
    expect(!graph.reaches(source, right, 102), "copy route identifies only its destination eye");
    auto wrong_slice = left; wrong_slice.subresource = 1;
    expect(!graph.reaches(source, wrong_slice, 102), "copy mapping preserves subresource identity");
    graph.record({intermediate, right}, 103);
    expect(graph.reaches(source, left, 104) && graph.reaches(source, right, 104),
        "shared output exposes both matches so coordinator rejects ambiguity");
    graph.forget(intermediate.resource);
    expect(!graph.reaches(source, left, 104), "destroying intermediate invalidates route");
    graph.record({source, left}, 200);
    expect(!graph.reaches(source, left, 701), "old copy routes expire");
    graph.clear();
    graph.record({intermediate, left}, 800);
    graph.record({source, intermediate}, 801);
    expect(!graph.reaches(source, left, 802), "reversed copy order cannot establish provenance");
    graph.clear();
    auto scaled = left; scaled.width = 200;
    graph.record({source, scaled}, 900);
    expect(!graph.reaches(source, scaled, 900), "scaled copies are not treated as pixel translations");
}

int run_d3d12_composite_tests();
int run_eye_calibration_tests();
int run_crop_calibration_tests();
int run_crop_calibration12_tests();
int run_stereo_support_tests();
int run_stereo_support12_tests();
int run_mixed_api_calibration_tests();
int run_openxr_calibration_tests();
int run_openxr_input_tests();
int run_nr_processing_tests();

void test_openvr_geometry() {
    using namespace cheeky::foveated_dlss;
    expect(openvr_submit_slot("IVRCompositor_022")==5 && openvr_submit_slot("IVRCompositor_029")==6,
        "legacy and current compositor layouts use verified slots");
    expect(openvr_submit_slot("IVRCompositor_030")==0 && openvr_submit_slot(nullptr)==0,
        "unknown compositor ABI is rejected");
    float u{},v{};
    expect(openvr_ndc_center(0.5F,0.5F,u,v), "native gaze converts to texture coordinates");
    expect_near(u,0.75F,0.0001F,"NDC right maps right");
    expect_near(v,0.25F,0.0001F,"NDC up maps up");
    expect(!openvr_ndc_center(NAN,0,u,v),"nonfinite gaze is invalid");
    std::int32_t x{}; std::uint32_t width{};
    expect(openvr_bounds(0.5F,1.F,3024,x,width) && x==1512 && width==1512,"packed eye bounds become exact pixel rectangles");
    expect(!openvr_bounds(1.F,0.F,3024,x,width),"flipped submission bounds fail safely");
    expect(!openvr_bounds(0.1F,0.9F,11,x,width),"fractional pixel bounds fail safely");
    const float identity[3][4]{{1,0,0,0},{0,1,0,0},{0,0,1,0}};
    const float up[3]{0,0.5F,-1};
    expect(openvr_project_direction(identity,-1,1,-1,1,up,u,v),"synthetic gaze projects through OpenVR frustum");
    expect_near(v,0.25F,0.0001F,"raw OpenVR top/bottom sign is converted correctly");
    const float forward[3]{0,0,-1};
    expect(openvr_project_direction(identity,-0.8F,1.2F,-0.9F,1.1F,forward,u,v),"asymmetric alignment projects");
    expect_near(u,0.4F,0.0001F,"asymmetric horizontal center");
    expect_near(v,0.45F,0.0001F,"asymmetric vertical center");
    const float c=std::cos(0.2F),s=std::sin(0.2F);
    const float canted[3][4]{{c,0,s,0},{0,1,0,0},{-s,0,c,0}};
    expect(openvr_project_direction(canted,-1,1,-1,1,forward,u,v),"eye cant is included");
    expect_near(u,(1.F+std::tan(0.2F))*0.5F,0.0001F,"inverse eye rotation projects head forward");
    float ray[3]{};
    const double varjo_right_up[3]{0.2,0.1,1.0};
    expect(varjo_gaze_direction(varjo_right_up,ray) && ray[2]<0,"Varjo +Z forward gaze faces OpenVR forward");
    expect(openvr_project_direction(identity,-1,1,-1,1,ray,u,v),"Varjo gaze projects through OpenVR frustum");
    expect_near(u,0.6F,0.0001F,"Varjo gaze right maps right");
    expect_near(v,0.45F,0.0001F,"Varjo gaze up maps up");
    const double varjo_negative_z[3]{0.2,0.1,-1.0};
    expect(varjo_gaze_direction(varjo_negative_z,ray) && openvr_project_direction(identity,-1,1,-1,1,ray,u,v),
        "Varjo -Z forward gaze projects identically");
    expect_near(u,0.6F,0.0001F,"forward sign does not mirror horizontal gaze");
    const double varjo_invalid[3]{NAN,0,1};
    const double varjo_sideways[3]{1,0,0};
    expect(!varjo_gaze_direction(varjo_invalid,ray) && !varjo_gaze_direction(varjo_sideways,ray),
        "nonfinite or perpendicular Varjo gaze is invalid");
    const double combined[3]{}, left[3]{}, right[3]{};
    expect(varjo_select_forward(2,3,3,combined,left,right)==combined,"both Varjo eyes use the combined ray");
    expect(varjo_select_forward(2,0,3,combined,left,right)==right && varjo_select_forward(2,1,0,combined,left,right)==left,
        "one lost Varjo eye follows the remaining eye");
    expect(!varjo_select_forward(2,0,0,combined,left,right) && !varjo_select_forward(0,3,3,combined,left,right),
        "both eyes lost or tracker invalid drops the sample");
}

// Foveated NR moves its 8-pixel-aligned output region with gaze. BG3 (render
// 5216, output 7824) mapped a 1728-pixel region to 1152 or 1153 render pixels
// by position, and the DX11 transport re-created shared guide textures on every
// change until the system bugchecked. Guides are sized by scaled_capacity().
void test_transport_guide_capacity() {
    using namespace cheeky::foveated_dlss;
    const auto sweep = [](std::uint32_t extent, std::uint32_t source, std::uint32_t output) {
        const auto capacity = scaled_capacity(extent, source, output);
        std::uint32_t smallest = UINT32_MAX, largest = 0;
        for (std::uint32_t base = 0; base + extent <= output; ++base) {
            const auto range = scale_range(base, extent, source, output);
            smallest = (std::min)(smallest, range.extent);
            largest = (std::max)(largest, range.extent);
            if (range.extent > capacity || range.base + range.extent > source) return std::pair{smallest, UINT32_MAX};
        }
        return std::pair{smallest, largest};
    };
    const auto bg3 = sweep(1728, 5216, 7824);
    expect(bg3.first == 1152 && bg3.second == 1153, "BG3 NR guide extent varies by a pixel with position");
    expect(scaled_capacity(1728, 5216, 7824) == 1153, "BG3 NR guides allocate once at the largest extent");
    bool bounded = true;
    for (const auto [extent, source, output] : {std::array<std::uint32_t, 3>{1080, 3260, 4880},
            std::array<std::uint32_t, 3>{184, 100, 256}, std::array<std::uint32_t, 3>{128, 128, 256},
            std::array<std::uint32_t, 3>{256, 256, 256}, std::array<std::uint32_t, 3>{300, 1153, 721},
            std::array<std::uint32_t, 3>{1, 7, 13}})
        bounded = bounded && sweep(extent, source, output).second != UINT32_MAX &&
            scaled_capacity(extent, source, output) <= source;
    expect(bounded, "Guide capacity bounds every region position and stays within the source");
}

void test_libovr_geometry() {
    using namespace cheeky::foveated_dlss;
    int chain_a{}, chain_b{}, unknown{};
    const auto known = [&](libovr::SwapChain chain) { return chain == &chain_a || chain == &chain_b; };
    // Each layout in its own zeroed buffer, large enough for the other reading.
    alignas(8) unsigned char current_storage[sizeof(libovr::LayerEyeFov) * 2]{};
    alignas(8) unsigned char legacy_storage[sizeof(libovr::LayerEyeFov) * 2]{};
    libovr::LayerEyeFov current{};
    current.header.Type = libovr::layer_eye_fov;
    current.ColorTexture[0] = &chain_a; current.ColorTexture[1] = &chain_b;
    current.Viewport[0] = {0, 0, 1600, 1400}; current.Viewport[1] = {0, 0, 1600, 1400};
    current.Fov[0] = {1.2F, 1.1F, 1.3F, 0.9F}; current.Fov[1] = {1.2F, 1.1F, 0.9F, 1.3F};
    std::memcpy(current_storage, &current, sizeof(current));
    libovr::LegacyLayerEyeFov legacy{};
    legacy.header.Type = libovr::layer_eye_fov_depth;
    legacy.ColorTexture[0] = &chain_a;
    legacy.Viewport[0] = {0, 0, 1600, 1400}; legacy.Viewport[1] = {1600, 0, 1600, 1400};
    legacy.Fov[0] = legacy.Fov[1] = {1.F, 1.F, 1.F, 1.F};
    std::memcpy(legacy_storage, &legacy, sizeof(legacy));
    const void* current_list[]{nullptr, current_storage};
    const void* legacy_list[]{legacy_storage};
    auto p = parse_libovr_projection(current_list, 2, LibOVRLayout::current, known);
    expect(p.valid && p.chains[0] == &chain_a && p.chains[1] == &chain_b && p.candidates == 1,
        "SDK 1.25+ EyeFov layer is parsed after its reserved header bytes");
    expect_near(p.fovs[1].LeftTan, 0.9F, 0.0001F, "per-eye submitted FOV is kept");
    expect(!parse_libovr_projection(current_list, 2, LibOVRLayout::legacy, known).valid,
        "current layer read with the legacy header finds no observed swap chain");
    p = parse_libovr_projection(legacy_list, 1, LibOVRLayout::legacy, known);
    expect(p.valid && p.chains[0] == &chain_a && p.chains[1] == &chain_a && p.viewports[1].x == 1600,
        "legacy EyeFovDepth with one texture shares it between packed eye viewports");
    expect(!parse_libovr_projection(legacy_list, 1, LibOVRLayout::current, known).valid,
        "legacy layer read with the current header is rejected");
    current.ColorTexture[1] = &unknown;
    std::memcpy(current_storage, &current, sizeof(current));
    expect(!parse_libovr_projection(current_list, 2, LibOVRLayout::current, known).valid,
        "unobserved swap chains are never accepted");
    current.ColorTexture[1] = &chain_b;
    current.header.Flags = libovr::layer_flag_texture_origin_at_bottom_left;
    std::memcpy(current_storage, &current, sizeof(current));
    expect(!parse_libovr_projection(current_list, 2, LibOVRLayout::current, known).valid,
        "bottom-left texture origin is rejected");
    const auto raw = libovr_raw_projection({1.F, 1.F, 1.F, 1.F});
    float identity[3][4]{};
    eye_rotation_matrix({0, 0, 0, 1}, identity);
    pvr::EyeTrackingInfo info{};
    float ray[3]{};
    expect(!pvr_combined_gaze_ray(info, ray), "PVR sample time zero means no valid gaze");
    for (const double time : {-1.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
        info.TimeInSeconds = time;
        expect(!pvr_combined_gaze_ray(info, ray), "invalid PVR timestamps cannot bypass stall detection");
    }
    info.TimeInSeconds = 1;
    info.GazeTan[0].x = 20; info.GazeTan[1].x = -20;
    expect(!pvr_combined_gaze_ray(info, ray), "invalid eyes cannot cancel into a valid averaged gaze");
    info.TimeInSeconds = 12.5;
    info.GazeTan[0] = {0.1F, 0.2F}; info.GazeTan[1] = {0.3F, 0.2F};
    float u{}, v{};
    expect(pvr_combined_gaze_ray(info, ray) && openvr_project_direction(identity, raw.left, raw.right, raw.top,
        raw.bottom, ray, u, v), "combined PVR gaze projects through the submitted LibOVR FOV");
    expect_near(u, 0.6F, 0.0001F, "PVR positive x tangent looks right");
    expect_near(v, 0.4F, 0.0001F, "PVR positive y tangent looks up");
    info.GazeTan[0].y = info.GazeTan[1].y = -0.2F;
    expect(pvr_combined_gaze_ray(info, ray) && openvr_project_direction(identity, raw.left, raw.right, raw.top,
        raw.bottom, ray, u, v), "downward PVR gaze projects");
    expect_near(v, 0.6F, 0.0001F, "PVR negative y tangent looks down");
    info.GazeTan[1].x = NAN;
    expect(!pvr_combined_gaze_ray(info, ray), "nonfinite PVR gaze is invalid");
    float canted[3][4]{};
    eye_rotation_matrix({0, std::sin(0.1F), 0, std::cos(0.1F)}, canted);
    const float forward[3]{0, 0, -1};
    expect(openvr_project_direction(canted, raw.left, raw.right, raw.top, raw.bottom, forward, u, v),
        "eye rotation projects head forward");
    expect_near(u, (1.F + std::tan(0.2F)) * 0.5F, 0.0001F, "eye rotation uses the OpenVR eye-to-head convention");
    // Submitted render poses: symmetric cant about a turned head. Only the
    // eyes' rotation relative to their shared forward may move the center.
    const auto yaw = [](float angle) { return libovr::Quatf{0, std::sin(angle * .5F), 0, std::cos(angle * .5F)}; };
    const auto compose = [](libovr::Quatf a, libovr::Quatf b) {
        return libovr::Quatf{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
    };
    const libovr::Quatf pitch{std::sin(0.3F), 0, 0, std::cos(0.3F)};
    const auto head = compose(yaw(0.7F), pitch);
    std::array<libovr::Posef, 2> poses{};
    poses[0].Orientation = compose(head, yaw(0.1F));
    poses[1].Orientation = compose(head, yaw(-0.1F));
    float rotations[2][3][4]{};
    expect(libovr_eye_rotations(poses, rotations), "canted submitted eye poses resolve");
    expect(openvr_project_direction(rotations[0], raw.left, raw.right, raw.top, raw.bottom, forward, u, v),
        "left eye projects head forward");
    expect_near(u, (1.F + std::tan(0.1F)) * 0.5F, 0.0001F, "left cant relative to the shared forward");
    expect_near(v, 0.5F, 0.0001F, "head pitch does not move alignment");
    expect(openvr_project_direction(rotations[1], raw.left, raw.right, raw.top, raw.bottom, forward, u, v),
        "right eye projects head forward");
    expect_near(u, (1.F - std::tan(0.1F)) * 0.5F, 0.0001F, "right cant relative to the shared forward");
    poses[1].Orientation = poses[0].Orientation;
    expect(libovr_eye_rotations(poses, rotations) &&
        openvr_project_direction(rotations[1], raw.left, raw.right, raw.top, raw.bottom, forward, u, v),
        "parallel submitted eye poses resolve");
    expect_near(u, 0.5F, 0.0001F, "parallel projection has no eye rotation");
    expect(!libovr_eye_rotations({}, rotations), "missing render poses fall back to identity");
    expect(openvr_project_direction(rotations[0], raw.left, raw.right, raw.top, raw.bottom, forward, u, v) &&
        std::abs(u - 0.5F) < 0.0001F, "fallback rotation is identity");
}

// LibOVR snapshots use the session-generation calibration route (unlike
// OpenVR's session 0) and report their own alignment source.
void test_libovr_coordinator() {
    using namespace cheeky::foveated_dlss;
    reset_gaze_foveation();
    register_stereo_view(1911); register_stereo_view(1912);
    Settings settings{};
    settings.width = settings.height = 0.4F;
    settings.center_mode = FoveationCenterMode::openxr_gaze;
    settings.gaze_smoothing_ms = 0;
    settings.gaze_quantization_pixels = 1;
    CheekyGazeSnapshotV1 snapshot{};
    snapshot.abi_version = CHEEKY_GAZE_ABI_VERSION;
    snapshot.structure_size = sizeof(snapshot);
    snapshot.view_count = 2;
    snapshot.session_generation = 0x4000000000000001ULL;
    snapshot.swapchain_generation = 1;
    snapshot.status_flags = CHEEKY_GAZE_STATUS_LAYER_ACTIVE | CHEEKY_GAZE_STATUS_LIBOVR |
        CHEEKY_GAZE_STATUS_MAPPING_READY | CHEEKY_GAZE_STATUS_SESSION_FOCUSED | CHEEKY_GAZE_STATUS_GAZE_VALID;
    const std::array<StereoSourceCrop, 2> source_crops{{{0, 0, 1, 1, 2400, 2000, true}, {0, 0, 1, 1, 2400, 2000, true}}};
    expect(publish_stereo_calibration(1911, 1912, stereo_view_generation(1911), stereo_view_generation(1912),
        5000, GetTickCount64(), nullptr, snapshot.session_generation, false, false, &source_crops),
        "LibOVR eye mapping publishes");
    for (unsigned eye = 0; eye < 2; ++eye) {
        auto& view = snapshot.views[eye];
        view.structure_size = sizeof(view);
        view.view_index = eye;
        view.flags = CHEEKY_GAZE_VIEW_RESOURCE_VALID | CHEEKY_GAZE_VIEW_FORWARD_VALID | CHEEKY_GAZE_VIEW_FOV_VALID |
            CHEEKY_GAZE_VIEW_ORIENTATION_VALID;
        view.image_rect_width = 2400; view.image_rect_height = 2000;
        view.resource_identity = 300 + eye; view.swapchain_identity = 400 + eye;
        view.forward_u = eye ? 0.46F : 0.54F; view.forward_v = 0.5F;
        view.center_u = eye ? 0.35F : 0.65F; view.center_v = 0.6F;
    }
    test_libovr_snapshot = &snapshot;
    FoveationCenter centers[2];
    const auto step = [&] {
        LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
        snapshot.publication_qpc = static_cast<std::uint64_t>(now.QuadPart);
        ++snapshot.predicted_display_time;
        for (unsigned eye = 0; eye < 2; ++eye) {
            bool reset{};
            expect(calculate_coordinated_center(settings, 1911 + eye, nullptr, 1200, 1000, 2400, 2000,
                0, 0, centers[eye], reset), "LibOVR placement resolves from the runtime adapter");
        }
    };
    step(); step(); step();
    expect(gaze_diagnostics().using_gaze, "LibOVR gaze drives foveation");
    for (unsigned eye = 0; eye < 2; ++eye)
        expect_near(centers[eye].u, snapshot.views[eye].center_u, 0.002F, "LibOVR gaze follows the mapped eye");
    settings.center_mode = FoveationCenterMode::fixed;
    settings.auto_stereo_alignment = true;
    step();
    expect(gaze_diagnostics().alignment_source == 4U, "LibOVR forward alignment is reported as LibOVR");
    expect_near(centers[1].u, snapshot.views[1].forward_u, 0.002F, "fixed placement uses LibOVR alignment");
    // OpenVR calibrations use session 0; they must not map a LibOVR session.
    clear_stereo_calibration(); reset_gaze_foveation();
    expect(publish_stereo_calibration(1911, 1912, stereo_view_generation(1911), stereo_view_generation(1912),
        5000, GetTickCount64(), nullptr, 0, false, false, &source_crops), "OpenVR-style mapping publishes");
    settings.center_mode = FoveationCenterMode::openxr_gaze;
    step(); step(); step();
    expect(!gaze_diagnostics().using_gaze, "a calibration from another backend cannot map LibOVR gaze");
    auto openvr = snapshot;
    openvr.status_flags &= ~CHEEKY_GAZE_STATUS_LIBOVR;
    openvr.status_flags |= CHEEKY_GAZE_STATUS_OPENVR;
    openvr.session_generation = 0x8000000000000001ULL;
    test_openvr_snapshot = &openvr;
    for (unsigned i = 0; i < 6; ++i) {
        LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
        openvr.publication_qpc = now.QuadPart;
        ++openvr.predicted_display_time;
        step(); // LibOVR publishes later, but only OpenVR owns this calibration.
        expect((gaze_diagnostics().status_flags & CHEEKY_GAZE_STATUS_OPENVR) != 0,
            "newer unmapped LibOVR must not steal calibrated OpenVR placement");
    }
    expect(gaze_diagnostics().using_gaze, "mixed-runtime placement keeps working OpenVR gaze");
    test_openvr_snapshot = nullptr;
    test_libovr_snapshot = nullptr;
    unregister_stereo_view(1911); unregister_stereo_view(1912);
    clear_stereo_calibration(); reset_gaze_foveation();
}

void test_native_gaze_selection() {
    using namespace cheeky::foveated_dlss;
    CheekyGazeSnapshotV1 sample{};
    sample.abi_version = CHEEKY_GAZE_ABI_VERSION; sample.structure_size = sizeof(sample);
    sample.session_generation = 17; sample.publication_qpc = 999; sample.view_count = 2;
    sample.status_flags = CHEEKY_GAZE_STATUS_LIBOVR | CHEEKY_GAZE_STATUS_SESSION_FOCUSED |
        CHEEKY_GAZE_STATUS_MAPPING_READY | CHEEKY_GAZE_STATUS_GAZE_VALID;
    sample.views[0].resource_identity = 99; sample.views[0].flags = CHEEKY_GAZE_VIEW_RESOURCE_VALID;
    const auto quality = [&](const CheekyGazeSnapshotV1& value, std::uint64_t resource = 99) {
        return native_gaze_quality(value, resource, {}, 1000, 1000, true);
    };
    const auto good = quality(sample);
    auto other = sample; other.publication_qpc = 1000;
    expect(quality(other) == good, "publication order cannot alternate equally usable native sources");
    other.status_flags &= ~CHEEKY_GAZE_STATUS_GAZE_VALID;
    expect(quality(other) < good, "missing gaze loses to valid gaze with the same mapping");
    other = sample; other.status_flags &= ~CHEEKY_GAZE_STATUS_MAPPING_READY;
    expect(quality(other) < good, "unready mapping cannot replace a usable source");
    other = sample; other.views[0].resource_identity = 100;
    expect(quality(other) < good, "exact resource evidence wins over an unrelated newer source");
    other = sample; other.publication_qpc = 949;
    expect(quality(other) == 0, "stale native publication is unusable");
    other.publication_qpc = 1001;
    expect(quality(other) == 0, "future publication is unusable");
    other = sample; other.status_flags &= ~CHEEKY_GAZE_STATUS_SESSION_FOCUSED;
    expect(quality(other) == 0, "unfocused runtime loses selection");
    StereoEyeAssignment assignment{}; assignment.calibrated = true; assignment.calibration_session = 17;
    expect(native_gaze_quality(sample, 0, assignment, 1000, 1000, true) == good,
        "calibration can map a transferred image without an exact resource match");
    assignment.calibration_session = 18;
    expect(native_gaze_quality(sample, 0, assignment, 1000, 1000, true) < good,
        "another session's calibration does not improve selection");
}

void test_libovr_calibration_ownership() {
    using namespace cheeky::foveated_dlss;
    for (const auto owner : {EyeCalibrationBackend::openvr, EyeCalibrationBackend::openxr}) {
        eye_calibration_stop(); eye_calibration_enable(true); eye_calibration_reset_stats();
        eye_calibration_frame(owner, owner == EyeCalibrationBackend::openvr ? 0 : 101, 11);
        const auto before = eye_calibration_stats();
        expect(!eye_calibration_frame(EyeCalibrationBackend::libovr, 202, 11),
            "LibOVR cannot steal an active existing backend's calibration");
        eye_calibration_unsupported_submit(EyeCalibrationBackend::libovr, 202);
        eye_calibration_destroy_session(202);
        const auto after = eye_calibration_stats();
        expect(after.backend == owner && after.frames == before.frames && !after.unsupported_submission,
            "foreign LibOVR frames, unsupported submissions and teardown leave the owner intact");
    }
    eye_calibration_destroy_session(101);
    eye_calibration_frame(EyeCalibrationBackend::libovr, 202, 11);
    expect(eye_calibration_stats().backend == EyeCalibrationBackend::libovr,
        "LibOVR can acquire calibration after OpenXR ends");
    eye_calibration_unsupported_submit(EyeCalibrationBackend::libovr, 203);
    expect(!eye_calibration_stats().unsupported_submission, "old LibOVR session cannot poison a new session");
    eye_calibration_unsupported_submit(EyeCalibrationBackend::libovr, 202);
    expect(eye_calibration_stats().unsupported_submission, "own unsupported submission remains visible");
    eye_calibration_frame(EyeCalibrationBackend::openvr, 0, 11);
    expect(eye_calibration_stats().backend == EyeCalibrationBackend::openvr,
        "existing OpenVR route can preempt LibOVR");
    eye_calibration_stop(); eye_calibration_reset_stats();
}

void test_center_supersampling() {
    using namespace cheeky::foveated_dlss;
    const FoveationGeometry crop{100, 50, 501, 301, 1200, 100, 1002, 602};
    const auto reduced = supersampled_crop(crop, 0.5F);
    expect(reduced.output_width == crop.output_width && reduced.output_height == crop.output_height,
        "legacy sub-1x requests clamp to the original output resolution");
    const auto enlarged = supersampled_crop(crop, 1.5F);
    expect(enlarged.output_width == 1503 && enlarged.output_height == 903,
        "supersampling enlarges only the reconstruction resolution");
    expect(enlarged.input_width == crop.input_width && enlarged.input_height == crop.input_height &&
        enlarged.input_base_x == crop.input_base_x && enlarged.input_base_y == crop.input_base_y &&
        enlarged.output_base_x == crop.output_base_x && enlarged.output_base_y == crop.output_base_y,
        "supersampling retains input crop and packed-eye placement");
    expect(supersampled_crop(crop, 2.0F).output_width == 2004,
        "supersampling is independent of motion-vector resolution");
    expect(supersampled_crop(crop, 1.0F).output_width == crop.output_width,
        "1x retains the original DLSS contract");
    expect(supersampled_crop(crop, std::numeric_limits<float>::quiet_NaN()).output_width == crop.output_width,
        "non-finite scale falls back to 1x");
    auto large = crop;
    large.output_width = 12000; large.output_height = 6000;
    const auto bounded = supersampled_crop(large, 2.0F);
    expect(bounded.output_width == 16384 && bounded.output_height == 8192,
        "texture limit bounds both axes with a shared scale");
    const auto saved = current_settings();
    auto settings = saved;
    settings.center_supersampling = 1.25F;
    update_settings(settings);
    expect(current_settings().center_supersampling == 1.25F, "supersampling setting round trips");
    settings.center_supersampling = 0.5F;
    update_settings(settings);
    expect(current_settings().center_supersampling == 1.0F, "legacy 0.5x settings migrate to 1x");
    settings.center_supersampling = 0.0F;
    update_settings(settings);
    expect(current_settings().center_supersampling == 1.0F, "scale clamps to the 1x lower limit");
    settings.center_supersampling = 20.0F;
    update_settings(settings);
    expect(current_settings().center_supersampling == 2.0F, "supersampling setting is bounded");
    settings.center_supersampling = std::numeric_limits<float>::quiet_NaN();
    update_settings(settings);
    expect(current_settings().center_supersampling == 1.0F, "invalid supersampling setting is disabled");
    update_settings(saved);
}

int run_motion_resample_tests();
int run_openxr_calibration_format_tests();

void test_native_dynamic_resolution_extent() {
    using namespace cheeky::foveated_dlss;
    MockNgxParameters parameters;
    parameters.Set("Width", 4152U); parameters.Set("Height", 3336U);
    // Replay DanceXR's optimal-settings query overwriting a reused bag.
    parameters.Set("OutWidth", 2076U); parameters.Set("OutHeight", 1668U);
    parameters.Set("DLSS.Render.Subrect.Dimensions.Width", 2076U);
    parameters.Set("DLSS.Render.Subrect.Dimensions.Height", 1668U);
    const auto before = parameters.values;
    {
        NgxEvaluationExtentScope scope(&parameters, {4152, 3336});
        expect(get_ui(&parameters, "Width") == 2076 && get_ui(&parameters, "Height") == 1668 &&
            get_ui(&parameters, "OutWidth") == 4152 && get_ui(&parameters, "OutHeight") == 3336,
            "Native evaluation uses current render subrect and created output, not query scratch values");
        Settings settings;
        settings.width = .55F; settings.height = .45F;
        CropGeometry crop;
        const auto width = get_ui(&parameters, "Width"), height = get_ui(&parameters, "Height");
        expect(calculate_foveation_geometry_at_center(foveation_parameters(settings), {.8F, .75F, 1},
            width, height, get_ui(&parameters, "OutWidth"), get_ui(&parameters, "OutHeight"), 0, 0, crop),
            "Dynamic-resolution gaze crop is valid");
        expect(resolve_motion_region(true, 2, true, 2595, 2084, 0, 0, crop, width, height,
            4152, 3336, 0, 0).valid(), "Dynamic-resolution crop fits DanceXR's allocated input motion texture");
    }
    expect(parameters.values == before, "Native normalization restores the application's reused parameter bag");
    {
        NgxEvaluationExtentScope late(&parameters, {});
        expect(get_ui(&parameters, "OutWidth") == 2076, "Late attachment cannot guess a feature's creation size");
    }
    parameters.Set("Width", 2076U); parameters.Set("Height", 1668U);
    parameters.Set("OutWidth", 4152U); parameters.Set("OutHeight", 3336U);
    const auto compatible = parameters.values;
    {
        NgxEvaluationExtentScope scope(&parameters, {4152, 3336});
        expect(parameters.values == compatible, "Compatible native contracts remain unchanged");
    }
    MockNgxParameters absent;
    { NgxEvaluationExtentScope scope(&absent, {4152, 3336}); }
    expect(absent.values.empty(), "Missing keys are not invented and cannot leak into the game");
}

void test_rr_contract() {
    using namespace cheeky::foveated_dlss;
    expect(is_dlss_rr_runtime_path(L"C:/game/NVNGX_DLSSD.DLL"),"RR packaged DLL recognized");
    expect(is_dlss_rr_runtime_path(L"C:/NVIDIA/NGX/models/dlssd/versions/123/files/model.bin"),"RR OTA recognized");
    expect(is_dlss_fg_runtime_path(L"C:/game/nvngx_dlssg.dll")&&is_dlss_fg_runtime_path(L"C:/NVIDIA/NGX/models//dlssg/versions/123/files/model.bin")&&
        !is_dlss_fg_runtime_path(L"C:/game/nvngx_dlss.dll"),"FG files recognized");
    expect(!is_dlss_rr_runtime_path(L"C:/NVIDIA/NGX/models/dlss/versions/123/files/model.bin"),"SR cannot own RR callbacks");
    expect(!is_dlss_sr_runtime_path(L"C:/NVIDIA/NGX/models/dlssd/versions/123/files/model.bin"),"RR cannot own SR callbacks");
    MockNgxParameters p;
    for(const auto& g:rr_guides) {
        p.Set(g.resource,reinterpret_cast<ID3D12Resource*>(1)); p.Set(g.x,7U); p.Set(g.y,9U);
    }
    float matrix[16]{1,0,0,0, 0,1,0,0, 0,0,1,1, 0,0,0,0};
    p.Set("ViewToClipMatrix",static_cast<void*>(matrix));
    const auto original=p.values;
    DlssFrameContract contract{}; contract.render_width=800; contract.render_height=600;
    CropGeometry crop{100,150,400,300,0,0,800,600};
    {
        RrCropScope scope{&p,contract,crop};
        for(const auto& g:rr_guides) expect(get_ui(&p,g.x)==107 && get_ui(&p,g.y)==159,"Each guide retains its own source origin");
        void* changed{}; p.Get("ViewToClipMatrix",&changed);
        const auto* m=static_cast<float*>(changed);
        // Original NDC x=-.75 is the left boundary of [100,500] on an 800-pixel image.
        expect(std::abs(-.75F*m[0]+m[8]+1.F)<1e-6F,"RR crop maps left boundary to NDC -1");
        expect(std::abs(.25F*m[0]+m[8]-1.F)<1e-6F,"RR crop maps right boundary to NDC +1");
        expect(matrix[0]==1 && changed!=matrix,"RR uses a private projection matrix");
    }
    expect(p.values==original,"RR restores every guide offset and the game's projection pointer");
    Settings settings; settings.rr_center_preset=6; settings.rr_peripheral_preset=4;
    update_settings(settings);
    expect(current_settings().rr_center_preset==6 && current_settings().rr_peripheral_preset==4,"RR D/F settings survive normalization");
    settings.rr_center_preset=13; update_settings(settings);
    expect(current_settings().rr_center_preset==0,"SR-only preset M cannot become an RR preset");
}

void test_afw_dispatch_and_settings() {
    using namespace cheeky::foveated_dlss;
    expect(is_nvidia_ngx_core_alias_identity(L"C:/driver/NVNGX.DLL", L"NVIDIA Corporation",
        L"nvngx.dll", L"NGX", true, false), "NVIDIA's documented nvngx core alias is recognized");
    expect(is_nvidia_ngx_core_alias_identity(L"C:\\game\\nvngx.dll", L"NVIDIA Corporation",
        L"_nvngx.dll", L"NGX", true, false), "Renamed original NVIDIA core retains its identity");
    expect(!is_nvidia_ngx_core_alias_identity(L"C:/game/nvngx.dll", L"OptiScaler",
        L"OptiScaler.dll", L"OptiScaler", true, false), "OptiScaler renamed nvngx.dll is not a core runtime");
    expect(!is_nvidia_ngx_core_alias_identity(L"C:/game/nvngx.dll", L"NVIDIA Corporation",
        L"nvngx.dll", L"NGX", true, true), "ASI or DXGI proxy exports reject a purported NVIDIA core");
    expect(!is_nvidia_ngx_core_alias_identity(L"C:/game/nvngx.dll", L"NVIDIA Corporation",
        L"nvngx_dlss.dll", L"NGX", true, false), "A renamed feature snippet is not a core runtime");
    expect(!is_nvidia_ngx_core_alias_identity(L"C:/game/nvngx.dll", L"NVIDIA Corporation",
        L"nvngx.dll", L"NGX", false, false) &&
        !is_nvidia_ngx_core_alias_identity(L"C:/game/nvngx.dll", L"", L"", L"", true, false) &&
        !is_nvidia_ngx_core_alias_identity(L"C:/game/dxgi.dll", L"NVIDIA Corporation",
            L"nvngx.dll", L"NGX", true, false), "Missing core exports, unknown metadata and other aliases fail closed");
    expect(is_dlss_sr_runtime_path(L"C:/game/NVNGX_DLSS.DLL") &&
        is_dlss_sr_runtime_path(L"C:/ProgramData/NVIDIA/NGX/models//DLSS/versions/20318464/files/160_E658700.BIN"),
        "SR discovery accepts normal DLLs and generated OTA names with mixed separators and case");
    expect(!is_dlss_sr_runtime_path(L"C:/NGX/models/dlssnr/versions/1/files/160.bin") &&
        !is_dlss_sr_runtime_path(L"C:/NGX/models/dlssd/versions/1/files/160.bin") &&
        !is_dlss_sr_runtime_path(L"C:/NGX/models/sl_dlss_0/versions/1/files/160.bin") &&
        !is_dlss_sr_runtime_path(L"C:/game/160.bin") && !is_dlss_sr_runtime_path(L"C:/game/nvngx_dlssg.dll"),
        "SR discovery rejects NR, RR, Streamline, FG and unrelated generated names");
    Settings saved;
    saved.width = .4F; saved.height = .9F; saved.nr_enabled = true;
    saved.center_supersampling = 2.F; saved.center_mode = FoveationCenterMode::simulated_gaze;
    saved.x_offset = .02F; saved.height_offset = -.45F;
    const auto effective = afw_experiment_settings(saved);
    expect(effective.eye_independent_coverage && effective.width >= .7F && effective.height == saved.height && effective.x_offset == 0.F &&
        !effective.auto_stereo_alignment && effective.nr_enabled && effective.center_supersampling == 2.F &&
        effective.center_mode == FoveationCenterMode::simulated_gaze, "AFW always covers both eyes; without projections it uses the centered region");
    expect(saved.width == .4F && saved.nr_enabled && saved.center_supersampling == 2.F, "AFW overrides leave saved settings intact");
    auto independent = saved;
    independent.nr_use_sr_foveation = false;
    independent.nr_width = .3F; independent.nr_height = .4F;
    const auto nr_envelope = afw_experiment_settings(independent);
    independent.width = .9F;
    expect(afw_experiment_settings(independent).afw_nr.width == nr_envelope.afw_nr.width,
        "Independent AFW NR coverage is unaffected by SR size changes");
    independent.nr_use_sr_foveation = true;
    const auto linked = afw_experiment_settings(independent);
    expect(linked.afw_nr.width == linked.width && linked.afw_nr.height == linked.height,
        "Linked AFW NR includes the same fixed stereo envelope as SR");
    auto invalid = saved;
    invalid.afw_warp_margin = invalid.width = invalid.height = invalid.x_offset =
        invalid.height_offset = invalid.center_supersampling = std::numeric_limits<float>::quiet_NaN();
    const auto sanitized = afw_experiment_settings(invalid);
    expect(std::isfinite(sanitized.width) && std::isfinite(sanitized.height_offset) && sanitized.center_supersampling == 1.F,
        "Invalid AFW coverage inputs fail to finite defaults");
    const auto previous_settings = configured_settings();
    invalid = previous_settings; invalid.afw_warp_margin = .15F;
    update_settings(invalid);
    expect(configured_settings().afw_warp_margin == .15F,
        "AFW settings survive the render settings snapshot");
    invalid.afw_warp_margin = 5.F; update_settings(invalid);
    expect(configured_settings().afw_warp_margin == .25F, "AFW warp margin is bounded");
    invalid.width = invalid.height = invalid.nr_width = invalid.nr_height = .1F;
    update_settings(invalid);
    const auto minimum = configured_settings();
    expect(minimum.width == .2F && minimum.height == .2F && minimum.nr_width == .2F && minimum.nr_height == .2F,
        "Older 10 percent fovea settings clamp to the restored 20 percent minimum for SR and NR");
    update_settings(previous_settings);
    // The process-wide latch is intentional, so this runs after normal dispatch tests.
    enable_afw_compatibility();
    D3D12DispatchHarness harness{}; dispatch_harness = &harness;
    D3D12NgxEvaluationCall call{D3D12NgxRoute::core_runtime};
    const auto lower_from_core = +[](ID3D12GraphicsCommandList* list, const NgxHandle* handle,
        const NgxParameters* params, NgxProgressCallback callback) -> NgxResult {
        ++dispatch_harness->original_calls;
        const D3D12NgxEvaluationCall lower{D3D12NgxRoute::public_runtime, list, handle, params, callback};
        return dispatch_d3d12_ngx_evaluation(lower, &fake_d3d12_original, &fake_d3d12_processor, dispatch_harness);
    };
    expect(dispatch_d3d12_ngx_evaluation(call, lower_from_core, &fake_d3d12_processor, &harness) == 0x200U &&
        harness.processor_calls == 1 && harness.observed_route == D3D12NgxRoute::public_runtime,
        "AFW core forwards unchanged and processing belongs to its nested lower route");
    harness.nest_core_evaluation = true;
    expect(dispatch_d3d12_ngx_evaluation(call, lower_from_core, &fake_d3d12_processor, &harness) == 0xBAD00007U &&
        harness.original_calls == 2, "Private core reentry is rejected before reaching core original");
    expect(dispatch_d3d12_ngx_evaluation(call, &fake_d3d12_original, &fake_d3d12_processor, &harness) == 0x100U,
        "AFW core without visible lower route is passthrough");
    call.route = D3D12NgxRoute::public_runtime;
    expect(dispatch_d3d12_ngx_evaluation(call, &fake_d3d12_original, &fake_d3d12_processor, &harness) == 0x100U &&
        harness.processor_calls == 2, "Independent lower call cannot bypass the full-frame AFW boundary");
    const auto core_from_public = +[](ID3D12GraphicsCommandList* list, const NgxHandle* handle,
        const NgxParameters* params, NgxProgressCallback callback) -> NgxResult {
        const D3D12NgxEvaluationCall core{D3D12NgxRoute::core_runtime, list, handle, params, callback};
        return dispatch_d3d12_ngx_evaluation(core, &fake_d3d12_original, &fake_d3d12_processor, dispatch_harness);
    };
    expect(dispatch_d3d12_ngx_evaluation(call, core_from_public, &fake_d3d12_processor, &harness) == 0x100U &&
        harness.processor_calls == 2, "Public-to-core passthrough must not be mistaken for private reentry");
    const auto status = afw_compatibility_status();
    expect(status.core_calls == 4 && status.lower_calls == 2 && status.missing_lower_calls == 2 &&
        status.rejected_core_reentry == 1 && status.standalone_lower_calls == 2 && !d3d12_ngx_interception_active(),
        "AFW routing diagnostics and thread scope survive failure and fallback");
    MockNgxParameters depth_parameters;
    const auto source = reinterpret_cast<ID3D12Resource*>(0x1000);
    const auto list = reinterpret_cast<ID3D12GraphicsCommandList*>(0x2000);
    depth_parameters.Set("Depth", source);
    depth_parameters.Set("Output", reinterpret_cast<ID3D12Resource*>(0x3000));
    afw_bind_depth_eye(1, 0x3000);
    const auto copied_core = +[](ID3D12GraphicsCommandList* cmd, const NgxHandle* h,
        const NgxParameters* p, NgxProgressCallback cb) -> NgxResult {
        ID3D12Resource* src{}; ID3D12Resource* dst{};
        p->Get("Depth", &src); p->Get("Output", &dst);
        afw_observe_depth_copy(cmd, reinterpret_cast<ID3D12Resource*>(0x9999), reinterpret_cast<std::uint64_t>(dst));
        if (afw_current_source_eye() != UINT32_MAX) return 0;
        afw_observe_depth_copy(cmd, src, reinterpret_cast<std::uint64_t>(dst));
        const auto lower = +[](const D3D12NgxEvaluationCall&, D3D12NgxEvaluateFn, void*) -> NgxResult {
            return afw_current_source_eye() == 1 ? 0x100U : 0U;
        };
        return dispatch_d3d12_ngx_evaluation({D3D12NgxRoute::public_runtime, cmd, h, p, cb}, fake_d3d12_original, lower);
    };
    expect(dispatch_d3d12_ngx_evaluation({D3D12NgxRoute::core_runtime, list, nullptr, &depth_parameters}, copied_core, nullptr) == 0x100 &&
        afw_compatibility_status().last_evaluation_eye == 1 && afw_current_source_eye() == UINT32_MAX,
        "Only the current core call's own depth copy identifies the nested evaluation; scope cannot leak into the next frame");
    afw_forget_depth_resource(0x3000);
    allow_afw_stereo_projection(true);
    publish_afw_rendering_mode(0);
    expect(afw_compatibility_enabled() && !afw_coverage_enabled(), "AFW off restores normal geometry while routing stays protected");
    for (unsigned mode : {0U, 1U, 2U}) {
        publish_afw_rendering_mode(mode);
        harness.nest_core_evaluation = false;
        const auto processed = harness.processor_calls;
        expect(dispatch_d3d12_ngx_evaluation(call, fake_d3d12_original, fake_d3d12_processor, &harness) == 0x200U &&
            harness.processor_calls == processed + 1, "Known non-AFW modes retain standalone public processing");
        harness.nest_core_evaluation = true;
        const auto originals = harness.original_calls;
        expect(dispatch_d3d12_ngx_evaluation(call, fake_d3d12_original, fake_d3d12_processor, &harness) == 0xBAD00007U &&
            harness.processor_calls == processed + 2 && harness.original_calls == originals &&
            !d3d12_ngx_interception_active(), "Lower hook rejects private core reentry even when AFW is inactive");
    }
    publish_afw_rendering_mode(3);
    expect(afw_coverage_enabled(), "AFW can be re-enabled without restarting the process");
    auto processed = harness.processor_calls;
    expect(dispatch_d3d12_ngx_evaluation(call, fake_d3d12_original, fake_d3d12_processor, &harness) == 0x100U &&
        harness.processor_calls == processed, "Re-enabling AFW protects independent public calls again");
    const auto core_switches_off = +[](ID3D12GraphicsCommandList* cmd, const NgxHandle* h,
        const NgxParameters* p, NgxProgressCallback cb) -> NgxResult {
        publish_afw_rendering_mode(0);
        return dispatch_d3d12_ngx_evaluation({D3D12NgxRoute::public_runtime, cmd, h, p, cb},
            fake_d3d12_original, fake_d3d12_processor, dispatch_harness);
    };
    expect(dispatch_d3d12_ngx_evaluation({D3D12NgxRoute::core_runtime}, core_switches_off,
        fake_d3d12_processor, &harness) == 0xBAD00007U,
        "An existing AFW core scope stays protected if the host switches modes during the call");
    processed = harness.processor_calls;
    publish_afw_rendering_mode(UINT32_MAX);
    expect(afw_coverage_enabled(), "Unknown host mode cannot disable compatibility coverage");
    expect(dispatch_d3d12_ngx_evaluation(call, fake_d3d12_original, fake_d3d12_processor, &harness) == 0x100U &&
        harness.processor_calls == processed, "Unknown host mode keeps standalone calls in passthrough");
    publish_afw_rendering_mode(0);
    Sleep(270);
    harness.nest_core_evaluation = false;
    expect(!afw_coverage_enabled() && afw_compatibility_status().rendering_mode_known &&
        dispatch_d3d12_ngx_evaluation(call, fake_d3d12_original, fake_d3d12_processor, &harness) == 0x200U &&
        harness.processor_calls == processed + 1, "A slow Native Stereo frame keeps its normal crop and route");
    allow_afw_stereo_projection(false);
    expect(afw_coverage_enabled() && !afw_compatibility_status().rendering_mode_known,
        "Detach immediately restores conservative AFW routing");
    allow_afw_stereo_projection(true);
    expect(afw_coverage_enabled() && !afw_compatibility_status().rendering_mode_known,
        "Reattachment waits for a fresh mode publication");
    allow_afw_stereo_projection(false);
    dispatch_harness = nullptr;
}

void test_afw_projection_and_metadata() {
    using namespace cheeky::foveated_dlss;
    float matrices[2][16]{};
    for (auto& m : matrices) { m[0] = m[5] = m[11] = 1.F; m[14] = 10.F; }
    matrices[0][8] = .4F; matrices[1][8] = -.2F; matrices[0][9] = .2F;
    AfwProjectionCache cache;
    cache.publish(matrices, 256, 256, true, 1000);
    auto projection = cache.snapshot(1100);
    expect(projection.valid && std::abs(projection.centers[0].u - .7F) < 1e-6F &&
        std::abs(projection.centers[1].u - .4F) < 1e-6F && std::abs(projection.centers[0].v - .4F) < 1e-6F,
        "Public UE projection memory order resolves asymmetric optical centers");
    expect(!cache.snapshot(999).valid && !cache.snapshot(1251).valid, "Projection clock reversal and staleness reject automatic placement");
    expect(afw_projection_matches_output(projection, 256, 256) && !afw_projection_matches_output(projection, 512, 256) &&
        afw_projection_matches_output(projection, 256, 256, 1, 0) && !afw_projection_matches_output(projection, 256, 256, UINT32_MAX, 0), "Projection accepts a complete eye inside a padded allocation, with bounded origins");
    Settings settings;
    settings.width = .4F; settings.height = .3F; settings.afw_warp_margin = .05F;
    auto resolved = afw_experiment_settings(settings, &projection);
    expect(std::abs(resolved.width - .8F) < 1e-6F && std::abs(resolved.height - .5F) < 1e-6F &&
        std::abs(resolved.x_offset - .5F) < 1e-5F && std::abs(resolved.height_offset + .2F) < 1e-5F,
        "Automatic envelope contains both off-center projections and edge padding");
    expect(settings_for_view(resolved, 0xFFFFFFFFULL).x_offset == resolved.x_offset,
        "Unassigned DLSS handle cannot recenter or mirror an AFW envelope");
    std::swap(projection.centers[0], projection.centers[1]);
    const auto swapped = afw_experiment_settings(settings, &projection);
    expect(swapped.x_offset == resolved.x_offset && swapped.width == resolved.width, "Eye-order changes leave automatic coverage unchanged");
    projection.valid = false;
    const auto fallback = afw_experiment_settings(settings, &projection);
    expect(fallback.width == .7F && fallback.height == .7F && fallback.x_offset == 0.F,
        "Unavailable automatic projection uses centered fallback, not saved manual offsets");
    matrices[1][0] = std::numeric_limits<float>::quiet_NaN();
    cache.publish(matrices, 256, 256, true, 1300);
    expect(!cache.snapshot(1301).valid, "A malformed eye invalidates the whole stereo pair");
    matrices[1][0] = 1.F;
    cache.publish(matrices, 256, 256, false, 1400);
    expect(!cache.snapshot(1400).valid, "Inactive HMD invalidates projection placement immediately");
    allow_afw_stereo_projection(true);
    publish_afw_stereo_projection(matrices, 256, 256, true);
    expect(afw_stereo_projection().valid, "Resident runtime accepts copied projection data");
    matrices[0][8] = 99.F;
    expect(afw_stereo_projection().valid, "Resident projection does not retain host matrix pointers");
    allow_afw_stereo_projection(false);
    expect(!afw_stereo_projection().valid, "Loader-safe detach suppresses stale host projections");
    allow_afw_stereo_projection(true);
    expect(!afw_stereo_projection().valid, "Reattachment requires fresh projection data");
    allow_afw_stereo_projection(false);

    AfwWarpPrefix prefix;
    prefix.source_eye = 1; prefix.mode = 3;
    expect(afw_warp_metadata(&prefix, true).eye == 1 && afw_warp_metadata(&prefix, true).mode == 3,
        "Verified AFW ABI reads explicit source eye and warp mode");
    expect(afw_warp_metadata(reinterpret_cast<void*>(1), false).eye == UINT32_MAX,
        "Unknown runtime ABI never reads opaque parameter memory");
    prefix.mode = 4;
    expect(afw_warp_metadata(&prefix, true).eye == UINT32_MAX, "Unknown warp mode invalidates metadata");
    prefix.mode = 1; prefix.source_eye = 2;
    expect(afw_warp_metadata(&prefix, true).eye == UINT32_MAX, "Invalid eye is never guessed");
    afw_note_warp_abi(true);
    afw_note_warp_call(1, 3); afw_note_warp_call(0, 2); afw_note_warp_call(1, 0);
    auto status = afw_compatibility_status();
    expect(status.source_left_calls == 1 && status.source_right_calls == 1 && status.last_warp_mode == 0,
        "Warp source counters count explicit active modes without inventing alternation");
    afw_note_warp_abi(false); afw_note_warp_call(0, 3);
    expect(afw_compatibility_status().last_warp_source_eye == UINT32_MAX,
        "Unsupported ABI clears last eye rather than retaining stale metadata");
}

int run_nr_lifetime_tests();

void test_afw_gaze_integration() {
    using namespace cheeky::foveated_dlss;
    reset_gaze_foveation(); allow_afw_stereo_projection(true);
    float matrices[2][16]{};
    for (auto& m : matrices) { m[0] = m[5] = m[11] = 1.F; m[14] = 10.F; }
    matrices[0][8] = .4F; matrices[1][8] = -.2F;
    auto publish = [&] { publish_afw_stereo_projection(matrices, 2000, 1600, true); };
    publish();
    Settings requested;
    requested.center_mode = FoveationCenterMode::openxr_gaze;
    requested.width = requested.height = .2F; requested.afw_warp_margin = .02F;
    requested.gaze_smoothing_ms = 0.F; requested.roundness = 1.F;
    const auto projection = afw_stereo_projection();
    auto settings = afw_experiment_settings(requested, &projection);
    expect(settings.roundness == 1.F, "AFW retains requested roundness for per-eye masks");
    CheekyGazeSnapshotV1 sample{};
    sample.abi_version = CHEEKY_GAZE_ABI_VERSION; sample.structure_size = sizeof(sample);
    sample.view_count = 2; sample.session_generation = 41; sample.swapchain_generation = 42;
    sample.status_flags = CHEEKY_GAZE_STATUS_LAYER_ACTIVE | CHEEKY_GAZE_STATUS_SESSION_FOCUSED | CHEEKY_GAZE_STATUS_GAZE_VALID;
    for (unsigned eye = 0; eye < 2; ++eye) {
        auto& v = sample.views[eye]; v.structure_size = sizeof(v); v.view_index = eye;
        v.flags = CHEEKY_GAZE_VIEW_ORIENTATION_VALID | CHEEKY_GAZE_VIEW_FOV_VALID;
        v.fov_left = v.fov_down = -std::atan(1.F); v.fov_right = v.fov_up = std::atan(1.F);
        v.center_u = .3F; v.center_v = .5F;
    }
    auto fresh = [&] { LARGE_INTEGER qpc{}; QueryPerformanceCounter(&qpc); sample.publication_qpc = qpc.QuadPart; ++sample.predicted_display_time; publish(); };
    CropGeometry crop{}; bool reset{};
    auto evaluate = [&](std::uint64_t handle = 700) {
        return calculate_coordinated_crop(settings, handle, nullptr, 1000, 800, 2000, 1600, 0, 0, crop, reset, &sample);
    };
    fresh(); expect(evaluate() && reset && gaze_diagnostics().afw_fresh_sample && gaze_diagnostics().using_gaze,
        "AFW gaze starts without two-eye resource or marker mapping");
    expect(!gaze_diagnostics().views[0].resource_mapped && !gaze_diagnostics().views[1].resource_mapped,
        "Bilateral gaze does not claim a DLSS handle-to-eye assignment");
    const auto unbiased = crop;
    requested.aligned_height_offset = -.2F;
    requested.gaze_fallback_fixed_offset = -.3F;
    settings = afw_experiment_settings(requested, &projection);
    fresh(); expect(evaluate() && !reset, "AFW offset edits preserve live history");
    for (const auto& eye : gaze_diagnostics().views)
        expect_near(eye.center_v, .5F, .001F, "AFW live gaze ignores both fixed offsets");
    expect(crop.input_base_y == unbiased.input_base_y && crop.input_height == unbiased.input_height,
        "AFW live crop stays in place when editing the fallback");
    settings.preview_gaze_fallback = true;
    fresh(); expect(evaluate() && !reset && !gaze_diagnostics().using_gaze &&
        crop.input_base_y < unbiased.input_base_y && crop.input_height == unbiased.input_height,
        "AFW fallback preview raises the crop without resizing it");
    const auto afw_preview = crop;
    settings.preview_gaze_fallback = false;
    sample.status_flags &= ~CHEEKY_GAZE_STATUS_SESSION_FOCUSED;
    fresh(); expect(evaluate() && !reset && crop.input_base_x == afw_preview.input_base_x &&
        crop.input_base_y == afw_preview.input_base_y, "AFW tracking loss selects the previewed position");
    sample.status_flags |= CHEEKY_GAZE_STATUS_SESSION_FOCUSED;
    fresh(); expect(evaluate() && !reset && gaze_diagnostics().using_gaze && crop.input_base_y == unbiased.input_base_y,
        "AFW returns to live gaze when tracking recovers");
    requested.center_mode = FoveationCenterMode::fixed;
    settings = afw_experiment_settings(requested, &projection);
    fresh(); expect(evaluate(), "AFW fixed height offset evaluates");
    expect_near((crop.input_base_y + crop.input_height * .5F) / 800.F, .4F, .004F,
        "AFW fixed mode uses its own height offset");
    requested.center_mode = FoveationCenterMode::openxr_gaze;
    requested.aligned_height_offset = 0;
    settings = afw_experiment_settings(requested, &projection);
    reset_gaze_foveation();
    fresh(); expect(evaluate(), "AFW gaze reacquires after height test");
    const auto first = crop;
    fresh(); expect(evaluate() && !reset && crop.input_width == first.input_width && crop.input_base_x == first.input_base_x,
        "Stable gaze reuses geometry and does not reset history each frame");
    for (auto& v : sample.views) v.center_u = .5F;
    fresh(); expect(evaluate() && !reset && crop.input_base_x > first.input_base_x && crop.input_width == first.input_width,
        "Gaze jump translates a stable-size envelope and preserves its center history");
    for (unsigned eye = 0; eye < 2; ++eye) {
        FoveationCenter projected;
        expect(afw_project_gaze(sample.views[eye], projection.projections[eye], .5F, .5F, projected), "Project both runtime gaze rays");
        expect(crop.input_base_x <= projected.u * 1000 && crop.input_base_x + crop.input_width >= projected.u * 1000,
            "Both possible eye gaze positions lie inside the rendered crop");
    }
    settings.gaze_smoothing_ms = 100.F;
    for (auto& v : sample.views) v.center_u = .9F;
    fresh(); expect(evaluate(), "Large filtered gaze movement evaluates");
    expect(crop.input_base_x + crop.input_width == 1000, "Fresh edge gaze remains covered while smoothing trails behind");
    expect(crop.input_width == first.input_width, "Smoothing lag cannot enlarge the AFW allocation");
    const auto grown = crop.input_width;
    for (auto& v : sample.views) v.center_u = .5F;
    fresh(); expect(evaluate() && crop.input_width == grown, "Coverage does not shrink immediately as gaze returns");
    expect(evaluate(701) && reset, "A separate native DLSS handle starts an independent gaze history");
    fresh(); expect(evaluate(700) && crop.input_width == first.input_width, "Returning to the first handle retains fixed allocation dimensions");
    sample.status_flags &= ~CHEEKY_GAZE_STATUS_SESSION_FOCUSED;
    fresh(); expect(evaluate() && !gaze_diagnostics().using_gaze, "Focus loss stops gaze immediately");
    sample.status_flags |= CHEEKY_GAZE_STATUS_SESSION_FOCUSED;
    fresh(); expect(evaluate() && !reset && gaze_diagnostics().using_gaze, "Gaze resumes after focus returns and preserves center history");
    ++sample.session_generation;
    fresh(); expect(evaluate() && reset && crop.input_width == grown, "New runtime session resets smoothing without resizing the configured allocation");
    sample.status_flags |= CHEEKY_GAZE_STATUS_OPENVR;
    fresh(); test_openvr_snapshot = &sample;
    expect(calculate_coordinated_crop(settings, 700, nullptr, 1000, 800, 2000, 1600, 0, 0, crop, reset) && reset &&
        gaze_diagnostics().afw_fresh_sample, "AFW consumes the OpenVR adapter without resource mapping and resets on backend change");
    test_openvr_snapshot = nullptr;
    sample.status_flags &= ~CHEEKY_GAZE_STATUS_OPENVR;
    fresh(); expect(evaluate() && reset, "Returning to OpenXR resets even with identical session numbers");
    Sleep(60); publish();
    LARGE_INTEGER repeated_now{}; QueryPerformanceCounter(&repeated_now); sample.publication_qpc = repeated_now.QuadPart;
    expect(evaluate() && !gaze_diagnostics().afw_fresh_sample, "Republishing an old display time does not refresh gaze validity");
    LARGE_INTEGER frequency{}; QueryPerformanceFrequency(&frequency);
    fresh(); sample.publication_qpc -= frequency.QuadPart;
    expect(evaluate() && !gaze_diagnostics().afw_fresh_sample, "Old gaze publications are rejected");
    fresh(); sample.publication_qpc += frequency.QuadPart;
    expect(evaluate() && !gaze_diagnostics().afw_fresh_sample, "Future gaze publications are rejected");
    fresh(); sample.views[1].fov_right = std::numeric_limits<float>::quiet_NaN();
    expect(evaluate() && !gaze_diagnostics().afw_fresh_sample, "One invalid eye rejects the stereo gaze sample");
    sample.views[1].fov_right = std::atan(1.F);
    sample.status_flags |= CHEEKY_GAZE_STATUS_SIMULATED;
    fresh(); expect(evaluate() && !gaze_diagnostics().afw_fresh_sample, "Real gaze mode rejects a simulated source");
    requested.center_mode = FoveationCenterMode::simulated_gaze;
    settings = afw_experiment_settings(requested, &projection);
    fresh(); expect(evaluate(), "Simulation source change uses a safe transition");
    fresh(); expect(evaluate() && gaze_diagnostics().afw_fresh_sample, "AFW simulated gaze uses the same production coverage path");
    settings.simulation_pattern = 2;
    for (auto& v : sample.views) {
        v.flags |= CHEEKY_GAZE_VIEW_NEXT_JUMP_VALID; v.next_jump_u = .1F; v.next_jump_v = .2F;
    }
    fresh(); evaluate(); fresh(); expect(evaluate(), "Jump-preview mode acquires a fresh simulation sample");
    auto preview = settings;
    apply_gaze_previews(preview, 700);
    expect(preview.next_jump_visible && preview.next_jump_width > 0 && preview.next_jump_height > 0 &&
        preview.afw_mask.count == 4, "AFW publishes an independently sized jump preview and both raw/filtered eye masks");
    const auto preview_crop = crop;
    settings.gaze_smoothing_ms = 100.F;
    for (unsigned frame = 0; frame < 160; ++frame) {
        for (unsigned eye = 0; eye < 2; ++eye) {
            sample.views[eye].center_u = (frame % 2 ? .99F : .01F) + (eye ? -.001F : .001F);
            sample.views[eye].center_v = (frame % 3) * .49F + .01F;
        }
        fresh(); expect(evaluate() && crop.input_width == preview_crop.input_width &&
            crop.input_height == preview_crop.input_height && crop.output_width == preview_crop.output_width &&
            crop.output_height == preview_crop.output_height,
            "Simulated jumps, binocular disparity and smoothing never resize SR/NR crop allocations");
    }
    settings.show_next_jump_target = false;
    fresh(); expect(evaluate() && crop.input_width == preview_crop.input_width && crop.input_height == preview_crop.input_height,
        "Turning off the preview cannot resize current DLSS coverage");
    apply_gaze_previews(preview = settings, 700);
    expect(!preview.next_jump_visible, "Disabled preview is cleared without disabling rounded coverage");
    settings.show_next_jump_target = true;
    sample.views[1].flags &= ~CHEEKY_GAZE_VIEW_NEXT_JUMP_VALID;
    fresh(); evaluate(); apply_gaze_previews(preview = settings, 700);
    expect(!preview.next_jump_visible, "One missing future eye suppresses an incomplete preview");
    sample.status_flags &= ~CHEEKY_GAZE_STATUS_GAZE_VALID;
    settings.gaze_hold_ms = 100.F;
    Sleep(110); publish(); expect(evaluate() && !gaze_diagnostics().afw_fresh_sample, "Tracking loss enters hold/return policy");
    Sleep(160); publish(); expect(evaluate() && !gaze_diagnostics().using_gaze && crop.input_width == preview_crop.input_width,
        "Tracking loss moves to fallback placement without resizing the gaze allocation");
    allow_afw_stereo_projection(false);
    expect(evaluate() && !gaze_diagnostics().using_gaze, "Host detach disables gaze despite a retained runtime snapshot");
    reset_gaze_foveation();
}

void test_afw_source_projection_coverage() {
    using namespace cheeky::foveated_dlss;
    reset_gaze_foveation(); allow_afw_stereo_projection(true);
    float matrices[2][16]{};
    for (auto& m : matrices) { m[0] = m[5] = m[11] = 1.F; m[14] = .1F; }
    matrices[0][8] = .242513F; matrices[1][8] = -.242513F;
    publish_afw_stereo_projection(matrices, 2000, 1600, true);
    const auto projection = afw_stereo_projection();
    Settings requested;
    requested.center_mode = FoveationCenterMode::openxr_gaze;
    requested.width = requested.height = .2F; requested.afw_warp_margin = .13F;
    requested.gaze_smoothing_ms = 0; requested.roundness = 0;
    CheekyGazeSnapshotV1 sample{};
    sample.abi_version = CHEEKY_GAZE_ABI_VERSION; sample.structure_size = sizeof(sample);
    sample.view_count = 2; sample.session_generation = 71; sample.swapchain_generation = 72;
    sample.status_flags = CHEEKY_GAZE_STATUS_LAYER_ACTIVE | CHEEKY_GAZE_STATUS_SESSION_FOCUSED | CHEEKY_GAZE_STATUS_GAZE_VALID;
    for (unsigned eye = 0; eye < 2; ++eye) {
        auto& v = sample.views[eye]; v.structure_size = sizeof(v); v.view_index = eye;
        v.flags = CHEEKY_GAZE_VIEW_ORIENTATION_VALID | CHEEKY_GAZE_VIEW_FOV_VALID;
        v.fov_left = v.fov_down = -std::atan(1.F); v.fov_right = v.fov_up = std::atan(1.F);
        v.center_u = v.center_v = .5F;
    }
    CropGeometry crops[2]{}; FoveationMask masks[2]{};
    for (unsigned frame = 0; frame < 12; ++frame) {
        const auto eye = frame % 2; requested.afw_source_eye = eye;
        LARGE_INTEGER now{}; QueryPerformanceCounter(&now); sample.publication_qpc = now.QuadPart; ++sample.predicted_display_time;
        publish_afw_stereo_projection(matrices, 2000, 1600, true);
        auto settings = afw_experiment_settings(requested, &projection); bool reset{};
        expect(calculate_coordinated_crop(settings, 771, nullptr, 1000, 800, 2000, 1600, 0, 0, crops[eye], reset, &sample),
            "Verified source-eye gaze resolves without an NGX-handle eye assignment");
        if (frame >= 2) expect(!reset, "Alternating optical offsets must not reset DLSS temporal history");
        apply_gaze_previews(settings, 771); masks[eye] = settings.afw_mask;
        expect(crops[eye].input_width < 500, "Same gaze ray must not become a 70% raw-UV stereo union");
    }
    for (unsigned source : {UINT32_MAX, 0U, UINT32_MAX, 1U}) {
        requested.afw_source_eye = source;
        LARGE_INTEGER now{}; QueryPerformanceCounter(&now); sample.publication_qpc = now.QuadPart; ++sample.predicted_display_time;
        publish_afw_stereo_projection(matrices, 2000, 1600, true);
        const auto settings = afw_experiment_settings(requested, &projection);
        CropGeometry current{}; bool reset{};
        expect(calculate_coordinated_crop(settings, 771, nullptr, 1000, 800, 2000, 1600, 0, 0, current, reset, &sample) &&
            current.input_width == crops[0].input_width && current.input_height == crops[0].input_height,
            "Temporary source-eye metadata loss never resizes a warmed AFW gaze allocation");
    }
    // A session whose first frames have no source-eye metadata allocates for
    // both eyes' unmapped regions. That allocation is replaced once, when the
    // source eye becomes known, and then kept like any other.
    bool allocated_unknown{};
    for (unsigned source : {UINT32_MAX, UINT32_MAX, 0U, 1U, UINT32_MAX, 0U}) {
        requested.afw_source_eye = source;
        LARGE_INTEGER now{}; QueryPerformanceCounter(&now); sample.publication_qpc = now.QuadPart; ++sample.predicted_display_time;
        publish_afw_stereo_projection(matrices, 2000, 1600, true);
        const auto settings = afw_experiment_settings(requested, &projection);
        CropGeometry current{}; bool reset{};
        expect(calculate_coordinated_crop(settings, 772, nullptr, 1000, 800, 2000, 1600, 0, 0, current, reset, &sample),
            "AFW gaze resolves before and after source-eye metadata arrives");
        if (source == UINT32_MAX && !allocated_unknown) {
            expect(current.input_width > crops[0].input_width,
                "Without source-eye metadata the allocation spans both eyes' unmapped regions");
            continue;
        }
        allocated_unknown = true;
        expect(current.input_width == crops[0].input_width && current.input_height == crops[0].input_height,
            "A known source eye replaces the both-eye allocation, which then stays fixed");
    }
    expect(crops[0].input_width == crops[1].input_width && crops[0].input_height == crops[1].input_height,
        "Alternating source eyes retain the same private reconstruction allocation");
    expect(std::abs(static_cast<float>(crops[0].input_base_x) - crops[1].input_base_x - 242.513F) <= 8.F,
        "The crop translates by the actual eye projection offset");
    for (unsigned i = 0; i < 4; ++i) for (unsigned corner = 0; corner < 4; corner += 2) {
        // Independently compare viewing rays, rather than comparing pixel UVs.
        const float left_ray = projection.projections[0].left + masks[0].bounds[i][corner] * 2.F;
        const float right_ray = projection.projections[1].left + masks[1].bounds[i][corner] * 2.F;
        expect_near(left_ray, right_ray, 1e-5F, "Left/right sharp-region boundaries represent the same viewing directions");
    }
    for (unsigned i = 0; i <= 20; ++i) {
        const float ray = -.40F + i * .04F;
        const float u0 = (ray - projection.projections[0].left) / 2.F;
        const float u1 = (ray - projection.projections[1].left) / 2.F;
        const float previous_pixel = u0 * 1000.F - crops[0].input_base_x;
        const float current_pixel = u1 * 1000.F - crops[1].input_base_x;
        expect(previous_pixel >= 0 && previous_pixel < crops[0].input_width && current_pixel >= 0 && current_pixel < crops[1].input_width,
            "Side regions must have center-history donors in both alternating source images");
        CropMotionOffset correction{};
        expect(crop_motion_offset(crops[0], crops[1], true, 1000, 800, correction), "AFW crop-motion compensation is available");
        expect_near(current_pixel + ((u0 - u1) + correction.x) * 1000.F, previous_pixel, .001F,
            "Optical motion plus crop-origin correction lands on the same center-history pixel");
    }
    // Fixed automatic and independent NR use the same source-space mapping.
    requested.center_mode = FoveationCenterMode::fixed;
    requested.nr_use_sr_foveation = false; requested.nr_width = .3F; requested.nr_height = .25F;
    Settings fixed[2];
    for (unsigned eye = 0; eye < 2; ++eye) { requested.afw_source_eye = eye; fixed[eye] = afw_experiment_settings(requested, &projection); }
    expect_near(fixed[0].afw_nr_mask.bounds[0][0] - fixed[1].afw_nr_mask.bounds[0][0], .242513F, 1e-5F,
        "Independent NR aligns its own shape to the source eye");
    expect_near(fixed[0].width, fixed[1].width, 1e-5F, "Fixed optical coverage keeps stable dimensions");
    for (const float scale : {.7F, 1.F, 1.4F}) for (const float width : {.2F, .4F, .55F, .7F}) {
        matrices[1][0] = scale;
        publish_afw_stereo_projection(matrices, 2000, 1600, true);
        const auto asymmetric = afw_stereo_projection(); requested.width = width;
        CropGeometry pair[2]{};
        for (unsigned eye = 0; eye < 2; ++eye) {
            requested.afw_source_eye = eye;
            const auto shaped = afw_experiment_settings(requested, &asymmetric);
            expect(calculate_crop(shaped, 2259, 2118, 2000, 1600, 0, 0, pair[eye]), "Asymmetric source-eye crop resolves");
        }
        expect(pair[0].input_width == pair[1].input_width && pair[0].output_width == pair[1].output_width,
            "Unequal eye FOV spans cannot resize private DLSS every other frame");
    }
    allow_afw_stereo_projection(false); reset_gaze_foveation();
}

void test_afw_gaze_pixel_coverage() {
    using namespace cheeky::foveated_dlss;
    for (unsigned extent : {999U, 1000U, 1651U}) {
        const auto size = afw_gaze_size(.34F, extent, 8);
        for (unsigned step = 0; step <= 1000; ++step) {
            const auto start = afw_gaze_start(step / 1000.F, extent, size, 8);
            expect(start + size <= extent, "Fixed AFW allocation stays inside the texture at both edges");
            expect(size == afw_gaze_size(.34F, extent, 8), "Placement never changes AFW allocation dimensions");
        }
    }
    AfwDepthEyes identity;
    identity.record(1, 20, 100, 4); identity.record(0, 10, 101, 4);
    expect(identity.lookup(10, 102, 4) == 0 && identity.lookup(20, 102, 4) == 1,
        "Explicit depth resources identify eyes independently of observation order");
    expect(identity.lookup(10, 352, 4) == UINT32_MAX && identity.lookup(10, 102, 5) == UINT32_MAX,
        "Stale and previous-session depth bindings are rejected");
    identity.forget(10);
    expect(identity.lookup(10, 102, 4) == UINT32_MAX, "Destroyed depth resources cannot identify reused addresses");
    identity.record(0, 20, 102, 4);
    expect(identity.lookup(20, 103, 4) == UINT32_MAX, "A depth buffer shared by both eyes is ambiguous");
    identity.record(1, 20, 104, 4);
    expect(identity.lookup(20, 105, 4) == UINT32_MAX, "Shared-resource ambiguity cannot clear on the next eye's observation");
    for (unsigned extent : {33U, 128U, 999U, 2259U, 4096U}) {
        Settings nr;
        nr.eye_independent_coverage = nr.nr_foveated = true; nr.nr_use_sr_foveation = false;
        nr.nr_width = .217F; nr.nr_height = .3F;
        unsigned previous_width{};
        for (unsigned step = 0; step <= 100; ++step) {
            const FoveationCenter center{step / 100.F, .5F, 1};
            const auto parameters = dlss_nr_foveation_parameters(nr, &center);
            CropGeometry wanted{};
            expect(calculate_foveation_geometry(parameters, extent, extent, extent, extent, 0, 0, wanted), "NR target geometry resolves");
            const auto region = calculate_region(nr, extent, extent, nullptr, extent, extent, &center);
            expect(region.base_x <= wanted.input_base_x && region.base_x + region.width >= wanted.input_base_x + wanted.input_width &&
                region.base_x + region.width <= extent, "Aligned AFW NR retains its complete gaze envelope");
            expect(!previous_width || previous_width == region.width, "Gaze translation keeps NR allocation dimensions stable");
            previous_width = region.width;
        }
        for (unsigned quantum : {1U, 8U, 64U}) {
            const auto size = afw_gaze_size(.217F, extent, quantum);
            for (unsigned step = 0; step <= 100; ++step) {
                const auto start = afw_gaze_start(step / 100.F, extent, size, quantum);
                FoveationParameters p; p.width = p.height = float(size) / extent;
                CropGeometry crop{};
                expect(calculate_foveation_geometry_at_center(p, {(start + size * .5F) / extent, .5F, 1},
                    extent, extent, extent * 2, extent * 2, 0, 0, crop), "Fixed AFW crop resolves at odd and even render dimensions");
                expect(crop.input_width == size && crop.output_width == size * 2 && crop.input_base_x + size <= extent,
                    "Quantized translation preserves input and output allocation extents at image boundaries");
            }
        }
    }
}

int run_d3d12_history_tests();
int run_d3d12_safety_tests();

int run_vulkan_tests(bool real=false, bool integration=false);
int run_d3d11_binding_tests();
int run_eye_identity_gpu_tests();
int run_debug_exposure_tests();
int main(int argc, char** argv) {
    const auto test_view_activity = [] {
        using namespace cheeky::foveated_dlss;
        constexpr std::uint64_t unused = 0xF00001, live = 0xF00002;
        register_stereo_view(unused); register_stereo_view(live);
        const auto generation = stereo_view_generation(live);
        const auto detail = [](std::uint64_t id) {
            for (const auto& view : stereo_view_details()) if (view.view_id == id) return view;
            return StereoViewDetail{};
        };
        expect(!detail(unused).evaluation_calls && !detail(unused).recently_evaluated,
            "Registration alone is not live evaluation activity");
        note_stereo_view_evaluation(live, 11, 1756, 1648, 3024, 2836);
        register_stereo_view(live);
        const auto observed = detail(live);
        expect(observed.evaluation_calls == 1 && observed.recently_evaluated &&
            observed.graphics_api == 11 && observed.evaluation_input_width == 1756 &&
            observed.evaluation_output_height == 2836 && !observed.has_geometry && !observed.has_eye_assignment,
            "Passthrough calls are visible without inventing geometry or eye mapping");
        expect(observed.render_width == 0, "Activity diagnostics do not change geometry used by eye mapping");
        note_stereo_view_geometry(live, 1700, 1600, 3000, 2800, {});
        expect(detail(live).evaluation_calls == 1 && detail(live).evaluations == 1,
            "Geometry observations do not double-count evaluation calls");
        Sleep(2050);
        expect(!detail(live).recently_evaluated && detail(live).last_evaluation_age_ms >= 2000,
            "Stopped evaluations become idle while retaining their lifetime count");
        unregister_stereo_view(live);
        note_stereo_view_evaluation(live, 12, 1, 1, 2, 2);
        expect(stereo_view_generation(live) == 0, "A late diagnostic call does not resurrect a released handle");
        register_stereo_view(live);
        expect(stereo_view_generation(live) != generation && !detail(live).evaluation_calls,
            "Reused handles start a fresh diagnostic generation");
        unregister_stereo_view(live); unregister_stereo_view(unused);
    };
    if (argc == 2 && std::strcmp(argv[1], "--view-activity") == 0) {
        test_view_activity(); return failures ? 1 : 0;
    }
    if (argc == 2 && (std::strcmp(argv[1], "--openxr-independent-on") == 0 ||
        std::strcmp(argv[1], "--openxr-independent-off") == 0)) {
        extern int run_openxr_independent_option_tests(bool);
        return run_openxr_independent_option_tests(std::strcmp(argv[1], "--openxr-independent-on") == 0);
    }
    if (argc == 2 && std::strcmp(argv[1], "--fg-sr-region") == 0) {
        test_fg_sr_matching_size();return failures ? 1 : 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--manual-gaze") == 0) {
        test_fg_sr_matching_size();
        test_manual_stereo_mapping();
        test_packed_alignment_coordinator(false); test_packed_alignment_coordinator(true);
        test_libovr_coordinator(); test_mono_gaze_coordinator();
        return failures ? 1 : 0;
    }

    if (argc == 2 && std::strcmp(argv[1], "--transport-geometry") == 0) {
        test_transport_guide_capacity();
        return failures ? 1 : 0;
    }
    extern int run_calibration_search_tests();
    if (argc == 2 && std::strcmp(argv[1], "--calibration-search") == 0) return run_calibration_search_tests();
    if (argc == 2 && std::strcmp(argv[1], "--libovr-policy") == 0) {
        test_libovr_geometry(); test_native_gaze_selection(); test_libovr_coordinator();
        test_libovr_calibration_ownership();
        if (!failures) std::cout << "PASS LibOVR gaze selection, validation and calibration ownership\n";
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--openvr-menu-focus") == 0) {
        test_openvr_menu_focus();
        if (!failures) std::cout << "OpenVR menu gaze focus checks passed\n";
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--hook-path") == 0) {
        test_selectable_d3d12_hook_path();
        return failures ? 1 : 0;
    }
    extern int run_retained_calibration_tests();
    extern int run_libovr_alternating_calibration_tests();
    if (argc == 2 && std::strcmp(argv[1], "--libovr-aer-calibration") == 0) return run_libovr_alternating_calibration_tests();
    extern int run_libovr_transfer_tests();
    if (argc == 2 && std::strcmp(argv[1], "--libovr-transfer") == 0) return run_libovr_transfer_tests();
    extern int run_calibration_modes_tests(bool incomplete_only = false);
    if (argc == 2 && std::strcmp(argv[1], "--calibration-incomplete") == 0) return run_calibration_modes_tests(true);
    if (argc == 2 && std::strcmp(argv[1], "--calibration-modes") == 0) return run_calibration_modes_tests();
    if (argc == 2 && std::strcmp(argv[1], "--retained-calibration") == 0) return run_retained_calibration_tests();
    if (argc == 2 && std::strcmp(argv[1], "--debug-exposure") == 0) return run_debug_exposure_tests();
    if (argc == 2 && std::strcmp(argv[1], "--openxr-input") == 0) return run_openxr_input_tests();
    extern int run_openxr_input_compatibility_tests(bool expected_il2);
    if (argc == 2 && std::strcmp(argv[1], "--openxr-input-il2") == 0) return run_openxr_input_compatibility_tests(true);
    if (argc == 2 && std::strcmp(argv[1], "--openxr-input-unrecognized") == 0) return run_openxr_input_compatibility_tests(false);
    if (argc == 2 && std::strcmp(argv[1], "--crop-calibration-dx12") == 0) return run_crop_calibration12_tests();
    if (argc == 2 && std::strcmp(argv[1], "--crop-calibration") == 0) return run_crop_calibration_tests() + run_crop_calibration12_tests();
    if (argc == 2 && std::strcmp(argv[1], "--mixed-calibration") == 0) return run_mixed_api_calibration_tests();
    if (argc == 2 && std::strcmp(argv[1], "--stereo-support") == 0)
        return run_stereo_support_tests() + run_stereo_support12_tests();
    if (argc == 2 && std::strcmp(argv[1], "--alignment-history") == 0) {
        test_auto_alignment_history(false); test_auto_alignment_history(true); test_auto_alignment();
        test_packed_alignment_coordinator(false); test_packed_alignment_coordinator(true);
        test_mono_gaze_coordinator();
        if (!failures) std::cout << "Automatic alignment history tests passed\n";
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--d3d11-bindings") == 0) return run_d3d11_binding_tests();
    if (argc == 2 && std::strcmp(argv[1], "--eye-identity-gpu") == 0) return run_eye_identity_gpu_tests();
    if (argc == 2 && std::strcmp(argv[1], "--vulkan-layer-model") == 0) return run_vulkan_tests(true,true);
    if (argc == 2 && std::strcmp(argv[1], "--vulkan-model") == 0) return run_vulkan_tests(true);
    if (argc == 2 && std::strcmp(argv[1], "--vulkan") == 0) return run_vulkan_tests();
    if (argc == 2 && std::strcmp(argv[1], "--afw-settings") == 0) {
        test_afw_dispatch_and_settings(); test_afw_projection_and_metadata();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--afw-gaze") == 0) {
        test_afw_gaze_integration(); test_afw_source_projection_coverage(); test_afw_gaze_pixel_coverage();
        if (!failures) std::cout << "AFW fixed allocation gaze tests passed\n";
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--rr-contract") == 0) {
        test_rr_contract();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--d3d12-history") == 0) return run_d3d12_history_tests();
    if (argc == 2 && std::strcmp(argv[1], "--d3d12-safety") == 0) return run_d3d12_safety_tests();
    if (argc == 3 && std::strcmp(argv[1], "--afw-runtime-file") == 0) {
        const bool supported = cheeky::foveated_dlss::known_afw_warp_file(std::filesystem::path(argv[2]).c_str());
        std::cout << (supported ? "Verified AFW warp ABI file\n" : "Unknown AFW warp ABI file\n");
        return supported ? 0 : 1;
    }
    if (argc == 2 && std::strcmp(argv[1], "--nr-lifetime") == 0) return run_nr_lifetime_tests();
    if (argc == 2 && std::strcmp(argv[1], "--nr-processing") == 0) {
        return run_nr_processing_tests();
    }
    test_native_dynamic_resolution_extent();
    if (argc == 2 && std::strcmp(argv[1], "--calibration-formats") == 0) {
        failures += run_openxr_calibration_format_tests();
        return failures ? 1 : 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "--motion-resample") == 0) {
        failures += run_motion_resample_tests();
        return failures ? 1 : 0;
    }
    test_fg_sr_matching_size();
    test_manual_stereo_mapping();
    test_center_supersampling();
    test_nr_only_center(false);
    test_nr_only_center(true);
    test_packed_alignment_coordinator();
    test_packed_alignment_coordinator(true);
    test_openvr_geometry();
    test_libovr_geometry();
    test_transport_guide_capacity();
    test_libovr_coordinator();
    test_native_gaze_selection();
    test_libovr_calibration_ownership();
    test_auto_alignment();
    test_mono_gaze_coordinator();
    test_auto_alignment_history(false);
    test_auto_alignment_history(true);
    if (argc == 2 && std::strcmp(argv[1], "--d3d12-composite") == 0) {
        failures += run_d3d12_composite_tests();
        return failures ? 1 : 0;
    }
    test_openvr_menu_focus();
    test_simulated_gaze();
    test_gaze_copy_routes();
    test_gaze_camera_projection();
    test_simulation_patterns();
    test_projection();
    test_eye_identity_ledger();
    test_eye_identity_vote_gate();
    test_eye_identity_burst();
    test_eye_order_roles();
    test_eye_identity_signals();
    test_eye_identity_gpu_decoders();
    test_geometry();
    test_sr_crop_dimensions_during_gaze();
    test_mapping_policy();
    test_packed_stereo_mapping_policy();
    test_temporal_policy();
    test_reset_policy();
    test_abi();
    cheeky::foveated_dlss::configure_d3d12_hook_path(false);
    test_core_d3d12_evaluation_is_intercepted();
    test_nested_d3d12_evaluation_is_forwarded_once();
    test_d3d12_route_names();
    test_nested_d3d12_lifecycle_scope_is_passthrough();
    test_core_d3d12_route_is_published_to_diagnostics();
    cheeky::foveated_dlss::configure_d3d12_hook_path(true);
    test_multimip_game_output_uses_single_mip_private_output();
    test_msfs_array_output_contract();
    test_streamline_private_sr_viewport();
    test_streamline_supersampling_creation();
    test_multimip_game_output_is_dlss_nr_compatible();
    test_dlss_nr_maps_right_eye_region_into_packed_output();
    test_dlss_nr_stable_crop_and_history();
    test_dlss_nr_transport_crop_fits_resource();
    test_dlss_nr_reuses_live_sr_crop_center();
    test_dlss_nr_independent_size_shares_sr_center();
    test_openxr_layer_is_retained_while_snapshot_export_is_cached();
    failures += run_debug_exposure_tests();
    failures += run_eye_calibration_tests();
    failures += run_retained_calibration_tests();
    failures += run_libovr_alternating_calibration_tests();
    failures += run_crop_calibration12_tests();
    failures += run_stereo_support_tests();
    failures += run_stereo_support12_tests();
    failures += run_mixed_api_calibration_tests();
    failures += run_openxr_input_tests();
    failures += run_openxr_calibration_tests();
    failures += run_openxr_calibration_format_tests();
    failures += run_nr_processing_tests();
    test_afw_dispatch_and_settings();
    test_afw_projection_and_metadata();
    test_afw_gaze_integration();
    test_afw_source_projection_coverage();
    test_afw_gaze_pixel_coverage();
    failures += run_d3d12_history_tests();
    failures += run_d3d12_safety_tests();
    if (failures != 0) {
        std::cerr << failures << " test(s) failed\n";
        return 1;
    }
    std::cout << "All Cheeky tests passed\n";
    return 0;
}

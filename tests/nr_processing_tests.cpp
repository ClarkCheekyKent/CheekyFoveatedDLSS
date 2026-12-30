#include "dlss_nr_input.hpp"
#include "gaze_foveation.hpp"
#include "mock_ngx_parameters.hpp"
#include <iostream>
#include <stdexcept>
#include <cmath>

namespace cheeky::foveated_dlss {
// Test executable substitutes the NVIDIA evaluator; production copy/orchestration
// still records real D3D12 commands in the WARP suite.
void skip_dlss_nr_history(DlssViewId) noexcept {}
void note_dlss_nr_skipped(DlssNrRoute, const Settings&, const char*) noexcept {}
int nr_test_evaluations{};
bool nr_test_succeeds{true};
DlssNrFrame nr_test_frame{};
bool evaluate_dlss_nr(const DlssNrFrame& frame, const Settings&) noexcept {
    ++nr_test_evaluations;
    nr_test_frame = frame;
    return nr_test_succeeds && frame.color != nullptr;
}
}
namespace {
using namespace cheeky::foveated_dlss;
struct Resource { void* native{}; };
struct Tag { Resource* resource{}; };
struct Tags {
    void* seen{};
    unsigned calls{};
    bool fail{};
    static std::uint32_t submit(void* context, const Tag* tags, std::uint32_t count) {
        auto& state = *static_cast<Tags*>(context);
        state.seen = tags[0].resource->native;
        ++state.calls;
        return state.fail && count == 1U ? 1U : 0U;
    }
};
struct Parameters : NgxParameters {
    ID3D12Resource* color{};
    unsigned reset{};
    void Set(const char*, unsigned long long) override {}
    void Set(const char*, float) override {}
    void Set(const char*, double) override {}
    void Set(const char*, unsigned value) override { reset = value; }
    void Set(const char*, int) override {}
    void Set(const char*, ID3D11Resource*) override {}
    void Set(const char*, ID3D12Resource* value) override { color = value; }
    void Set(const char*, void*) override {}
    NgxResult Get(const char*, unsigned long long*) const override { return 0xBAD00005U; }
    NgxResult Get(const char*, float*) const override { return 0xBAD00005U; }
    NgxResult Get(const char*, double*) const override { return 0xBAD00005U; }
    NgxResult Get(const char*, unsigned* value) const override { *value = reset; return 1U; }
    NgxResult Get(const char*, int*) const override { return 0xBAD00005U; }
    NgxResult Get(const char*, ID3D11Resource**) const override { return 0xBAD00005U; }
    NgxResult Get(const char*, ID3D12Resource** value) const override { *value = color; return 1U; }
    NgxResult Get(const char*, void**) const override { return 0xBAD00005U; }
    void Reset() override {}
};
}
int run_nr_processing_tests() {
    using namespace cheeky::foveated_dlss;
    try {
        const auto require = [](bool value, const char* why) {
            if (!value) throw std::runtime_error(why);
        };
        // Old INIs exposed intensity up to 2, although the model saturates at 1.
        const auto saved_settings = current_settings();
        for (const auto [requested, expected] : {std::pair{2.0F, 1.0F},
                 std::pair{-1.0F, 0.0F}, std::pair{0.375F, 0.375F}}) {
            auto settings = saved_settings;
            settings.nr_intensity = requested;
            update_settings(settings);
            const auto actual = current_settings().nr_intensity;
            update_settings(saved_settings);
            require(actual == expected, "NR intensity normalization changed its effective range");
        }
        {
            auto settings = saved_settings;
            settings.nr_passes = 9U;
            settings.nr_extra_passes[0] = {false, 7U, 5.0F, -0.5F, 1.25F};
            settings.nr_extra_passes[1] = {true, 1U, std::nanf(""), 3.0F, -2.0F};
            update_settings(settings);
            const auto actual = current_settings();
            update_settings(saved_settings);
            const NrExtraPass second{false, 2U, 1.0F, 0.0F, 1.25F}, third{true, 1U, 1.0F, 2.0F, 0.0F};
            require(actual.nr_passes == max_nr_passes && actual.nr_extra_passes[0] == second &&
                actual.nr_extra_passes[1] == third, "NR pass settings were not clamped");
        }
        // A static point moves only by its raster jitter in Before color.
        // Verify all four color/MV domain combinations, including signed axes.
        for (bool before : {false, true}) for (bool jittered : {false, true})
        for (float multiplier : {-2.0F, 0.0F, 0.5F, 1.0F, 3.0F}) {
            const float previous_jitter = -0.25F / 1815.0F;
            const float current_jitter = 0.375F / 1815.0F;
            const float delta = previous_jitter - current_jitter;
            const float supplied = jittered ? delta : 0.0F;
            const float corrected = supplied * multiplier + dlss_nr_jitter_delta(previous_jitter,
                current_jitter, before, jittered, false, multiplier);
            require(std::abs(corrected - (before ? delta : 0.0F)) < 1e-8F,
                "Jitter was applied twice, omitted, or retained in stabilized After color");
            require(dlss_nr_jitter_delta(previous_jitter,current_jitter,before,jittered,true) == 0.0F,
                "Reset reused stale jitter history");
        }
        // A stored vector representing 12 render pixels must reproject the
        // same scene displacement for either guide resolution and NR order.
        for (auto processing : {1815U, 3024U}) {
            for (auto guide : {1815U, 3024U}) {
                for (auto region : {processing, 960U}) {
                    const auto rect = scale_subrect(0U, region, 0U, guide, processing);
                    for (float working_scale : {1.0F, 0.5F}) {
                        const auto working = scaled_extent(region, working_scale);
                        const auto axis = dlss_nr_motion_axis(
                            dlss_nr_ngx_motion_uv_scale(1.0F, 1815U),
                            processing, region, rect.extent);
                        const float actual_working_motion = 12.0F * axis.runtime_scale /
                            rect.extent * working;
                        const float expected = 12.0F / 1815.0F * processing / region * working;
                        require(std::abs(actual_working_motion - expected) < 0.0001F,
                            "NR motion changed with processing order, guide size or working scale");
                    }
                }
            }
        }
        const auto sl = dlss_nr_motion_axis(-1.0F, 3024U, 960U, 1601U);
        require(std::abs(0.01F * sl.runtime_scale / 1601.0F - (-0.0315F)) < 0.000001F,
            "Streamline normalized motion lost sign or crop normalization");
        const auto native = dlss_nr_motion_axis(dlss_nr_ngx_motion_uv_scale(1.0F, 1815U),
            1815U, 960U, 1601U);
        DlssNrHistory previous{80U, 160U, 960U, 904U, 3024U, 2836U, 480U, 452U,
            native.processing_pixel_scale, -1.0F};
        auto current = previous;
        current.x += 8U;
        float dx{}, dy{};
        require(dlss_nr_motion_offset(previous, current, dx, dy) &&
            std::abs(dx - 8.0F / 960.0F) < 0.000001F,
            "Moving NR crop does not reproject a stationary scene point");
        {
            // BG3's DX11 transport: a 1728x1080 region of 7824x4880 output and
            // 5216x3253 render. Following gaze, the copied guides' origin and
            // rounded extent change on almost every frame; that reset NR
            // history about every other frame and made the region shimmer.
            const DlssNrHistoryGeometry at{1152U, 720U, 7824U, 4880U, 7824U, 4880U,
                1152U, 720U, 1152U, 720U, 0U, 0U, 0U, 0U, 0U, 0U,
                5216U, 3253U, 5216U, 3253U, 1973U, 1034U, 1973U, 1034U, false, true};
            auto moved = at;
            moved.input_width = moved.depth_width = moved.motion_width = 1153U;
            moved.input_height = moved.depth_height = moved.motion_height = 721U;
            moved.motion_copy_x = moved.depth_copy_x = 1978U;
            moved.motion_copy_y = moved.depth_copy_y = 1040U;
            const auto base = dlss_nr_history_signature(7U, at);
            require(dlss_nr_history_signature(7U, moved) == base,
                "Moving a transport NR region must keep its history");
            auto resized = at; resized.depth_full_width = 5000U;
            auto processing = at; processing.processing_width = 3912U;
            auto jittered = at; jittered.motion_vectors_jittered = true;
            require(dlss_nr_history_signature(7U, resized) != base &&
                dlss_nr_history_signature(7U, processing) != base &&
                dlss_nr_history_signature(7U, jittered) != base && dlss_nr_history_signature(8U, at) != base,
                "Full-view, processing, jitter and settings changes must still reset NR history");
            // Full-view guides are unchanged: every geometry field still counts.
            const auto legacy = [](std::uint64_t s, const DlssNrHistoryGeometry& g) {
                for (const auto d : {g.input_width, g.input_height, g.output_width, g.output_height,
                        g.processing_width, g.processing_height, g.depth_width, g.depth_height,
                        g.motion_width, g.motion_height, g.color_base_x, g.color_base_y,
                        g.depth_base_x, g.depth_base_y, g.motion_base_x, g.motion_base_y}) {
                    s ^= d; s *= 1099511628211ULL;
                }
                s ^= g.motion_vectors_jittered ? 1U : 0U;
                for (const auto d : {g.motion_full_width, g.motion_full_height, g.depth_full_width,
                        g.depth_full_height, g.motion_copy_x, g.motion_copy_y, g.depth_copy_x, g.depth_copy_y}) {
                    s *= 1099511628211ULL; s ^= d;
                }
                return s;
            };
            auto full_view = at; full_view.color_is_region = false;
            auto full_view_moved = moved; full_view_moved.color_is_region = false;
            require(dlss_nr_history_signature(7U, full_view) == legacy(7U, full_view) &&
                dlss_nr_history_signature(7U, full_view_moved) == legacy(7U, full_view_moved) &&
                dlss_nr_history_signature(7U, full_view) != dlss_nr_history_signature(7U, full_view_moved),
                "Full-view NR guides must keep their previous history signature");
        }
        {
            MockNgxParameters missing;
            { NgxNrInputSubstitution unchanged(&missing, nullptr, nullptr, true); }
            require(missing.values.empty(), "NR fallback invented missing host parameters");
        }
        {
            CropGeometry cached{};
            cached.input_width = 64U;
            cached.input_height = 64U;
            const FoveationCenter center{0.8F, 0.3F};
            ScopedCoordinatedCrop scope{987U, cached, true, &center};
            CropGeometry actual{};
            FoveationCenter actual_center{};
            bool reset{};
            require(calculate_coordinated_crop(Settings{}, 987U, nullptr,
                128U, 128U, 256U, 256U, 0U, 0U, actual, reset, nullptr, &actual_center),
                "Before NR cached crop rejected");
            require(reset && actual.input_width == 64U && actual_center.u == center.u &&
                actual_center.v == center.v, "Before NR cached crop lost upstream resolved center");
        }
        // Fake SR checks the production substitution through normal, fallback,
        // and exception exits. Pointer tokens are never dereferenced.
        Parameters parameters;
        auto* original = reinterpret_cast<ID3D12Resource*>(std::uintptr_t{1U});
        auto* processed = reinterpret_cast<ID3D12Resource*>(std::uintptr_t{2U});
        parameters.color = original;
        parameters.reset = 7U;
        for (int exit = 0; exit < 3; ++exit) {
            try {
                const auto sr = [&]() {
                    NgxNrInputSubstitution scope{&parameters, original, processed, true};
                    require(parameters.color == processed && parameters.reset == 1U,
                        "SR did not receive processed color and reset");
                    if (exit == 1) return;
                    if (exit == 2) throw 1;
                };
                sr();
            } catch (int) {}
            require(parameters.color == original && parameters.reset == 7U,
                "Parameter substitution leaked through an evaluation exit");
        }
        {
            NgxNrInputSubstitution fallback{&parameters, original, nullptr, false};
            require(parameters.color == original && parameters.reset == 7U, "Fallback changed original inputs");
        }
        for (bool failure : {false, true}) {
            std::array<Resource, 4U> resources{};
            std::array<Tag, 4U> tags{};
            resources[0].native = original;
            Tags submitted{original, 0U, failure};
            {
                NrTagSubstitution<Resource, Tag> scope{resources, tags, &Tags::submit, &submitted};
                require(scope.apply(processed) == !failure, "Tag failure did not select original input");
                require(submitted.seen == (failure ? original : processed), "Wrong color tag during evaluation");
                require(resources[0].native == original, "Host tag cache was mutated");
            }
            require(submitted.seen == original && submitted.calls == 2U,
                "Original tags not restored exactly once");
        }
        Settings settings;
        require(settings.nr_processing_order == NrProcessingOrder::after_upscaling,
            "Default order changed");
        require(nr_processing_order(2U) == NrProcessingOrder::universal && nr_processing_order(3U) == NrProcessingOrder::after_upscaling &&
            nr_processing_order(~0U) == NrProcessingOrder::after_upscaling, "Invalid order accepted");
        settings.nr_working_scale = 0.37F;
        settings.nr_processing_order = NrProcessingOrder::before_upscaling;
        update_settings(settings);
        require(current_settings().nr_working_scale == 0.37F, "Order update changed saved scale");
        {
            // Without game DLSS inputs the effective settings fall back; saved ones do not change.
            auto fallback = settings;
            fallback.nr_enabled = true;
            fallback.fg.center_method = cheeky_fg_dlss;
            fallback.fg.peripheral_method = cheeky_fg_dlss_vectors_simple;
            update_settings(fallback);
            require(!universal_nr_requested() && current_settings().nr_enabled, "Game NR location fell back without a host request");
            set_game_input_fallback(true, true);
            const auto effective = universal_nr_settings();
            require(universal_nr_requested() && nr_universal_active(effective) && !current_settings().nr_enabled,
                "Missing game DLSS must run NR at the headset output and idle the game NR paths");
            require(effective.fg.center_method == cheeky_fg_optical_flow &&
                effective.fg.peripheral_method == cheeky_fg_optical_simple,
                "Game-guide FG methods must run on plain optical flow");
            const auto saved = configured_settings();
            require(saved.nr_processing_order == NrProcessingOrder::before_upscaling &&
                saved.fg.center_method == cheeky_fg_dlss && saved.fg.peripheral_method == cheeky_fg_dlss_vectors_simple,
                "The fallback changed saved settings");
            set_game_input_fallback(true, false);
            require(!universal_nr_requested() && universal_nr_settings().fg.center_method == cheeky_fg_optical_flow,
                "A resolution fallback must not move NR");
            set_game_input_fallback(false, false);
            require(!universal_nr_requested() && universal_nr_settings().fg.center_method == cheeky_fg_dlss,
                "Clearing the fallback must restore the saved choices");
            for (unsigned m = 0; m <= cheeky_fg_previous; ++m)
                require(cheeky_fg_needs_game(cheeky_fg_without_game(m)) == false &&
                    (cheeky_fg_without_game(m) == m) == !cheeky_fg_needs_game(m) &&
                    (!cheeky_fg_shader(m) || !cheeky_fg_shader(cheeky_fg_without_game(m)) ||
                        m == cheeky_fg_dlss || cheeky_fg_interpolation(m) == cheeky_fg_interpolation(cheeky_fg_without_game(m))),
                    "Optical flow fallback must keep the interpolation");
            update_settings(settings);
        }
        settings.nr_foveated = false;
        settings.nr_layout.game_warp = false;
        for (auto order : {NrProcessingOrder::before_upscaling, NrProcessingOrder::after_upscaling}) {
            settings.nr_processing_order = order;
            const auto resolution = dlss_nr_processing_resolution(order, 1600U, 1200U, 3200U, 2400U);
            require(resolution.width == (order == NrProcessingOrder::before_upscaling ? 1600U : 3200U),
                "Incorrect processing resolution");
            for (float scale : {0.1F, 0.8F, 1.0F}) {
                settings.nr_working_scale = scale;
                DlssNrGeometry geometry;
                require(calculate_dlss_nr_geometry(settings, resolution.width, resolution.height, geometry),
                    "Valid dimensions rejected");
                require(geometry.working_width == static_cast<unsigned>(resolution.width * scale) &&
                    geometry.working_height == static_cast<unsigned>(resolution.height * scale),
                    "Working scale uses wrong resolution");
            }
        }
        settings.nr_working_scale = 1.0F;
        DlssNrGeometry unaligned;
        require(calculate_dlss_nr_geometry(settings, 1815U, 1702U, unaligned) &&
            unaligned.working_width == 1815U && unaligned.working_height == 1702U,
            "Full-frame NR at scale 1 must preserve unaligned input pixels");
        settings.nr_working_scale = 0.5F;
        require(calculate_dlss_nr_geometry(settings, 1815U, 1702U, unaligned) &&
            unaligned.working_width == 908U && unaligned.working_height == 851U,
            "NR working dimensions must round to the nearest pixel without alignment");
        require(scaled_extent(100U, 0.1F) == 32U, "NR minimum working dimension changed");
        const auto depth = scale_subrect(400U, 800U, 19U, 1600U, 1600U);
        const auto low_mv = scale_subrect(400U, 800U, 31U, 1600U, 1600U);
        const auto output_mv = scale_subrect(400U, 800U, 37U, 3200U, 1600U);
        require(depth.base == 419U && depth.extent == 800U && low_mv.base == 431U &&
            output_mv.base == 837U && output_mv.extent == 1600U,
            "Independent guide origins or output-resolution MV mapping lost");
        require(scale_subrect(0U, 1U, 0U, 0U, 0U).extent == 0U, "Empty guide mapping accepted");
        settings.nr_foveated = true;
        settings.nr_width = 0.5F; settings.nr_height = 0.5F;
        CropGeometry shared{};
        shared.input_base_x = 800U; shared.input_base_y = 0U;
        shared.input_width = 800U; shared.input_height = 600U;
        const auto region = calculate_region(settings, 1600U, 1200U, &shared, 1600U, 1200U);
        require(region.base_x == 800U && region.base_y == 0U && region.width == 800U,
            "NR lost coordinated crop center");
        require(dlss_nr_input_history_reset(100U, NrProcessingOrder::before_upscaling, true, 1600, 1200),
            "First processed input did not reset history");
        require(!dlss_nr_input_history_reset(100U, NrProcessingOrder::before_upscaling, true, 1600, 1200),
            "Stable input resets history");
        require(dlss_nr_input_history_reset(100U, NrProcessingOrder::before_upscaling, false, 1600, 1200),
            "Failure fallback did not reset history");
        require(!dlss_nr_input_history_compatible(100U, NrProcessingOrder::before_upscaling, true, 1600, 1200),
            "Fallback history reused for NR");
        require(dlss_nr_input_history_reset(101U, NrProcessingOrder::before_upscaling, true, 1600, 1200),
            "Second eye inherited first eye history");
        require(dlss_nr_input_history_compatible(100U, NrProcessingOrder::before_upscaling, false, 1600, 1200),
            "Second eye changed first eye history");
        require(!dlss_nr_input_history_reset(100U, NrProcessingOrder::after_upscaling, false, 1600, 1200),
            "Order switch after raw fallback reset SR history");
        require(dlss_nr_input_history_reset(101U, NrProcessingOrder::before_upscaling, true, 1500, 1200),
            "Dynamic resolution did not reset SR history");
        require(dlss_nr_input_history_reset(101U, NrProcessingOrder::after_upscaling, false, 1500, 1200),
            "Processed Before to After did not reset SR history");
        require(!dlss_nr_input_history_reset(101U, NrProcessingOrder::after_upscaling, false, 1500, 1200),
            "Processed Before to After reset more than once");
        for (const auto order : {NrProcessingOrder::after_upscaling, NrProcessingOrder::before_upscaling}) {
            require(dlss_nr_input_history_compatible(102U, order, false, 100, 100),
                "Unrecorded original input needs no additional reset");
        }
        for (unsigned i = 0; i < 4; ++i) {
            const auto order = i % 2 ? NrProcessingOrder::before_upscaling : NrProcessingOrder::after_upscaling;
            require(!dlss_nr_input_history_reset(102U, order, false, 100 + i, 100 + i),
                "Original input reset on first frame, order or dimension change");
        }
        require(dlss_nr_input_history_reset(102U, NrProcessingOrder::before_upscaling, true, 103, 103),
            "Original to processed Before input did not reset");
        require(!dlss_nr_input_history_reset(101U, NrProcessingOrder::before_upscaling, false, 200, 200),
            "Another processed view contaminated original input history");
        require(!dlss_nr_input_history_reset(102U, NrProcessingOrder::before_upscaling, true, 103, 103),
            "Another raw view contaminated processed input history");
        require(dlss_nr_input_history_reset(102U, NrProcessingOrder::before_upscaling, false, 103, 103),
            "Disabling NR or failed substitution did not reset processed input");
        require(!dlss_nr_input_history_reset(102U, NrProcessingOrder::before_upscaling, false, 104, 104),
            "Repeated disabled/failed frame reset original input");
        release_dlss_nr_inputs();
        settings = Settings{};
        update_settings(settings);
        const int calls = nr_test_evaluations;
        require(prepare_dlss_nr_input({}, settings) == nullptr && nr_test_evaluations == calls,
            "Disabled NR evaluated");
        settings.nr_enabled = true;
        require(prepare_dlss_nr_input({}, settings) == nullptr && nr_test_evaluations == calls,
            "After mode executed before SR");
        settings.nr_processing_order = NrProcessingOrder::before_upscaling;
        require(prepare_dlss_nr_input({}, settings) == nullptr && nr_test_evaluations == calls + 1,
            "Invalid before frame did not report exactly one failed attempt");
        std::cout << "NR processing contract tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "NR contract: " << error.what() << '\n';
        return 1;
    }
}

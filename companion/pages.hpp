#pragma once
// The one list of Cheeky's settings and where they appear: page, section, and
// when a control does something. Data only, so a menu needs no code of its own
// per setting. Which of them are debug-only is decided in uevr/settings_io.cpp.
#include "../shared/fg_methods.hpp"
#include "../shared/cheeky_nr_universal.hpp"
#include "../shared/performance_overlay.hpp"
#include "../uevr/settings_io.hpp"
#include <map>
#include <span>
#include <string>
#include <vector>

namespace cheeky::companion {
using Values = std::map<std::string, double, std::less<>>;
inline double value_of(const Values& values, std::string_view key) {
    const auto found = values.find(key);
    return found == values.end() ? 0 : found->second;
}
inline bool is_on(const Values& values, std::string_view key) { return value_of(values, key) != 0; }
inline unsigned method_of(const Values& values, std::string_view key) { return static_cast<unsigned>(value_of(values, key)); }

// What is known about the game, kept beside the settings under names with "@".
namespace fact {
inline constexpr char live[] = "@live", // The game answers.
    fov_crop_preview_status[] = "@fov_crop_preview_status",
    native_vr[] = "@native_vr",
    game_dlss[] = "@game_dlss",
    sr[] = "@sr", rr[] = "@rr", // The presets that apply; both if the game has not shown which it uses.
    dx11[] = "@dx11", hdr[] = "@hdr", // Seen now or the last time. Absent: no, or not known.
    d3d12_dlss[] = "@d3d12_dlss", vulkan_dlss[] = "@vulkan_dlss", vulkan_submission[] = "@vulkan_submission",
    uevr[] = "@uevr", // UEVR makes it a VR game.
    afw[] = "@afw", // As above, and UEVR's AFW rendering is on, or may be when the game does not run.
    quad[] = "@quad", // The running game draws separate center views.
    quad_fg[] = "@quad_fg", // As above, and Frame Gen works on each of them.
    quad_publication_game[] = "@quad_publication_game", // Editing a game profile.
    quad_publication_active[] = "@quad_publication_active",
    consensus_unavailable[] = "@consensus_unavailable",
    fg_guides_unavailable[] = "@fg_guides_unavailable", fg_using_optiflow[] = "@fg_using_optiflow",
    fg_center_fallback[] = "@fg_center_fallback", fg_periphery_fallback[] = "@fg_periphery_fallback",
    full_crop[] = "@full_crop"; // Automatic eye calibration has arrived at the full search.
inline std::string view(int number) { return "@view" + std::to_string(number); } // The role of view 1 to 8; absent: no such view.
}

struct Option {
    int value;
    const wchar_t* label;
    bool game_dlss{}; // Works only with what the game gives its own DLSS.
    bool (*hidden)(const Values&){};
    bool (*disabled)(const Values&){};
};
inline bool option_enabled(const Option& option, const Values& values) {
    return !option.disabled || !option.disabled(values);
}
// fold: opens and closes the rows that name it. info: something to read, not to
// change. button: the key is a command for the game, up to a "#".
enum class RowKind { heading, note, toggle, slider, choice, fold, info, button };
enum class Unit { percent, times, milliseconds, offset, degrees, pixels };
struct Row {
    RowKind kind{};
    const char* key{}; // A setting, unless `read` or the kind says otherwise. Used by one row only.
    const wchar_t* label{L""};
    const wchar_t* help{L""};
    float low{}, high{}, step{};
    Unit unit{};
    std::span<const Option> options{};
    bool (*visible)(const Values&){};
    bool game_dlss{}; // As in Option, for the whole row.
    bool with_view{}; // Sits under the picture of one eye's view where there is room.
    const char* fold{}; // The fold this row is in.
    // For a control that is one part of a setting, or changes several.
    int (*read)(const Values&){};
    void (*write)(Values&, int){};
    const wchar_t* button{}; // The text on the button.
    int view{}; // The separate view this row gives a role.
    bool debug{}; // Adds to debug_only_setting.
};
inline double row_value(const Row& row, const Values& values) { return row.read ? row.read(values) : value_of(values, row.key); }
inline bool debug_only(const Row& row) { return row.debug || (row.key && foveated_dlss::debug_only_setting(row.key)); }
inline std::vector<Option> offered(const Row& row, const Values& values, bool game_dlss) {
    std::vector<Option> options;
    for (const auto& option : row.options) {
        bool taken{}; // Each role belongs to one view.
        for (int other = 1; row.view && option.value && other <= 8; ++other)
            taken |= other != row.view && value_of(values, fact::view(other)) == option.value;
        if (!taken && (game_dlss || !option.game_dlss) && !(option.hidden && option.hidden(values))) options.push_back(option);
    }
    return options;
}
// A single remaining choice is nothing to choose.
inline bool is_shown(const Row& row, const Values& values, bool game_dlss) {
    return (foveated_dlss::debug_controls || !debug_only(row)) && (!row.fold || is_on(values, row.fold)) && (!row.view || values.contains(fact::view(row.view))) && (!row.visible || row.visible(values)) &&
        (game_dlss || !row.game_dlss) && (row.kind != RowKind::choice || offered(row, values, game_dlss).size() > 1);
}
// What Cheeky runs in a game without DLSS, as without_game_inputs in src/settings.hpp.
inline void use_optiflow(Values& values) {
    for (const auto* key : {"FgCenterMethod", "FgPeripheralMethod"})
        if (const auto found = values.find(key); found != values.end()) found->second = cheeky_fg_without_game(static_cast<unsigned>(found->second));
}
inline Values without_game_dlss(Values values, bool fg=true) {
    if(fg)use_optiflow(values);
    if (const auto found = values.find("NrProcessingOrder"); found != values.end()) found->second = 2;
    if (const auto found = values.find("NrUniversalMotion"); found != values.end() && found->second == 1) found->second = 0;
    return values;
}

namespace choices {
inline constexpr Option fov_crop_mode[]{{0, L"Simple"}, {1, L"Advanced"}};
inline constexpr Option center_preset[]{{0, L"Game default"}, {5, L"E (fastest)"}, {10, L"J"}, {11, L"K"}, {12, L"L"}, {13, L"M"}};
inline constexpr Option periphery_preset[]{{5, L"E (fastest)"}, {10, L"J"}, {11, L"K"}, {12, L"L"}, {13, L"M"}};
inline constexpr Option multiplier[]{{2, L"2x"}, {3, L"3x"}, {4, L"4x"}};
inline constexpr Option rr_preset[]{{0, L"Game default"}, {4, L"D"}, {5, L"E"}, {6, L"F"}};
// Type and interpolation together make one method number; see fg_methods.hpp.
inline bool vulkan_headset(const Values& v) { return is_on(v,fact::vulkan_submission); }
inline bool fg_guides_unavailable(const Values& v) { return vulkan_headset(v) || is_on(v,fact::fg_guides_unavailable); }
inline constexpr Option fg_center_type[]{{0, L"DLSS-G", false, nullptr, fg_guides_unavailable},
    {1, L"DLSS Vectors", false, nullptr, fg_guides_unavailable}, {2, L"Optiflow"},
    {3, L"Optiflow + Depth", false, nullptr, fg_guides_unavailable}};
inline constexpr Option fg_periphery_type[]{{0, L"DLSS-G", false, [](const Values& v) { return is_on(v, fact::quad_fg); }, fg_guides_unavailable},
    {1, L"DLSS Vectors", false, nullptr, fg_guides_unavailable}, {2, L"Optiflow"},
    {3, L"Optiflow + Depth", false, nullptr, fg_guides_unavailable}, {4, L"Previous frame"}};
inline constexpr Option fg_interpolation[]{{0, L"Simple warping"}, {1, L"Bidirectional"}, {2, L"Confidence-guided"}, {3, L"Confidence-guided, fast"}};
inline constexpr Option dlssg_preset[]{{1, L"A"}, {2, L"B"}, {3, L"C (Lite)"}};
inline constexpr Option flow_speed[]{{0, L"Quality"}, {1, L"Medium"}, {2, L"Fast"}};
inline constexpr Option quarter[]{{25, L"25%"}, {50, L"50%"}, {75, L"75%"}, {100, L"100%"}};
inline constexpr Option refresh[]{{0, L"Automatic"}, {60, L"60 Hz"}, {72, L"72 Hz"}, {75, L"75 Hz"}, {80, L"80 Hz"}, {90, L"90 Hz"}, {100, L"100 Hz"},
    {120, L"120 Hz"}, {144, L"144 Hz"}, {165, L"165 Hz"}, {180, L"180 Hz"}, {200, L"200 Hz"}, {240, L"240 Hz"}, {360, L"360 Hz"}};
inline constexpr Option nr_location[]{{2, L"Headset image (Universal)", false, [](const Values& v) { return is_on(v, fact::native_vr); }},
    {1, L"Game, before upscaling", true}, {0, L"Game, after upscaling", true}};
inline constexpr Option nr_motion[]{{0, L"Optical flow"}, {1, L"Game vectors", true, vulkan_headset}, {2, L"None"}};
inline constexpr Option nr_depth[]{{0, L"Automatic"}, {1, L"Game depth"}, {2, L"None"}};
inline constexpr Option packing[]{{0,L"Separate eyes"}, {1,L"Packed stereo"}, {2,L"Packed quad"}};
inline constexpr Option orientation[]{{0,L"Side by side"}, {1,L"Top / bottom"}};
inline constexpr Option periphery_scale[]{{0,L"25%"}, {1,L"50%"}, {2,L"100%"}};
inline constexpr Option spatial[]{{0,L"Simple Focus Area"}, {1,L"Warp around Gaze"}};
inline constexpr Option nr_preset[]{{0, L"Default"}, {1, L"A (Original)"}, {2, L"B (Faster)"}};
inline constexpr Option nr_style[]{{0, L"Standard"}, {1, L"Natural"}, {2, L"Cinematic"}};
inline constexpr Option passes[]{{1, L"1"}, {2, L"2"}, {3, L"3"}};
inline constexpr Option center_mode[]{{0, L"Fixed"}, {1, L"Eye tracking"}, {2, L"Simulated", false, [](const Values&) { return !foveated_dlss::debug_controls; }}};
inline constexpr Option overlay[]{{0, L"Off"}, {1, L"Compact"}, {2, L"Detailed"}, {3, L"Full"}};
inline constexpr Option pattern[]{{0, L"Figure eight (8 s)"}, {1, L"Slow sweep (20 s)"}, {2, L"Jump every 2 s"}, {3, L"Jump every 8 s"}, {4, L"Tracking loss"}, {5, L"Hold center"}};
inline bool consensus_unavailable(const Values& v) { return is_on(v, fact::consensus_unavailable); }
inline constexpr Option eye_identity[]{
    {0, L"Consensus", false, nullptr, consensus_unavailable}, {1, L"Marker (Legacy)"}, {2, L"Manual"}};
inline constexpr Option marker_method[]{{0, L"Automatic"}, {1, L"Standard corners"}, {2, L"Timing tolerant corners"}, {3, L"Full crop search"}};
inline constexpr Option learned[]{{0, L"Nothing yet"}, {1, L"Standard corners"}, {2, L"Timing tolerant corners"}, {3, L"Full crop search"}};
inline constexpr Option view_role[]{{0, L"Not assigned"}, {1, L"Periphery, left"}, {2, L"Periphery, right"}, {3, L"Center, left"}, {4, L"Center, right"}};
inline constexpr Option release[]{{5, L"Nothing, never held"}, {0, L"FG is submitted"}, {4, L"4 ms after that"}, {8, L"Color is captured"}, {1, L"GPU preparation"},
    {2, L"FG is finished"}, {6, L"First new frame is shown"}, {7, L"Second new frame is shown"}, {3, L"All new frames are shown"}};
inline constexpr Option queue[]{{2, L"Shared"}, {1, L"Separate"}};
inline constexpr Option nr_depth_direction[]{{0, L"From the game"}, {1, L"Normal"}, {2, L"Reversed"}};
}

// Controls that are a part of a setting, or change several.
namespace parts {
inline int read_periphery_scale(const Values& v) { return static_cast<int>(value_of(v, "FgPeripheralPercent")); }
inline void write_periphery_scale(Values& v, int percent) { v["FgPeripheralPercent"] = percent; }
inline constexpr char center[] = "FgCenterMethod", periphery[] = "FgPeripheralMethod";
inline int fg_type(unsigned method) { return method == cheeky_fg_dlss ? 0 : method == cheeky_fg_previous ? 4 : static_cast<int>(method - 1) / 4 + 1; }
inline int fg_interpolation(unsigned method) { return cheeky_fg_shader(method) ? static_cast<int>(method - 1) % 4 : 2; }
inline unsigned fg_method(int type, int interpolation) {
    return type == 0 ? cheeky_fg_dlss : type == 4 ? cheeky_fg_previous : static_cast<unsigned>((type - 1) * 4 + interpolation + 1);
}
template<const char* key> int read_type(const Values& v) { return fg_type(method_of(v, key)); }
template<const char* key> int read_interpolation(const Values& v) { return fg_interpolation(method_of(v, key)); }
template<const char* key> void write_type(Values& v, int type) { v[key] = fg_method(type, read_interpolation<key>(v)); }
template<const char* key> void write_interpolation(Values& v, int interpolation) { v[key] = fg_method(read_type<key>(v), interpolation); }

template<int pass> std::string pass_key(const char* name) { return "NrPass" + std::to_string(pass) + name; }
template<int pass> int read_same(const Values& v) { return is_on(v, pass_key<pass>("SameAsPass1")); }
// A pass that gets a look of its own starts from the first one's.
template<int pass> void write_same(Values& v, int same) {
    v[pass_key<pass>("SameAsPass1")] = same;
    if (!same) for (const auto* name : {"Style", "Intensity", "LocalStructureStrength", "LocalToneStrength"})
        v[pass_key<pass>(name)] = value_of(v, std::string("Nr") + name);
}

// Eye identity method: 0 consensus of the checks, 1 markers, 2 manual order.
// Manual wins over markers, as at run time.
inline int read_eye_identity(const Values& v) {
    return is_on(v, "ManualStereoMapping") ? 2 :
        is_on(v, "EyeMarkerCalibration") || choices::consensus_unavailable(v) ? 1 : 0;
}
inline void write_eye_identity(Values& v, int method) {
    v["ManualStereoMapping"] = method == 2;
    v["EyeMarkerCalibration"] = method == 1;
}
}

namespace shown {
using V = const Values&;
inline bool quad(V v) { return is_on(v, fact::quad); }
inline bool not_quad(V v) { return !quad(v); }
inline bool fov_crop(V v) { return v.contains("FovCropHorizontal") && !is_on(v, fact::native_vr) && !quad(v); }
inline bool simple_fov_crop(V v) { return fov_crop(v) && !is_on(v, "FovCropAdvanced"); }
inline bool advanced_fov_crop(V v) { return fov_crop(v) && is_on(v, "FovCropAdvanced"); }
inline bool fov_crop_preview(V v) { return fov_crop(v) && is_on(v, fact::live) &&
    (is_on(v, "FovCropPreview") || value_of(v, fact::fov_crop_preview_status) == static_cast<unsigned>(cheeky::fov_crop::PreviewStatus::available)); }
inline bool fov_crop_preview_unavailable(V v) { return fov_crop(v) && is_on(v, fact::live) &&
    value_of(v, fact::fov_crop_preview_status) == static_cast<unsigned>(cheeky::fov_crop::PreviewStatus::incompatible); }
inline bool fov_crop_preview_layer_limit(V v) { return fov_crop(v) && is_on(v, fact::live) &&
    value_of(v, fact::fov_crop_preview_status) == static_cast<unsigned>(cheeky::fov_crop::PreviewStatus::layer_limit); }
inline bool fov_crop_preview_upload_failed(V v) { return fov_crop(v) && is_on(v, fact::live) &&
    value_of(v, fact::fov_crop_preview_status) == static_cast<unsigned>(cheeky::fov_crop::PreviewStatus::upload_failed); }
inline bool sr_preset(V v) { return is_on(v, fact::sr); }
inline bool rr_preset(V v) { return is_on(v, fact::rr); }
inline bool peripheral_dlss(V v) { return is_on(v, "PeripheralDlaa"); }
inline bool peripheral_sr(V v) { return peripheral_dlss(v) && sr_preset(v); }
inline bool peripheral_rr(V v) { return peripheral_dlss(v) && rr_preset(v); }
inline bool not_dx11(V v) { return !is_on(v, fact::dx11); }
inline bool lower_dlss_hook(V v) { return is_on(v, fact::d3d12_dlss) || (not_dx11(v) && !is_on(v, fact::vulkan_dlss)); }
inline bool directx_headset(V v) { return !choices::vulkan_headset(v); }
inline bool manual_multiplier(V v) { return !is_on(v, "FgAutoMultiplier") || choices::vulkan_headset(v); }
inline bool quad_fg(V v) { return is_on(v, fact::quad_fg); }
inline bool not_quad_fg(V v) { return !quad_fg(v); }
// With separate center views, the outer ones always are the periphery.
inline bool fg_foveated(V v) { return is_on(v, "FgFoveated") || quad_fg(v); }
inline bool quad_publication_game(V v) { return is_on(v, fact::quad_publication_game); }
inline bool quad_publication_scale(V v) {
    return is_on(v, fact::quad_publication_active) || (quad_publication_game(v) && is_on(v, "QuadPublication"));
}
inline bool fg_periphery_scale(V v) { return fg_foveated(v) || quad_publication_scale(v); }
inline bool fg_region(V v) { return fg_foveated(v) && !quad_fg(v); }
inline bool fg_own_region(V v) { return fg_region(v) && !is_on(v, "FgMatchSrRegion"); }
inline bool dlssg(V v) { return method_of(v, "FgCenterMethod") == 0 || (fg_foveated(v) && method_of(v, "FgPeripheralMethod") == 0); }
inline bool center_shader(V v) { return !is_on(v,fact::fg_center_fallback)&&cheeky_fg_shader(method_of(v, "FgCenterMethod")); }
inline bool periphery_shader(V v) { return fg_foveated(v)&&!is_on(v,fact::fg_periphery_fallback)&&cheeky_fg_shader(method_of(v, "FgPeripheralMethod")); }
inline bool fg_using_optiflow(V v) {return is_on(v,fact::fg_using_optiflow);}
inline bool fg_directx_fallback(V v) { return fg_using_optiflow(v) && directx_headset(v); }
inline bool fg_vulkan_fallback(V v) { return fg_using_optiflow(v) && choices::vulkan_headset(v); }
inline bool fg_waiting_for_guides(V v) {
    return is_on(v,fact::fg_guides_unavailable) && !fg_using_optiflow(v) && directx_headset(v);
}
inline bool center_flow(V v) { return cheeky_fg_optical(method_of(v, "FgCenterMethod")); }
inline bool periphery_flow(V v) { return fg_foveated(v) && cheeky_fg_optical(method_of(v, "FgPeripheralMethod")); }
inline bool universal(V v) { return value_of(v, "NrProcessingOrder") == 2; }
inline bool layouts(V v) { return universal(v) && !quad(v) && directx_headset(v); }
inline bool universal_depth(V v) { return universal(v) && directx_headset(v); }
inline bool packed(V v) { return layouts(v) && value_of(v,"NrPacking") != 0; }
inline bool four_tiles(V v) { return layouts(v) && value_of(v,"NrPacking") == 2; }
inline bool game_nr_layouts(V v) { return !universal(v) && !quad(v) && !is_on(v, fact::vulkan_dlss); }
inline bool residual(V v) { return is_on(v, universal(v) ? "NrResidual" : "NrGameResidual"); }
inline bool warpable(V v) { return layouts(v) && !four_tiles(v); }
inline bool warped(V v) {
    return (warpable(v) && is_on(v,"NrWarp")) || (game_nr_layouts(v) && is_on(v,"NrGameWarp"));
}
inline bool detail_useful(V v) { return warped(v) || four_tiles(v) || value_of(v, "NrWorkingScale") < 1.0; }
inline bool preserve_detail_available(V v) { return layouts(v) && detail_useful(v); }
inline bool game_detail_available(V v) { return game_nr_layouts(v) && detail_useful(v); }
inline bool whole_eye_residual(V v) {
    return (preserve_detail_available(v) || game_detail_available(v)) && residual(v) && !four_tiles(v) && !warped(v) && !is_on(v, "NrFoveated");
}
inline bool nr_flow(V v) { return universal(v) && value_of(v, "NrUniversalMotion") == 0; }
inline bool nr_can_share(V v) { return nr_flow(v) && is_on(v, "FgEnabled") && center_flow(v); }
inline bool nr_own_flow(V v) { return nr_flow(v) && !(nr_can_share(v) && is_on(v, "NrOpticalShare")); }
inline float warp_center(V v) { return float(value_of(v, "NrWarpCore")); }
inline float warp_coverage(V v) {
    return nr_warp_coverage(warp_center(v), float(value_of(v, "NrWarpDistance")));
}
inline float warp_working_scale(V v) {
    return nr_warp_working_extent(warp_center(v), warp_coverage(v), float(value_of(v, "NrWarpStrength"))) * float(value_of(v, "NrWorkingScale"));
}
inline bool optional_crop(V v) { return !quad(v) && !warped(v) && !four_tiles(v); }
inline bool nr_foveated(V v) { return four_tiles(v) || (optional_crop(v) && is_on(v, "NrFoveated")); }
inline bool nr_own_region(V v) { return nr_foveated(v) && !is_on(v, "NrUseSrFoveation"); }
inline bool skin(V v) { return is_on(v, "NrAutomaticMask"); }
inline bool hdr(V v) { return is_on(v, fact::hdr); }
template<int pass> bool has_pass(V v) { return value_of(v, "NrPasses") >= pass; }
template<int pass> bool own_pass(V v) { return has_pass<pass>(v) && !parts::read_same<pass>(v); }
inline bool overlay(V v) { return value_of(v, "PerformanceOverlay") != 0; }
// Separate center views already are the focus area, so nothing places it.
inline bool fixed(V v) { return value_of(v, "CenterMode") == 0 && !quad(v); }
inline bool gaze(V v) { return value_of(v, "CenterMode") != 0 && !quad(v); }
inline bool simulated(V v) { return value_of(v, "CenterMode") == 2 && !quad(v); }
inline bool simulated_jump(V v) { return simulated(v) && (value_of(v, "SimulationPattern") == 2 || value_of(v, "SimulationPattern") == 3); }
// Under UEVR's AFW the area always covers both eyes, placed from UEVR's
// projections, instead of the stereo alignment.
inline bool afw(V v) { return is_on(v, fact::afw) && !quad(v); }
inline bool stereo_alignment(V v) { return !quad(v) && !afw(v); }
inline bool by_hand(V v) { return stereo_alignment(v) && !is_on(v, "AutoStereoAlignment"); }
inline bool fixed_aligned(V v) { return fixed(v) && (afw(v) || (stereo_alignment(v) && is_on(v, "AutoStereoAlignment"))); }
inline bool fixed_manual(V v) { return fixed(v) && by_hand(v); }
inline bool stereo_offset(V v) { return fixed(v) && by_hand(v); }
inline bool uevr_dx11(V v) { return is_on(v, fact::uevr) && is_on(v, fact::dx11); }
inline bool upscaling_advanced(V v) { return afw(v) || (is_on(v, fact::game_dlss) && (sr_preset(v) || lower_dlss_hook(v))); }
inline bool quad_by_hand(V v) { return quad(v) && is_on(v, "ManualQuadViewAssignment"); }
inline bool quad_automatic(V v) { return quad(v) && !is_on(v, "ManualQuadViewAssignment"); }
inline bool eyes_by_hand(V v) { return !quad(v) && is_on(v, "ManualStereoMapping"); }
inline bool eyes_measured(V v) { return !quad(v) && !is_on(v, "ManualStereoMapping"); }
inline bool calibration_state(V v) { return is_on(v, fact::live) && eyes_measured(v); }
inline bool markers(V v) { return !quad(v) && parts::read_eye_identity(v) == 1; }
inline bool consensus_unavailable(V v) { return !quad(v) && choices::consensus_unavailable(v); }
inline bool full_crop(V v) {
    return markers(v) && (value_of(v, "EyeCalibrationMethod") == 3 || (value_of(v, "EyeCalibrationMethod") == 0 && is_on(v, fact::full_crop)));
}
}

namespace rows {
constexpr Row heading(const wchar_t* label) { return {.kind = RowKind::heading, .label = label}; }
constexpr Row note(const wchar_t* text, bool (*visible)(const Values&) = nullptr) {
    return {.kind = RowKind::note, .label = text, .visible = visible};
}
constexpr Row toggle(const char* key, const wchar_t* label, const wchar_t* help = L"", bool (*visible)(const Values&) = nullptr) {
    return {.kind = RowKind::toggle, .key = key, .label = label, .help = help, .visible = visible};
}
constexpr Row slider(const char* key, const wchar_t* label, float low, float high, float step, Unit unit, const wchar_t* help = L"",
    bool (*visible)(const Values&) = nullptr) {
    return {.kind = RowKind::slider, .key = key, .label = label, .help = help, .low = low, .high = high, .step = step, .unit = unit, .visible = visible};
}
constexpr Row choice(const char* key, const wchar_t* label, std::span<const Option> options, const wchar_t* help = L"",
    bool (*visible)(const Values&) = nullptr) {
    return {.kind = RowKind::choice, .key = key, .label = label, .help = help, .options = options, .visible = visible};
}

constexpr Row fold(const char* name, const wchar_t* label) { return {.kind = RowKind::fold, .key = name, .label = label, .help = L""}; }
constexpr Row info(const char* key, const wchar_t* label, std::span<const Option> options = {}, bool (*visible)(const Values&) = nullptr) {
    return {.kind = RowKind::info, .key = key, .label = label, .help = L"", .options = options, .visible = visible};
}
constexpr Row button(const char* command, const wchar_t* label, const wchar_t* text, const wchar_t* help = L"", bool (*visible)(const Values&) = nullptr) {
    return {.kind = RowKind::button, .key = command, .label = label, .help = help, .visible = visible, .button = text};
}
// One of the views a game with quad views draws: its role to read, or to choose.
inline constexpr const wchar_t* view_names[]{L"View 1", L"View 2", L"View 3", L"View 4", L"View 5", L"View 6", L"View 7", L"View 8"};
inline constexpr const char* view_keys[]{"@view1", "@view2", "@view3", "@view4", "@view5", "@view6", "@view7", "@view8"};
inline constexpr const char* view_text_keys[]{"@view1.role", "@view2.role", "@view3.role", "@view4.role", "@view5.role", "@view6.role", "@view7.role", "@view8.role"};
constexpr Row view_text(int number) { auto row = info(view_text_keys[number - 1], view_names[number - 1], {}, shown::quad_automatic); row.view = number; return row; }
constexpr Row view_role(int number) { auto row = choice(view_keys[number - 1], view_names[number - 1], choices::view_role, L"", shown::quad_by_hand); row.view = number; return row; }

constexpr Row part(Row row, int (*read)(const Values&), void (*write)(Values&, int)) { row.read = read; row.write = write; return row; }
constexpr Row in(const char* fold, Row row) { row.fold = fold; return row; }
constexpr Row when(bool (*visible)(const Values&), Row row) { row.visible = visible; return row; }
constexpr Row debug(Row row) { row.debug = true; return row; }
constexpr Row needs_game(Row row) { row.game_dlss = true; return row; }
constexpr Row with_view(Row row) { row.with_view = true; return row; }

// Without game DLSS only the focus area is left here, which the other sections share.
inline const std::vector<Row>& upscaling() {
    static const std::vector<Row> rows{
        needs_game(toggle("Enabled", L"Foveated DLSS", L"Needs a game that uses DLSS.")),
        heading(L"Quality"),
        needs_game(when(shown::quad, note(L"This game draws separate views for the center. The center settings apply to those, and the periphery settings to the two outer views."))),
        needs_game(choice("CenterPreset", L"Center preset", choices::center_preset, L"", shown::sr_preset)),
        needs_game(choice("RrCenterPreset", L"Center preset, Ray Reconstruction", choices::rr_preset, L"", shown::rr_preset)),
        needs_game(slider("CenterSupersampling", L"Center supersampling", 1, 2, .05F, Unit::times, L"Sharper center, more GPU work.")),
        needs_game(toggle("PeripheralDlaa", L"Peripheral DLSS", L"Runs DLSS on the area around the center too.")),
        needs_game(choice("PeripheralDlaaPreset", L"Peripheral preset", choices::periphery_preset, L"", shown::peripheral_sr)),
        needs_game(choice("RrPeripheralPreset", L"Peripheral preset, Ray Reconstruction", choices::rr_preset, L"", shown::peripheral_rr)),
        needs_game(slider("PeripheralDlaaScale", L"Peripheral scale", .2F, 1, .05F, Unit::percent, L"Share of the game's DLSS input size.", shown::peripheral_dlss)),
        heading(L"Focus area"),
        slider("Width", L"Width", .2F, 1, .01F, Unit::percent, L"", shown::not_quad),
        slider("Height", L"Height", .2F, 1, .01F, Unit::percent, L"", shown::not_quad),
        slider("TransitionWidth", L"Soft edge", 0, .3F, .005F, Unit::percent, L"", shown::not_quad),
        slider("Roundness", L"Roundness", 0, 1, .05F, Unit::percent, L"Looks only; no effect on speed.", shown::not_quad),
        with_view(needs_game(toggle("AlignmentBorder", L"Show red border", L"Outlines the focus area in the headset.", shown::not_quad))),
        when(shown::upscaling_advanced, fold("@upscaling_advanced", L"Advanced")),
        in("@upscaling_advanced", slider("AfwWarpMargin", L"AFW margin per edge", 0, .25F, .01F, Unit::percent,
            L"Under UEVR's AFW the area covers both eyes. This adds room on each edge for the eye AFW warps from the other. Share of the whole image; more costs more GPU work.", shown::afw)),
        in("@upscaling_advanced", needs_game(toggle("D3D12QuadComposeWait", L"Wait for quad-view composition", L"DX12 quad views only. Turn it off to let the game continue while the four views are merged.", shown::not_dx11))),
        in("@upscaling_advanced", needs_game(toggle("FixMotionBlur", L"Fix motion-vector blur", L"Reduces smearing in DLSS with input-resolution motion vectors.", shown::sr_preset))),
        in("@upscaling_advanced", needs_game(toggle("D3D12LowerHook", L"Lower DLSS hook", L"Chooses where Cheeky catches DX12 DLSS calls. If Cheeky can't find DLSS, turn this off and restart the game.", shown::lower_dlss_hook))),
    };
    return rows;
}
inline const std::vector<Row>& frame_gen() {
    using namespace parts;
    static const std::vector<Row> rows{
        toggle("FgEnabled", L"Frame generation", L"Adds frames between the game's own. Experimental."),
        when(shown::fg_directx_fallback,note(L"Using Optiflow until stereo guides return. Your saved methods will resume automatically.")),
        when(shown::fg_vulkan_fallback,note(L"Using Optiflow because Vulkan headset submission has no stereo guides. Your preferred methods are saved.")),
        when(shown::fg_waiting_for_guides,note(L"Stereo guides are unavailable. DLSS-G, DLSS Vectors, and Optiflow + Depth need them.")),
        toggle("FgAutoMultiplier", L"Automatic multiplier", L"Moves between 2x and 4x as the load changes.", shown::directx_headset),
        choice("FgMultiplier", L"Multiplier", choices::multiplier, L"Higher multipliers lower the game's target frame rate.", shown::manual_multiplier),
        heading(L"Center"),
        when(shown::quad_fg, note(L"This game draws separate views for the center. The center settings apply to those, and the periphery settings to the two outer views.")),
        part(choice("FgCenterMethod.type", L"Type", choices::fg_center_type, L"Where the movement between two frames comes from."), read_type<center>, write_type<center>),
        part(choice("FgCenterMethod.interpolation", L"Method", choices::fg_interpolation, L"How the new frame is made from it.", shown::center_shader),
            read_interpolation<center>, write_interpolation<center>),
        choice("FgDlssgPreset", L"DLSS-G preset", choices::dlssg_preset, L"C needs version 310.9.16 or newer.", shown::dlssg),
        choice("FgResolutionPercent", L"Scale", choices::quarter),
        choice("FgOpticalCenterPreset", L"Optical flow", choices::flow_speed, L"", shown::center_flow),
        choice("FgOpticalCenterPercent", L"Optical flow resolution", choices::quarter, L"", shown::center_flow),
        heading(L"Periphery"),
        toggle("FgFoveated", L"Foveated frame generation", L"Uses a cheaper method around the center.", shown::not_quad_fg),
        part(choice("FgPeripheralMethod.type", L"Type", choices::fg_periphery_type, L"", shown::fg_foveated), read_type<periphery>, write_type<periphery>),
        part(choice("FgPeripheralMethod.interpolation", L"Method", choices::fg_interpolation, L"", shown::periphery_shader),
            read_interpolation<periphery>, write_interpolation<periphery>),
        choice("FgPeripheralPercent", L"Scale", choices::quarter, L"", shown::fg_periphery_scale),
        when(shown::quad_publication_scale, note(L"This also sets the wide-view scale in Headset.")),
        choice("FgOpticalPeripheralPreset", L"Optical flow", choices::flow_speed, L"", shown::periphery_flow),
        choice("FgOpticalPeripheralPercent", L"Optical flow resolution", choices::quarter, L"", shown::periphery_flow),
        toggle("FgMatchSrRegion", L"Use the shared focus area", L"", shown::fg_region),
        slider("FgWidth", L"Width", .2F, 1, .01F, Unit::percent, L"", shown::fg_own_region),
        slider("FgHeight", L"Height", .2F, 1, .01F, Unit::percent, L"", shown::fg_own_region),
        slider("FgXOffset", L"Horizontal offset", -.5F, .5F, .01F, Unit::offset, L"", shown::fg_own_region),
        slider("FgYOffset", L"Vertical offset", -1, 1, .01F, Unit::offset, L"", shown::fg_own_region),
        slider("FgFeather", L"Soft edge", 0, .3F, .005F, Unit::percent, L"", shown::fg_own_region),
        with_view(toggle("FgShowBorder", L"Show blue border", L"Outlines the center area in the headset.", shown::fg_foveated)),
        heading(L"Advanced"),
        choice("FgTargetRefreshHz", L"Headset refresh rate", choices::refresh, L"", shown::directx_headset),
        toggle("FgForceReflexOff", L"Force NVIDIA Reflex off", L"Applies even when frame generation is off."),
        toggle("FgExtraFrameSlots", L"Extra frame slots", L"Smoother under load; uses more video memory.", shown::directx_headset),
        heading(L"Debug"),
        choice("FgReleasePoint", L"Start the game's next frame after", choices::release),
        toggle("FgLimitGpuAhead", L"Keep the GPU from falling behind", L"Only when the next frame is never held."),
        choice("FgQueuePriority", L"GPU queue", choices::queue, L"Separate works only with optical flow."),
        toggle("FgDirectXrOutput", L"Write straight to the headset image"),
        toggle("FgNative11SkipIdentityCrop", L"Reuse whole-image eye captures", L"DX11 only."),
        toggle("FgLatencyDiagnostics", L"Latency timeline", L"Measures 1 in 17 frames and writes it to the log."),
        debug(button("copy_fg_diagnostics", L"Frame Gen diagnostics", L"Copy")),
        debug(button("mark_vram_baseline", L"Video memory baseline", L"Mark")),
    };
    return rows;
}
inline const std::vector<Row>& dlss5() {
    using namespace parts;
    static const std::vector<Row> rows{
        toggle("NrEnabled", L"DLSS 5 neural rendering", L"Needs a file from NVIDIA, which Cheeky Companion downloads."),
        choice("NrProcessingOrder", L"Apply to", choices::nr_location, L"Where DLSS 5 runs in the rendering pipeline."),
        choice("NrUniversalMotion", L"Motion Vectors", choices::nr_motion, L"", shown::universal),
        toggle("NrOpticalShare", L"Share Frame Gen's optical flow", L"Saves GPU work. Its quality is then set on the Frame Gen page.", shown::nr_can_share),
        choice("NrOpticalPreset", L"Optical flow", choices::flow_speed, L"", shown::nr_own_flow),
        choice("NrOpticalPercent", L"Optical flow resolution", choices::quarter, L"", shown::nr_own_flow),
        needs_game(choice("NrUniversalDepth", L"Depth", choices::nr_depth, L"", shown::universal_depth)),
        toggle("D3D11D3D12Transport", L"DX11 to DX12 transport", L"Runs the game's DLSS on DX12. DLSS 5 inside the game turns it on by itself.", shown::uevr_dx11),
        heading(L"Look"),
        choice("NrStyle", L"Style", choices::nr_style),
        slider("NrIntensity", L"Intensity", 0, 1, .05F, Unit::percent),
        slider("NrLocalToneStrength", L"Local tone", 0, 2, .05F, Unit::percent),
        slider("NrLocalStructureStrength", L"Local structure", 0, 2, .05F, Unit::percent),
        slider("NrColorStrength", L"Color", 0, 2, .05F, Unit::percent),
        fold("@look", L"Advanced"),
        in("@look", toggle("NrAutomaticMask", L"Automatic mask")),
        in("@look", slider("NrSkinStructureStrength", L"Skin structure", 0, 2, .05F, Unit::percent, L"", shown::skin)),
        in("@look", toggle("NrUiCorrection", L"UI correction")),
        in("@look", slider("NrPaperWhiteScale", L"HDR paper white", .05F, 8, .05F, Unit::times, L"", shown::hdr)),
        in("@look", slider("NrHdrTransferStrength", L"HDR transfer", 0, 2, .05F, Unit::percent, L"", shown::hdr)),
        heading(L"Speed"),
        choice("NrPreset", L"Model preset", choices::nr_preset, L"Preset B needs version 310.9.16 or newer."),
        slider("NrWorkingScale", L"Working scale", .1F, 1, .05F, Unit::percent,
            L"Lower values improve performance. At 50%, DLSS-NR works at half the selected width and height."),
        choice("NrPacking", L"Eye packing", choices::packing, L"Combine eye frames into one DLSS-NR call.", shown::layouts),
        choice("NrVertical", L"Eye Packing Layout", choices::orientation, L"How the eye frames are packed together into one call.", shown::packed),
        toggle("NrResidual", L"Preserve native detail", L"Applies DLSS-NR changes while retaining native detail. In Packed quad this applies to the periphery.", shown::preserve_detail_available),
        toggle("NrGameResidual", L"Preserve native detail", L"Applies DLSS-NR changes while retaining the game's original detail.", shown::game_detail_available),
        when(shown::whole_eye_residual, note(L"Uses the whole eye. Start with Working scale at 35%.")),
        choice("NrPasses", L"Model passes", choices::passes, L"Each extra pass costs about as much as the first."),
        heading(L"Second pass"),
        part(toggle("NrPass2SameAsPass1", L"Same look as the first pass", L"", shown::has_pass<2>), read_same<2>, write_same<2>),
        choice("NrPass2Style", L"Style", choices::nr_style, L"", shown::own_pass<2>),
        slider("NrPass2Intensity", L"Intensity", 0, 1, .05F, Unit::percent, L"", shown::own_pass<2>),
        slider("NrPass2LocalToneStrength", L"Local tone", 0, 2, .05F, Unit::percent, L"", shown::own_pass<2>),
        slider("NrPass2LocalStructureStrength", L"Local structure", 0, 2, .05F, Unit::percent, L"", shown::own_pass<2>),
        heading(L"Third pass"),
        part(toggle("NrPass3SameAsPass1", L"Same look as the first pass", L"", shown::has_pass<3>), read_same<3>, write_same<3>),
        choice("NrPass3Style", L"Style", choices::nr_style, L"", shown::own_pass<3>),
        slider("NrPass3Intensity", L"Intensity", 0, 1, .05F, Unit::percent, L"", shown::own_pass<3>),
        slider("NrPass3LocalToneStrength", L"Local tone", 0, 2, .05F, Unit::percent, L"", shown::own_pass<3>),
        slider("NrPass3LocalStructureStrength", L"Local structure", 0, 2, .05F, Unit::percent, L"", shown::own_pass<3>),
        heading(L"DLSS-NR Area"),
        toggle("NrDisableEyeTracking", L"Disable eye tracking for DLSS-NR", L"Keeps the DLSS-NR area fixed while the other features can still follow your eyes.",
            [](shown::V v){ return value_of(v, "CenterMode") == 1; }),
        choice("NrWarp", L"Area mode", choices::spatial, L"Warp compresses the image around the focus area. Set Focus area follows in the Headset tab to use eye tracking.", shown::warpable),
        choice("NrGameWarp", L"Area mode", choices::spatial, L"Warp compresses the image around the focus area before DLSS-NR. Eye tracking uses the Headset settings.", shown::game_nr_layouts),
        slider("NrWarpCore", L"Focus area", 0, .60F, .01F, Unit::percent,
            L"Width and height of the unwarped center. At 0%, compression begins at gaze. A smaller focus area improves performance.", shown::warped),
        slider("NrWarpDistance", L"Warp distance", 0, 1, .05F, Unit::percent,
            L"Extends processing outward from the focus. At 0%, only the focus area is processed. At 100%, the whole eye is covered. Shorter distances improve performance.", shown::warped),
        slider("NrWarpStrength", L"Warp strength", 0, 1, .05F, Unit::percent,
            L"Controls how tightly the area outside focus is compressed. At 0% the covered area is scaled uniformly. Higher strength improves performance.",
            [](shown::V v){ return shown::warped(v) && value_of(v, "NrWarpDistance") > 0; }),
        when([](shown::V v){ return shown::warped(v) && shown::warp_coverage(v) == 0; },
            note(L"Set Focus area or Warp distance above 0% to apply DLSS 5.")),
        slider("NrWarpFeather", L"Transition", 0, 1, .05F, Unit::percent,
            L"Feathers the outer edge into the original image. Performance stays the same.",
            [](shown::V v){ return shown::warped(v) && value_of(v, "NrWarpDistance") > 0; }),
        choice("NrHalfPeriphery", L"Periphery scale", choices::periphery_scale, L"Percentage of the focus tile width and height. At 100%, all four tiles are the same size. Lower values improve performance.", shown::four_tiles),
        when(shown::quad, note(L"This game draws separate views for the center. DLSS 5 runs on all of those and not on the outer ones.")),
        toggle("NrFoveated", L"Process focus only", L"Outside the crop you see the original image. Turn off to process the whole eye.", shown::optional_crop),
        toggle("NrUseSrFoveation", L"Use the shared focus area", L"", shown::nr_foveated),
        slider("NrWidth", L"Width", .2F, 1, .01F, Unit::percent, L"", shown::nr_own_region),
        slider("NrHeight", L"Height", .2F, 1, .01F, Unit::percent, L"", shown::nr_own_region),
        slider("NrTransitionWidth", L"Soft edge", 0, .3F, .005F, Unit::percent, L"", shown::nr_own_region),
        slider("NrRoundness", L"Roundness", 0, 1, .05F, Unit::percent, L"Looks only; no effect on speed.", [](shown::V v){ return shown::nr_own_region(v) && !shown::packed(v); }),
        with_view(toggle("NrAlignmentBorder", L"Outline focus area",
            L"Green marks the focus area in the headset. In Warp mode, DLSS 5 also affects the area covered by Warp distance.",
            [](shown::V v){ return shown::nr_foveated(v) || (shown::warped(v) && shown::warp_center(v) > 0); })),
        heading(L"Debug"),
        choice("NrDepthConvention", L"Depth direction", choices::nr_depth_direction),
        slider("NrMotionScaleXMultiplier", L"Motion scale, sideways", -4, 4, .05F, Unit::times),
        slider("NrMotionScaleYMultiplier", L"Motion scale, up and down", -4, 4, .05F, Unit::times),
    };
    return rows;
}
inline const std::vector<Row>& headset() {
    using namespace parts;
    constexpr auto minimum = cheeky::fov_crop::minimum_retained;
    static const std::vector<Row> rows{
        choice("CenterMode", L"Focus area follows", choices::center_mode, L"The focus follows your eyes when the headset supplies eye-tracking data. Otherwise it uses fixed placement.", shown::not_quad),
        choice("SimulationPattern", L"Simulated movement", choices::pattern, L"", shown::simulated),
        toggle("ShowNextJumpTarget", L"Show where it jumps next", L"", shown::simulated_jump),
        toggle("AutoStereoAlignment", L"Automatic stereo alignment", L"Lines the area up between both eyes.", shown::stereo_alignment),
        slider("AlignedHeightOffset", L"Height offset", -1, 1, .01F, Unit::offset, L"", shown::fixed_aligned),
        slider("HeightOffset", L"Height offset", -1, 1, .01F, Unit::offset, L"", shown::fixed_manual),
        slider("XOffset", L"Stereo offset", -1, 1, .01F, Unit::offset, L"", shown::stereo_offset),
        when(shown::fov_crop, heading(L"FOV crop")),
        choice("FovCropAdvanced", L"Controls", choices::fov_crop_mode,
            L"100% keeps the full view. Restart the game to apply the new render size. Requires compatible stereo OpenXR in DirectX 11 or 12.", shown::fov_crop),
        slider("FovCropHorizontal", L"Horizontal", minimum, 1, .01F, Unit::percent, L"", shown::simple_fov_crop),
        slider("FovCropVertical", L"Vertical", minimum, 1, .01F, Unit::percent, L"", shown::simple_fov_crop),
        slider("FovCropUp", L"Up", minimum, 1, .01F, Unit::percent, L"", shown::advanced_fov_crop),
        slider("FovCropDown", L"Down", minimum, 1, .01F, Unit::percent, L"", shown::advanced_fov_crop),
        slider("FovCropOuter", L"Outer", minimum, 1, .01F, Unit::percent, L"Keeps this much of each outward half.", shown::advanced_fov_crop),
        slider("FovCropInner", L"Inner", minimum, 1, .01F, Unit::percent, L"Keeps this much of each nose-side half, which affects binocular overlap.", shown::advanced_fov_crop),
        toggle("FovCropPreview", L"Preview crop", L"Blacks out the cropped area and flashes a red edge while you adjust the crop.", shown::fov_crop_preview),
        when(shown::fov_crop_preview_unavailable, note(L"Preview requires compatible stereo OpenXR output.")),
        when(shown::fov_crop_preview_layer_limit, note(L"The preview is waiting for two free OpenXR layers.")),
        when(shown::fov_crop_preview_upload_failed, note(L"The preview image could not be uploaded. It will retry while enabled.")),
        heading(L"Quad views"),
        when(shown::quad_publication_game, fold("@quad_advanced", L"Advanced")),
        in("@quad_advanced", toggle("QuadPublication", L"Allow quad views",
            L"Can reduce VRAM use in some games. Uses four views in DirectX 11 or 12 when supported by the OpenXR runtime. Applies the next time VR starts.",
            shown::quad_publication_game)),
        in("@quad_advanced", part(choice("FgPeripheralPercent.headset", L"Wide-view scale", choices::quarter,
            L"Scales the width and height of both wide views during play. Lower values reduce peripheral detail. Shared with Frame Gen.",
            shown::quad_publication_scale), parts::read_periphery_scale, parts::write_periphery_scale)),
        when(shown::quad, note(L"This game draws four views: a wide one and a sharp center one for each eye. Cheeky has to know which is which.")),
        info("@quad_status", L"Assignment", {}, shown::quad),
        toggle("ShowQuadViewNumbers", L"Show view numbers", L"Prints each view's number in the headset.", shown::quad),
        toggle("ManualQuadViewAssignment", L"Assign views by hand", L"Kept by view number. Check the numbers if the game changes their order.", shown::quad),
        view_text(1), view_role(1), view_text(2), view_role(2), view_text(3), view_role(3), view_text(4), view_role(4),
        view_text(5), view_role(5), view_text(6), view_role(6), view_text(7), view_role(7), view_text(8), view_role(8),
        button("quad_recalibrate", L"Automatic assignment", L"Try again", L"", shown::quad_automatic),
        button("quad_recalibrate#clear", L"Roles set by hand", L"Clear", L"", shown::quad_by_hand),
        heading(L"Eye tracking"),
        slider("GazeSmoothingMs", L"Smoothing", 0, 100, 1, Unit::milliseconds, L"", shown::gaze),
        slider("GazeHoldMs", L"Hold through blinks", 0, 1000, 10, Unit::milliseconds, L"", shown::gaze),
        slider("GazeFallbackFixedOffset", L"Height without a signal", -1, 1, .01F, Unit::offset, L"Negative is higher.", shown::gaze),
        toggle("PreviewGazeFallback", L"Show the place without a signal", L"Until the game closes.", shown::gaze),
        slider("GazeQuantizationPixels", L"Steps the area moves in", 1, 64, 1, Unit::pixels, L"", shown::gaze),
        toggle("IndependentOpenXRGaze", L"Separate eye-tracking input", L"Only for games without OpenXR input. Restart the game after changing it."),
        // Tells which eye the game's DLSS is working on. Quad views have their own section.
        heading(L"Eye calibration"),
        needs_game(part(choice("EyeMarkerCalibration", L"Eye identity method", choices::eye_identity,
            L"", shown::not_quad), read_eye_identity, write_eye_identity)),
        needs_game(note(L"Consensus is unavailable because the game's DLSS output and the headset eye images use different rectangles. Marker calibration measures the crop.", shown::consensus_unavailable)),
        needs_game(choice("EyeCalibrationMethod", L"Marker method", choices::marker_method, L"", shown::markers)),
        needs_game(toggle("ManualStereoRightFirst", L"The right eye comes first", L"The game draws the right eye before the left. Check both with the red border.", shown::eyes_by_hand)),
        needs_game(toggle("EyeCalibrationContinuous", L"Keep checking", L"Off: checks again only when the game's images change.", shown::full_crop)),
        needs_game(info("EyeCalibrationLearnedMethod", L"Learned for this game", choices::learned, shown::markers)),
        needs_game(info("@calibration", L"Now", {}, shown::calibration_state)),
        needs_game(button("calibration_recalibrate", L"Calibrate again", L"Recalibrate now", L"", shown::markers)),
        needs_game(button("calibration_forget", L"Start over", L"Reset learned", L"Forgets what worked the last time.", shown::markers)),
    };
    return rows;
}
inline const std::vector<Row>& diagnostics() {
    using namespace parts;
    static const std::vector<Row> rows{
        heading(L"Performance overlay"),
        choice("PerformanceOverlay", L"Show in the headset", choices::overlay, L"Press Alt+P in the game to cycle modes. For OpenXR games in DX11 or DX12."),
        slider("PerformanceOverlaySize", L"Size", performance_overlay_min_size, performance_overlay_max_size, 1, Unit::degrees, L"", shown::overlay),
        slider("PerformanceOverlayHeight", L"Height", -performance_overlay_max_height, performance_overlay_max_height, 1, Unit::degrees, L"Negative is lower. 0 is the middle of your view.", shown::overlay),
        slider("PerformanceOverlaySide", L"Side", -performance_overlay_max_side, performance_overlay_max_side, 1, Unit::degrees, L"Negative is left.", shown::overlay),
    };
    return rows;
}
}
}

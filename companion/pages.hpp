#pragma once
// What the companion's settings pages show. Data only: each row names a key of
// CheekyFoveatedDLSS.ini, so the app needs no code of its own per setting.
// Labels follow the in-game F8 menu (standalone/overlay_ui.cpp).
#include "../shared/fg_methods.hpp"
#include "../shared/performance_overlay.hpp"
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

struct Option {
    int value;
    const wchar_t* label;
    bool game_dlss{}; // Works only with what the game gives its own DLSS.
};
enum class RowKind { heading, note, toggle, slider, choice };
enum class Unit { percent, times, milliseconds, offset, degrees };
struct Row {
    RowKind kind{};
    const char* key{};
    const wchar_t* label{};
    const wchar_t* help{};
    float low{}, high{}, step{};
    Unit unit{};
    std::span<const Option> options{};
    bool (*visible)(const Values&){};
    bool game_dlss{}; // As in Option, for the whole row.
    bool with_view{}; // Sits under the picture of one eye's view where there is room.
};
inline std::vector<Option> offered(const Row& row, bool game_dlss) {
    std::vector<Option> options;
    for (const auto& option : row.options) if (game_dlss || !option.game_dlss) options.push_back(option);
    return options;
}
// A single remaining choice is nothing to choose.
inline bool is_shown(const Row& row, const Values& values, bool game_dlss) {
    return (!row.visible || row.visible(values)) && (game_dlss || !row.game_dlss) && (row.kind != RowKind::choice || offered(row, game_dlss).size() > 1);
}
// What Cheeky runs in a game without DLSS, as without_game_inputs in src/settings.hpp.
inline Values without_game_dlss(Values values) {
    for (const auto* key : {"FgCenterMethod", "FgPeripheralMethod"})
        if (const auto found = values.find(key); found != values.end()) found->second = cheeky_fg_without_game(static_cast<unsigned>(found->second));
    if (const auto found = values.find("NrProcessingOrder"); found != values.end()) found->second = 2;
    if (const auto found = values.find("NrUniversalMotion"); found != values.end() && found->second == 1) found->second = 0;
    return values;
}

namespace choices {
inline constexpr Option center_preset[]{{0, L"Game default"}, {5, L"E (fastest)"}, {10, L"J"}, {11, L"K"}, {12, L"L"}, {13, L"M"}};
inline constexpr Option periphery_preset[]{{5, L"E (fastest)"}, {10, L"J"}, {11, L"K"}, {12, L"L"}, {13, L"M"}};
inline constexpr Option multiplier[]{{2, L"2x"}, {3, L"3x"}, {4, L"4x"}};
inline constexpr Option fg_center[]{{0, L"DLSS-G", true},
    {1, L"DLSS Vectors: simple", true}, {2, L"DLSS Vectors: bidirectional", true}, {3, L"DLSS Vectors: confidence", true}, {4, L"DLSS Vectors: confidence, fast", true},
    {5, L"Optiflow: simple"}, {6, L"Optiflow: bidirectional"}, {7, L"Optiflow: confidence"}, {8, L"Optiflow: confidence, fast"},
    {9, L"Optiflow + Depth: simple", true}, {10, L"Optiflow + Depth: bidirectional", true}, {11, L"Optiflow + Depth: confidence", true}, {12, L"Optiflow + Depth: confidence, fast", true}};
inline constexpr Option fg_periphery[]{{0, L"DLSS-G", true},
    {1, L"DLSS Vectors: simple", true}, {2, L"DLSS Vectors: bidirectional", true}, {3, L"DLSS Vectors: confidence", true}, {4, L"DLSS Vectors: confidence, fast", true},
    {5, L"Optiflow: simple"}, {6, L"Optiflow: bidirectional"}, {7, L"Optiflow: confidence"}, {8, L"Optiflow: confidence, fast"},
    {9, L"Optiflow + Depth: simple", true}, {10, L"Optiflow + Depth: bidirectional", true}, {11, L"Optiflow + Depth: confidence", true}, {12, L"Optiflow + Depth: confidence, fast", true},
    {13, L"Previous frame"}};
inline constexpr Option dlssg_preset[]{{1, L"A"}, {2, L"B"}, {3, L"C (Lite)"}};
inline constexpr Option flow_speed[]{{0, L"Quality"}, {1, L"Medium"}, {2, L"Fast"}};
inline constexpr Option quarter[]{{25, L"25%"}, {50, L"50%"}, {75, L"75%"}, {100, L"100%"}};
inline constexpr Option flow_grid[]{{4, L"4x4"}, {2, L"2x2"}, {1, L"1x1"}};
inline constexpr Option refresh[]{{0, L"Automatic"}, {60, L"60 Hz"}, {72, L"72 Hz"}, {75, L"75 Hz"}, {80, L"80 Hz"}, {90, L"90 Hz"}, {100, L"100 Hz"},
    {120, L"120 Hz"}, {144, L"144 Hz"}, {165, L"165 Hz"}, {180, L"180 Hz"}, {200, L"200 Hz"}, {240, L"240 Hz"}, {360, L"360 Hz"}};
inline constexpr Option nr_location[]{{2, L"Headset image (Universal)"}, {1, L"Game, before upscaling", true}, {0, L"Game, after upscaling", true}};
inline constexpr Option nr_motion[]{{0, L"Optical flow"}, {1, L"Game vectors", true}, {2, L"None"}};
inline constexpr Option nr_depth[]{{0, L"Automatic"}, {1, L"Game depth"}, {2, L"None"}};
inline constexpr Option nr_preset[]{{0, L"Default"}, {1, L"A (Original)"}, {2, L"B (Faster)"}};
inline constexpr Option nr_style[]{{0, L"Standard"}, {1, L"Natural"}, {2, L"Cinematic"}};
inline constexpr Option passes[]{{1, L"1"}, {2, L"2"}, {3, L"3"}};
inline constexpr Option center_mode[]{{0, L"Fixed"}, {1, L"Eye tracking"}, {2, L"Simulated"}};
inline constexpr Option overlay[]{{0, L"Off"}, {1, L"Compact"}, {2, L"Detailed"}, {3, L"Full"}};
inline constexpr Option pattern[]{{0, L"Figure eight (8 s)"}, {1, L"Slow sweep (20 s)"}, {2, L"Jump every 2 s"}, {3, L"Jump every 8 s"}, {4, L"Tracking loss"}, {5, L"Hold center"}};
}

namespace shown {
using V = const Values&;
inline bool peripheral_dlss(V v) { return is_on(v, "PeripheralDlaa"); }
inline bool manual_multiplier(V v) { return !is_on(v, "FgAutoMultiplier"); }
inline bool fg_foveated(V v) { return is_on(v, "FgFoveated"); }
inline bool fg_own_region(V v) { return fg_foveated(v) && !is_on(v, "FgMatchSrRegion"); }
inline bool dlssg(V v) { return method_of(v, "FgCenterMethod") == 0 || (fg_foveated(v) && method_of(v, "FgPeripheralMethod") == 0); }
inline bool center_flow(V v) { return cheeky_fg_optical(method_of(v, "FgCenterMethod")); }
inline bool periphery_flow(V v) { return fg_foveated(v) && cheeky_fg_optical(method_of(v, "FgPeripheralMethod")); }
inline bool universal(V v) { return value_of(v, "NrProcessingOrder") == 2; }
inline bool nr_foveated(V v) { return is_on(v, "NrFoveated"); }
inline bool nr_own_region(V v) { return nr_foveated(v) && !is_on(v, "NrUseSrFoveation"); }
inline bool overlay(V v) { return value_of(v, "PerformanceOverlay") != 0; }
inline bool fixed(V v) { return value_of(v, "CenterMode") == 0; }
inline bool gaze(V v) { return !fixed(v); }
inline bool simulated(V v) { return value_of(v, "CenterMode") == 2; }
inline bool fixed_aligned(V v) { return fixed(v) && is_on(v, "AutoStereoAlignment"); }
inline bool fixed_manual(V v) { return fixed(v) && !is_on(v, "AutoStereoAlignment"); }
}

namespace rows {
constexpr Row heading(const wchar_t* label) { return {.kind = RowKind::heading, .label = label}; }
constexpr Row note(const wchar_t* text) { return {.kind = RowKind::note, .label = text}; }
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

constexpr Row needs_game(Row row) { row.game_dlss = true; return row; }
constexpr Row with_view(Row row) { row.with_view = true; return row; }

// Without game DLSS only the focus area is left here, which the other sections share.
inline const std::vector<Row>& upscaling() {
    static const std::vector<Row> rows{
        needs_game(toggle("Enabled", L"Foveated DLSS", L"Needs a game that uses DLSS.")),
        heading(L"Quality"),
        needs_game(choice("CenterPreset", L"Center preset", choices::center_preset)),
        needs_game(slider("CenterSupersampling", L"Center supersampling", 1, 2, .05F, Unit::times, L"Sharper center, more GPU work.")),
        needs_game(toggle("PeripheralDlaa", L"Peripheral DLSS", L"Runs DLSS on the area around the center too.")),
        needs_game(choice("PeripheralDlaaPreset", L"Peripheral preset", choices::periphery_preset, L"", shown::peripheral_dlss)),
        needs_game(slider("PeripheralDlaaScale", L"Peripheral scale", .2F, 1, .05F, Unit::percent, L"Share of the game's DLSS input size.", shown::peripheral_dlss)),
        needs_game(toggle("FixMotionBlur", L"Fix motion-vector blur", L"DX12 only. Try it if a preset looks blurry in motion.")),
        heading(L"Focus area"),
        slider("Width", L"Width", .2F, 1, .01F, Unit::percent),
        slider("Height", L"Height", .2F, 1, .01F, Unit::percent),
        slider("TransitionWidth", L"Soft edge", 0, .3F, .005F, Unit::percent),
        slider("Roundness", L"Roundness", 0, 1, .05F, Unit::percent, L"Looks only; no effect on speed."),
        with_view(needs_game(toggle("AlignmentBorder", L"Show red border", L"Outlines the focus area in the headset."))),
    };
    return rows;
}
inline const std::vector<Row>& frame_gen() {
    static const std::vector<Row> rows{
        toggle("FgEnabled", L"Frame generation", L"Adds frames between the game's own. Experimental."),
        toggle("FgAutoMultiplier", L"Automatic multiplier", L"Moves between 2x and 4x as the load changes."),
        choice("FgMultiplier", L"Multiplier", choices::multiplier, L"Higher multipliers lower the game's target frame rate.", shown::manual_multiplier),
        heading(L"Center"),
        choice("FgCenterMethod", L"Method", choices::fg_center, L"Only plain Optiflow works in games without DLSS."),
        choice("FgDlssgPreset", L"DLSS-G preset", choices::dlssg_preset, L"", shown::dlssg),
        choice("FgResolutionPercent", L"Scale", choices::quarter),
        choice("FgOpticalCenterPreset", L"Optical flow", choices::flow_speed, L"", shown::center_flow),
        choice("FgOpticalCenterPercent", L"Optical flow resolution", choices::quarter, L"", shown::center_flow),
        choice("FgOpticalCenterGrid", L"Optical flow blocks", choices::flow_grid, L"Smaller blocks follow finer detail.", shown::center_flow),
        heading(L"Periphery"),
        toggle("FgFoveated", L"Foveated frame generation", L"Uses a cheaper method around the center."),
        choice("FgPeripheralMethod", L"Method", choices::fg_periphery, L"", shown::fg_foveated),
        choice("FgPeripheralPercent", L"Scale", choices::quarter, L"", shown::fg_foveated),
        choice("FgOpticalPeripheralPreset", L"Optical flow", choices::flow_speed, L"", shown::periphery_flow),
        choice("FgOpticalPeripheralPercent", L"Optical flow resolution", choices::quarter, L"", shown::periphery_flow),
        choice("FgOpticalPeripheralGrid", L"Optical flow blocks", choices::flow_grid, L"", shown::periphery_flow),
        toggle("FgMatchSrRegion", L"Use the shared focus area", L"", shown::fg_foveated),
        slider("FgWidth", L"Width", .2F, 1, .01F, Unit::percent, L"", shown::fg_own_region),
        slider("FgHeight", L"Height", .2F, 1, .01F, Unit::percent, L"", shown::fg_own_region),
        slider("FgXOffset", L"Horizontal offset", -.5F, .5F, .01F, Unit::offset, L"", shown::fg_own_region),
        slider("FgYOffset", L"Vertical offset", -1, 1, .01F, Unit::offset, L"", shown::fg_own_region),
        slider("FgFeather", L"Soft edge", 0, .3F, .005F, Unit::percent, L"", shown::fg_own_region),
        with_view(toggle("FgShowBorder", L"Show blue border", L"Outlines the center area in the headset.", shown::fg_foveated)),
        heading(L"Advanced"),
        choice("FgTargetRefreshHz", L"Headset refresh rate", choices::refresh),
        toggle("FgForceReflexOff", L"Force NVIDIA Reflex off", L"Applies even when frame generation is off."),
        toggle("FgExtraFrameSlots", L"Extra frame slots", L"Smoother under load; uses more video memory."),
        note(L"Frame release and GPU queue options are in the game's F8 menu."),
    };
    return rows;
}
inline const std::vector<Row>& dlss5() {
    static const std::vector<Row> rows{
        toggle("NrEnabled", L"DLSS 5 neural rendering", L"Needs NVIDIA's nvngx_dlssnr.dll, which Cheeky does not include."),
        choice("NrProcessingOrder", L"Apply to", choices::nr_location, L"The headset image works in games without DLSS."),
        choice("NrUniversalMotion", L"Motion", choices::nr_motion, L"", shown::universal),
        needs_game(choice("NrUniversalDepth", L"Depth", choices::nr_depth, L"", shown::universal)),
        heading(L"Look"),
        choice("NrStyle", L"Style", choices::nr_style),
        slider("NrIntensity", L"Intensity", 0, 1, .05F, Unit::percent),
        slider("NrLocalToneStrength", L"Local tone", 0, 2, .05F, Unit::percent),
        slider("NrLocalStructureStrength", L"Local structure", 0, 2, .05F, Unit::percent),
        slider("NrColorStrength", L"Color", 0, 2, .05F, Unit::percent),
        heading(L"Speed"),
        choice("NrPreset", L"Model preset", choices::nr_preset, L"Preset B needs version 310.9.16 or newer."),
        slider("NrWorkingScale", L"Working scale", .1F, 1, .05F, Unit::percent),
        choice("NrPasses", L"Model passes", choices::passes, L"Each extra pass costs about as much as the first."),
        heading(L"Focus area"),
        toggle("NrFoveated", L"Foveated DLSS 5", L"Runs the model only where you look."),
        toggle("NrUseSrFoveation", L"Use the shared focus area", L"", shown::nr_foveated),
        slider("NrWidth", L"Width", .2F, 1, .01F, Unit::percent, L"", shown::nr_own_region),
        slider("NrHeight", L"Height", .2F, 1, .01F, Unit::percent, L"", shown::nr_own_region),
        slider("NrTransitionWidth", L"Soft edge", 0, .3F, .005F, Unit::percent, L"", shown::nr_own_region),
        with_view(toggle("NrAlignmentBorder", L"Show green border", L"Outlines the area in the headset.", shown::nr_foveated)),
    };
    return rows;
}
inline const std::vector<Row>& headset() {
    static const std::vector<Row> rows{
        choice("CenterMode", L"Focus area follows", choices::center_mode, L"Eye tracking needs a headset that has it. Without a signal the area returns to its fixed place."),
        choice("SimulationPattern", L"Simulated movement", choices::pattern, L"", shown::simulated),
        toggle("AutoStereoAlignment", L"Automatic stereo alignment", L"Lines the area up between both eyes."),
        slider("AlignedHeightOffset", L"Height offset", -1, 1, .01F, Unit::offset, L"", shown::fixed_aligned),
        slider("HeightOffset", L"Height offset", -1, 1, .01F, Unit::offset, L"", shown::fixed_manual),
        slider("XOffset", L"Stereo offset", -1, 1, .01F, Unit::offset, L"", shown::fixed_manual),
        heading(L"Eye tracking"),
        slider("GazeSmoothingMs", L"Smoothing", 0, 100, 1, Unit::milliseconds, L"", shown::gaze),
        slider("GazeHoldMs", L"Hold through blinks", 0, 1000, 10, Unit::milliseconds, L"", shown::gaze),
        slider("GazeFallbackFixedOffset", L"Height without a signal", -1, 1, .01F, Unit::offset, L"Negative is higher.", shown::gaze),
        toggle("IndependentOpenXRGaze", L"Separate eye-tracking input", L"Only for games without OpenXR input. Restart the game after changing it."),
        heading(L"Performance overlay"),
        choice("PerformanceOverlay", L"Show in the headset", choices::overlay, L"For OpenXR games in DX11 or DX12."),
        slider("PerformanceOverlaySize", L"Size", performance_overlay_min_size, performance_overlay_max_size, 1, Unit::degrees, L"", shown::overlay),
        slider("PerformanceOverlayHeight", L"Height", -performance_overlay_max_height, performance_overlay_max_height, 1, Unit::degrees, L"Negative is lower. 0 is straight ahead.", shown::overlay),
        slider("PerformanceOverlaySide", L"Side", -performance_overlay_max_side, performance_overlay_max_side, 1, Unit::degrees, L"Negative is left.", shown::overlay),
        heading(L"More"),
        note(L"Eye calibration and quad-view assignment are in the game's F8 menu."),
    };
    return rows;
}
}
}

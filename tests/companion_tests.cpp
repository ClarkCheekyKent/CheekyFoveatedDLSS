// The companion app without its window: its setting tables, the status it
// reads, and the DLSS 5 file without the download. The live connection is covered by the
// layer-dx11 and layer-dx12 modes.
#include "registry_scratch.hpp"
#include "../companion/launch.hpp"
#include "../companion/installed_games.hpp"
#include "../companion/dlss_versions.hpp"
#include "../companion/nvidia_files.hpp"
#include "../companion/snapshot.hpp"
#include "../companion/support.hpp"
#include "../companion/updates.hpp"
#include "../companion/vulkan_profile.hpp"
#include <cmath>
#include <cstdio>
#include <fstream>
#include <set>
#include <stdexcept>

namespace {
using namespace cheeky::companion;
void require(bool value, const std::string& message) { if (!value) throw std::runtime_error(message); }

// Every value a page offers is stored unchanged, so a control never jumps back.
void check_rows(const std::vector<Row>& rows, std::set<std::string>& keys) {
    const auto defaults = settings_values(Settings{});
    const auto& keys_of_files = defaults;
    const auto accepts = [&](const Row& row, double value) {
        Settings settings;
        settings.center_mode = cheeky::foveated_dlss::FoveationCenterMode::openxr_gaze; // The preview needs it.
        char text[32]{};
        sprintf_s(text, "%.5g", value);
        require(cheeky::foveated_dlss::set_named_setting(settings, row.key, text), std::string(row.key) + " accepts " + text);
        const auto stored = value_of(settings_values(within_limits(settings)), row.key);
        require(std::abs(stored - value) < .0001, std::string(row.key) + " keeps " + text + ", not " + std::to_string(stored));
    };
    for (const auto& row : rows) {
        require(row.label && *row.label, "Rows have a label");
        if (row.kind == RowKind::heading || row.kind == RowKind::note) continue;
        require(keys.insert(row.key).second, std::string("Shown once: ") + row.key);
        require((row.kind == RowKind::button) == (row.button != nullptr) && (row.read != nullptr) == (row.write != nullptr), std::string("Complete: ") + row.key);
        if (row.kind == RowKind::fold || row.kind == RowKind::button || row.view || row.key[0] == '@') continue;
        if (row.write) { // What it changes is stored, and reads back as chosen.
            for (const int value : row.kind == RowKind::toggle ? std::vector<int>{0, 1} : [&] {
                    std::vector<int> all;
                    for (const auto& option : row.options) all.push_back(option.value);
                    return all;
                }()) {
                auto values = defaults;
                // DLSS-G has no interpolation to choose.
                if (std::string_view(row.key).ends_with(".interpolation")) values["FgCenterMethod"] = values["FgPeripheralMethod"] = cheeky_fg_optical_flow;
                row.write(values, value);
                Settings settings;
                for (const auto& [key, changed] : values) {
                    if (!keys_of_files.contains(key)) require(false, "A new setting: " + key);
                    if (value_of(defaults, key) == changed) continue;
                    keys.insert(key);
                    char text[32]{};
                    sprintf_s(text, "%.5g", changed);
                    require(cheeky::foveated_dlss::set_named_setting(settings, key, text), key + " accepts " + text);
                }
                require(row_value(row, settings_values(within_limits(settings))) == value, std::string(row.key) + " keeps " + std::to_string(value));
            }
            continue;
        }
        require(defaults.contains(row.key), std::string("The game knows ") + row.key);
        if (row.kind == RowKind::info) continue;
        const auto initial = value_of(defaults, row.key);
        if (row.kind == RowKind::toggle) { accepts(row, 0); accepts(row, 1); }
        else if (row.kind == RowKind::slider) {
            require(row.low <= initial + .0001 && initial <= row.high + .0001, std::string("Default is on the slider: ") + row.key);
            accepts(row, row.low); accepts(row, row.low + row.step); accepts(row, row.high);
        } else {
            bool found{};
            for (const auto& option : row.options) { accepts(row, option.value); found |= option.value == initial; }
            require(found, std::string("Default is in the list: ") + row.key);
        }
    }
}
void write(const std::filesystem::path& path, const std::string& text) { std::ofstream(path, std::ios::binary) << text; }
std::string read(const std::filesystem::path& path) { std::ifstream file(path, std::ios::binary); return {std::istreambuf_iterator<char>(file), {}}; }
}

void run_companion_publication_test() {
    const auto published = read_status(R"({"protocol":1,"quad_views":{"active":false,"published":[{"width":1713,"height":1375},{"width":1713,"height":1375},{"width":1170,"height":1061},{"width":1172,"height":1061}]}})");
    require(!published.quad && published.quad_output && (*published.quad_output)[0] == QuadOutputSize{1713, 1375} &&
        (*published.quad_output)[3] == QuadOutputSize{1172, 1061}, "Published wide and focus dimensions are independent of game view assignment");
    require(!read_status(R"({"protocol":1})").quad_output &&
        !read_status(R"({"protocol":1,"quad_views":{"published":[{"width":1713,"height":1375}]}})").quad_output,
        "The preview only shows a complete submitted quad layout");

    const auto row = [](const std::vector<Row>& rows, std::string_view key) -> const Row& {
        for (const auto& entry : rows) if (entry.key && key == entry.key) return entry;
        throw std::runtime_error("No row " + std::string(key));
    };
    const auto& crop_toggle = row(rows::headset(), "FovCropPreview");
    Settings crop;
    for (const bool on : {true, false}) {
        crop.fov_crop.preview = on;
        const auto snapshot = "{\"protocol\":1,\"attached\":true,\"fov_crop_preview\":1,\"settings\":" +
            cheeky::foveated_dlss::settings_json(crop) + '}';
        auto live = read_status(snapshot);
        live.settings[fact::live] = live.reachable;
        live.settings[fact::fov_crop_preview_status] = static_cast<unsigned>(live.fov_crop_preview);
        require(is_shown(crop_toggle, live.settings, true) && (row_value(crop_toggle, live.settings) != 0) == on,
            "Refreshing either menu preserves the preview's live on and off state");
        live.settings[fact::fov_crop_preview_status] = static_cast<unsigned>(cheeky::fov_crop::PreviewStatus::incompatible);
        require(is_shown(crop_toggle, live.settings, true) == on,
            "Unavailable preview can be switched off if it was already enabled");
    }
    const auto& advanced = row(rows::headset(), "@quad_advanced");
    const auto& toggle = row(rows::headset(), "QuadPublication");
    const auto& headset_scale = row(rows::headset(), "FgPeripheralPercent.headset");
    const auto& fg_scale = row(rows::frame_gen(), "FgPeripheralPercent");
    auto values = settings_values(Settings{});
    values["FgEnabled"] = values["FgFoveated"] = 0;
    require(!is_shown(advanced, values, true) && !is_shown(toggle, values, true) && !is_shown(headset_scale, values, true),
        "Publication controls require a selected game profile");
    values[fact::quad_publication_game] = 1;
    require(is_shown(advanced, values, true) && !is_shown(toggle, values, true),
        "The quad publication toggle is under Advanced");
    values[advanced.key] = 1;
    require(is_shown(toggle, values, true) && !is_on(values, toggle.key) &&
        !is_shown(headset_scale, values, true) && !is_shown(fg_scale, values, true),
        "Quad publication defaults to off");
    values[toggle.key] = 1;
    require(is_on(values, toggle.key) && is_shown(headset_scale, values, true) && is_shown(fg_scale, values, true),
        "Opting in exposes both scales with Frame Gen off");
    headset_scale.write(values, 25);
    require(row_value(fg_scale, values) == 25, "Editing Headset updates the Frame Gen scale");
    values[fg_scale.key] = 75;
    require(row_value(headset_scale, values) == 75, "Editing Frame Gen updates the Headset scale");
    require(!values.contains(headset_scale.key), "The alias does not create a second setting");
    std::puts("PASS Companion quad output resolutions, default and linked scale controls");
}

void run_companion_test(const std::filesystem::path& bin, const std::filesystem::path& root) {
    namespace fs = std::filesystem;
    run_companion_publication_test();
    {
        const RegistryScratch machine(HKEY_LOCAL_MACHINE), user(HKEY_CURRENT_USER);
        const auto image = module_file();
        const std::array names{lower(image.filename().wstring())};
        require(!image.empty() && std::ranges::any_of(vulkan_running_paths(names), [&](const auto& path) { return path.native() == image.native(); }),
            "Detect the exact executable spelling of a running app without Cheeky");

        const auto folder = root / "Steam" / "steamapps" / "common" / "Alias Rally";
        const auto program = folder / "Rally.exe";
        const auto other = root / "Other" / "Rally.exe";
        const auto manifest = root / vulkan_manifest_filename;
        const auto settings = root / vulkan_settings_filename;
        const std::wstring game = L"rally.exe";
        fs::create_directories(folder);
        fs::create_directories(other.parent_path());
        write(program, "enabled game");
        write(other, "different game");
        write(manifest, "{}");
        const DWORD on{};
        const auto openxr = root / L"XR_APILAYER_CHEEKY_foveated_dlss.json";
        require(RegSetKeyValueW(HKEY_LOCAL_MACHINE, layers_key, openxr.c_str(), REG_DWORD, &on, sizeof(on)) == ERROR_SUCCESS,
            "Register Cheeky's OpenXR layer in the scratch hive");
        remember_path(program);
        require(set_opted_in(game, true), "Enable the Vulkan app");

        const auto steam_spelling = root.root_path() / lower(root.relative_path().wstring()) /
            L"steam\\steamapps\\common\\Alias Rally\\Rally.exe";
        const auto has_key = [&](const fs::path& path) {
            return read(settings).find(auto_inject::json_string(vulkan_loader_path(path))) != std::string::npos;
        };
        require(steam_spelling.native() != program.native() &&
            sync_vulkan_profile(settings, manifest) == VulkanProfile::ready &&
            has_key(program) && has_key(steam_spelling) && !has_key(other),
            "Steam's lowercase library prefix is available before the first launch");

        const auto observed = folder.parent_path() / "alias RALLY" / "RALLY.exe";
        const std::array running{observed, other};
        vulkan_app_paths(program, running);
        require(vulkan_saved_paths(game) == std::vector<std::wstring>{observed.native()} &&
            sync_vulkan_profile(settings, manifest) == VulkanProfile::ready && has_key(observed) && !has_key(other),
            "Retain the exact observed spelling for the same file across refreshes");
        require(set_opted_in(game, false) && sync_vulkan_profile(settings, manifest) == VulkanProfile::ready &&
            !fs::exists(settings), "Disabling the app removes the loader profile even with stored aliases");
        remember_path(other);
        require(set_opted_in(game, true) && sync_vulkan_profile(settings, manifest) == VulkanProfile::ready &&
            has_key(other) && !has_key(observed) && vulkan_saved_paths(game).empty(),
            "Rebinding to a different binary drops the old aliases");
        std::puts("PASS Companion Vulkan launch spellings, opt-in and file identity");
    }
    std::set<std::string> keys;
    for (const auto* rows : {&rows::upscaling(), &rows::frame_gen(), &rows::dlss5(), &rows::headset(), &rows::diagnostics()}) check_rows(*rows, keys);

    for (const auto& [key, value] : settings_values(Settings{}))
        // The old warp curve and crop are kept for legacy runtimes.
        require(keys.contains(key) || key.starts_with("EyeCalibrationLearned") || key == "EyeIdentityGpu" || key == "QuadSavedSourceCount" || (key.starts_with("QuadView") && key.ends_with("Role")) ||
            key == "NrWarpCurve" || key == "NrWarpCrop" || key == "SchemaVersion", "Every setting has a place: " + key);
    for (unsigned method = 0; method <= cheeky_fg_previous; ++method)
        require(parts::fg_method(parts::fg_type(method), parts::fg_interpolation(method)) == method, "Type and interpolation give back the method");
    const Values without_guides{{fact::fg_guides_unavailable,1}};
    const Values vulkan_submission{{fact::vulkan_submission,1}};
    for (const auto& option : choices::fg_periphery_type) {
        require(option_enabled(option,without_guides) != cheeky_fg_needs_game(parts::fg_method(option.value,2)),
            "Frame generation types that need stereo guides are disabled when they are unavailable");
        require(option_enabled(option,vulkan_submission) == option_enabled(option,without_guides),
            "Vulkan headset submission applies the same guide availability rules");
    }
    {
        auto values = settings_values(Settings{});
        const auto find = [](const std::vector<Row>& rows, std::string_view key) -> const Row& {
            for (const auto& row : rows) if (row.key && row.key == key) return row;
            throw std::runtime_error("No row " + std::string(key));
        };
        const auto on = [&](const std::vector<Row>& rows, const char* key) { return is_shown(find(rows, key), values, true); };
        const auto& outline = find(rows::dlss5(), "NrAlignmentBorder");
        const auto& location = find(rows::dlss5(), "NrProcessingOrder");
        const auto options = offered(location, Values{{fact::native_vr, 1}}, true);
        require(options.size() == 2 && options[0].value == 1 && options[1].value == 0, "Native VR keeps both game DLSS 5 orders and hides Universal");
        Values area{{"NrProcessingOrder", 2}};
        require(!is_shown(outline, area, true), "Hide the focus outline when processing the whole eye");
        area["NrFoveated"] = 1;
        require(is_shown(outline, area, true), "Show the outline for a simple focus area");
        area["NrWarp"] = 1;
        require(!is_shown(outline, area, true), "Hide the outline at zero warp focus size");
        area["NrWarpCore"] = .25;
        require(is_shown(outline, area, true), "Show the outline for a nonzero warp focus area");
        area["NrPacking"] = 2;
        area["NrFoveated"] = 0;
        require(is_shown(outline, area, true), "Show the outline for packed quad views");
        area[fact::quad] = 1;
        require(!is_shown(outline, area, true), "Hide the outline for native quad views");
        require(on(rows::frame_gen(), "FgReleasePoint") == cheeky::foveated_dlss::debug_controls, "Debug-only settings need a debug build");
        values[fact::sr] = 1;
        values[fact::game_dlss] = 1;
        require(on(rows::upscaling(), "CenterPreset") && !on(rows::upscaling(), "RrCenterPreset"), "Only the presets in use are offered");
        require(is_on(values, "FixMotionBlur") && on(rows::upscaling(), "@upscaling_advanced") &&
            !on(rows::upscaling(), "FixMotionBlur") && !on(rows::upscaling(), "D3D12LowerHook"),
            "Motion blur defaults to on and both controls start collapsed under Advanced");
        values["@upscaling_advanced"] = 1;
        require(on(rows::upscaling(), "FixMotionBlur") && on(rows::upscaling(), "D3D12LowerHook"),
            "Opening Advanced shows both DX12 toggles");
        values[fact::sr] = 0; values[fact::rr] = 1;
        require(!on(rows::upscaling(), "CenterPreset") && on(rows::upscaling(), "RrCenterPreset") && on(rows::upscaling(), "D3D12LowerHook"), "Ray Reconstruction has its own");
        values[fact::dx11] = 1;
        require(!on(rows::upscaling(), "D3D12LowerHook"), "DX12 options are left out in DX11 games");
        values[fact::sr] = 1;
        require(on(rows::upscaling(), "FixMotionBlur"), "DX11 DLSS shows the motion blur workaround in Advanced");
        values[fact::d3d12_dlss] = 1;
        require(on(rows::upscaling(), "FixMotionBlur") && on(rows::upscaling(), "D3D12LowerHook"),
            "DX12 DLSS shows both controls with DX11 headset submission");
        values[fact::d3d12_dlss] = 0;
        values[fact::vulkan_dlss] = 1;
        require(on(rows::upscaling(), "FixMotionBlur") && !on(rows::upscaling(), "D3D12LowerHook"),
            "Vulkan DLSS shows the workaround with DX11 headset submission and hides the DX12 hook");
        values[fact::sr] = 0;
        require(!on(rows::upscaling(), "FixMotionBlur"), "Ray Reconstruction has no motion blur workaround");
        values["NrProcessingOrder"] = 2;
        require(on(rows::dlss5(), "NrOpticalPreset") && !on(rows::dlss5(), "NrOpticalShare"), "DLSS 5 has its own optical flow");
        values["FgEnabled"] = 1; values["FgCenterMethod"] = cheeky_fg_optical_flow;
        require(!on(rows::dlss5(), "NrOpticalPreset") && on(rows::dlss5(), "NrOpticalShare"), "Or Frame Gen's");
        values["NrUniversalMotion"] = 2;
        require(!on(rows::dlss5(), "NrOpticalShare") && !on(rows::dlss5(), "NrAutomaticMask"), "Without optical flow there is none to set");
        values["@look"] = 1;
        require(on(rows::dlss5(), "NrAutomaticMask") && !on(rows::dlss5(), "NrPaperWhiteScale"), "An open fold shows its rows");
        require(!on(rows::headset(), "@view1") && on(rows::headset(), "AutoStereoAlignment"), "Views are for games that draw them");
        values["@upscaling_advanced"] = 0;
        values[fact::game_dlss] = 0;
        require(!on(rows::upscaling(), "@upscaling_advanced") && !on(rows::dlss5(), "D3D11D3D12Transport"), "AFW and the transport are for UEVR games");
        values[fact::uevr] = values[fact::afw] = 1; values["AutoStereoAlignment"] = 0;
        values["CenterMode"] = static_cast<unsigned>(cheeky::foveated_dlss::FoveationCenterMode::fixed);
        bool afw_choice{};
        for (const auto& row : rows::headset()) afw_choice |= row.key && std::string_view(row.key) == "AfwManualCoverage";
        require(on(rows::upscaling(), "@upscaling_advanced") && !on(rows::upscaling(), "AfwWarpMargin"), "The AFW margin starts folded away");
        values["@upscaling_advanced"] = 1;
        require(on(rows::dlss5(), "D3D11D3D12Transport") && on(rows::upscaling(), "AfwWarpMargin") && !afw_choice &&
            on(rows::headset(), "AlignedHeightOffset") && !on(rows::headset(), "XOffset") && !on(rows::headset(), "HeightOffset") &&
            !on(rows::headset(), "AutoStereoAlignment"), "AFW covers both eyes; its margin sits with the focus area");
        values["CenterMode"] = 1;
        require(on(rows::upscaling(), "AfwWarpMargin") && !on(rows::headset(), "AlignedHeightOffset"), "Also with eye tracking");
        values["AutoStereoAlignment"] = 1;
        {
            // Eye identity method: one list over the two ini switches.
            auto eyes = settings_values(Settings{});
            require(parts::read_eye_identity(eyes) == 0, "Consensus is the default");
            parts::write_eye_identity(eyes, 1);
            require(eyes["EyeMarkerCalibration"] == 1 && eyes["ManualStereoMapping"] == 0 && parts::read_eye_identity(eyes) == 1, "Marker (Legacy)");
            parts::write_eye_identity(eyes, 2);
            require(eyes["EyeMarkerCalibration"] == 0 && eyes["ManualStereoMapping"] == 1 && parts::read_eye_identity(eyes) == 2, "Manual");
            eyes["EyeMarkerCalibration"] = 1;
            require(parts::read_eye_identity(eyes) == 2, "Manual wins over the marker key in older files");
            const auto live = read_status(R"({"protocol":1,"eye_calibration":{"consensus_unavailable":true},"settings":{"EyeMarkerCalibration":0}})");
            auto incompatible = live.settings;
            incompatible[fact::consensus_unavailable] = live.consensus_unavailable;
            const auto& method = find(rows::headset(), "EyeMarkerCalibration");
            const auto options = offered(method, incompatible, true);
            require(options.size() == 3 && !option_enabled(options[0], incompatible) &&
                option_enabled(options[1], incompatible) && option_enabled(options[2], incompatible),
                "Consensus stays visible but disabled for incompatible rectangles");
            require(row_value(method, incompatible) == 1 && !is_on(incompatible, "EyeMarkerCalibration") &&
                is_shown(find(rows::headset(), "EyeCalibrationMethod"), incompatible, true),
                "Automatic Marker calibration is shown without changing the saved Consensus preference");
            parts::write_eye_identity(incompatible, 2);
            require(row_value(method, incompatible) == 2, "Manual is still selectable during automatic fallback");
            parts::write_eye_identity(eyes, 0);
            require(eyes["EyeMarkerCalibration"] == 0 && eyes["ManualStereoMapping"] == 0, "Consensus clears both");
            const auto saved = values;
            values = eyes;
            require(!on(rows::headset(), "ManualStereoRightFirst") && !on(rows::headset(), "EyeCalibrationMethod"), "Consensus shows no eye order or marker method");
            parts::write_eye_identity(values, 1);
            require(!on(rows::headset(), "ManualStereoRightFirst") && on(rows::headset(), "EyeCalibrationMethod"), "Marker shows its method");
            parts::write_eye_identity(values, 2);
            require(on(rows::headset(), "ManualStereoRightFirst") && !on(rows::headset(), "EyeCalibrationMethod"), "Manual shows the eye order");
            bool old_swap{};
            for (const auto& row : rows::headset()) old_swap |= row.key && std::string_view(row.key) == "InvertStereoXOffset";
            require(!old_swap, "The old eye swap is gone from the companion");
            values = saved;
        }
        values["CenterMode"] = 0;
        values[fact::quad] = values[fact::quad_fg] = 1; values[fact::view(1)] = 3; values[fact::view(2)] = 0; values["ManualQuadViewAssignment"] = 1;
        require(on(rows::headset(), "@view1") && !on(rows::headset(), "@view3") && !on(rows::headset(), "AutoStereoAlignment") && !on(rows::headset(), "@view1.role"), "Quad views get roles");
        require(offered(find(rows::headset(), "@view1"), values, true).size() == 5 && offered(find(rows::headset(), "@view2"), values, true).size() == 4, "Each role is given once");
        require(offered(find(rows::frame_gen(), "FgPeripheralMethod.type"), values, true).front().value == 1, "The outer views cannot use DLSS-G");
    }
    {
        Settings saved;
        saved.fg.release_point = 5; saved.nr_motion_scale_x_multiplier = 2; saved.center_mode = cheeky::foveated_dlss::FoveationCenterMode::simulated_gaze;
        saved.d3d11_use_d3d12_transport = true; saved.width = .3F;
        cheeky::foveated_dlss::drop_hidden_settings(saved);
        const bool debug = cheeky::foveated_dlss::debug_controls;
        require((saved.fg.release_point == 5) == debug && (saved.nr_motion_scale_x_multiplier == 2) == debug && !saved.d3d11_use_d3d12_transport && saved.width == .3F &&
            (saved.center_mode == Settings{}.center_mode) != debug, "Saved values without a control are not used");
        saved.performance_overlay = 2;
        require(cheeky::foveated_dlss::reset_settings_group(saved, "overlay") && !saved.performance_overlay && saved.width == .3F, "The overlay has a reset of its own");
    }
    Settings dlss_settings;
    {
        auto vulkan = settings_values(dlss_settings);
        vulkan[fact::vulkan_dlss] = 1;
        require(shown::warped(settings_values(dlss_settings)) && !shown::warped(vulkan) && shown::nr_own_region(vulkan),
            "Vulkan game NR shows its focus controls even when in-game warp is saved");
    }
    dlss_settings.fg.center_method = cheeky_fg_dlss;
    dlss_settings.fg.peripheral_method = cheeky_fg_optical_depth;
    auto left = without_game_dlss(settings_values(dlss_settings));
    require(left == settings_values(cheeky::foveated_dlss::without_game_inputs(dlss_settings, true, true)), "A game without DLSS shows what Cheeky falls back to");
    {
        const auto saved=settings_values(dlss_settings);
        auto shown=without_game_dlss(saved,false);
        require(method_of(shown,parts::center)==cheeky_fg_dlss&&method_of(shown,parts::periphery)==cheeky_fg_optical_depth,
            "Guide availability does not replace the saved methods");
        shown[fact::fg_guides_unavailable]=1;
        use_optiflow(shown);
        const auto& fg_rows=rows::frame_gen();
        const auto center_row=std::ranges::find_if(fg_rows,[](const Row& row) {
            return row.key&&std::string_view(row.key)=="FgCenterMethod.type";
        });
        require(center_row!=fg_rows.end(),"The center method has a control");
        const auto offered_center=offered(*center_row,shown,false);
        require(offered_center.size()==4&&std::count_if(offered_center.begin(),offered_center.end(),[&](const Option& option) {
            return option_enabled(option,shown);
        })==1&&option_enabled(offered_center[2],shown),"Keep guide-dependent modes visible but disabled");
        require(method_of(shown,parts::center)==cheeky_fg_optical_flow&&method_of(shown,parts::periphery)==cheeky_fg_optical_flow&&
            method_of(saved,parts::center)==cheeky_fg_dlss,"Optiflow fallback leaves the saved Center and Periphery available for recovery");
        const auto pending=read_status(R"({"protocol":1,"fg":{"guide_state":1},"game_dlss":{"state":"active","fg_fallback":true}})");
        require(pending.fg_guides_unavailable&&pending.fg_using_optiflow,"Use guide availability even after the game has used DLSS");
        const auto recovered=read_status(R"({"protocol":1,"fg":{"guide_state":2},"game_dlss":{"state":"active","fg_fallback":false}})");
        require(!recovered.fg_guides_unavailable&&!recovered.fg_using_optiflow,"Restored guides re-enable the original options");
        const auto vulkan=read_status(R"({"protocol":1,"submission_api":"Vulkan","fg":{"guide_state":1},"game_dlss":{"fg_fallback":true}})");
        require(vulkan.vulkan_submission&&vulkan.fg_using_optiflow,"Report Optiflow fallback for Vulkan headset submission");
        shown[fact::vulkan_submission]=vulkan.vulkan_submission;
        shown[fact::fg_using_optiflow]=vulkan.fg_using_optiflow;
        require(shown::fg_vulkan_fallback(shown)&&!shown::fg_directx_fallback(shown),
            "Use the Vulkan fallback message when the headset session cannot supply guides");
    }
    for (const auto* rows : {&rows::upscaling(), &rows::frame_gen(), &rows::dlss5(), &rows::headset(), &rows::diagnostics()})
        for (const auto& row : *rows) {
            if (row.kind != RowKind::choice || !is_shown(row, left, false)) continue;
            const auto options = offered(row, left, false);
            require(std::any_of(options.begin(), options.end(), [&](const Option& option) { return option.value == row_value(row, left); }),
                std::string("The fallback is in the list: ") + row.key);
        }
    const auto shared = std::count_if(rows::upscaling().begin(), rows::upscaling().end(),
        [&](const Row& row) { return row.kind != RowKind::heading && is_shown(row, left, false); });
    require(shared == 4, "Without game DLSS only the shared focus area is left of Upscaling");

    const std::string text = R"({"protocol":1,"message":"say \"hi\", {x}\nbye","ready":true,"nr":"Active","list":[{"ready":false},2],)"
        R"("fg":{"state":"Presenting","ready":false,"cadence":{"valid":true,"game_fps":45.5,"unique_fps":90}},)"
        R"("settings":{"Enabled":false,"Width":0.625,"Unknown":3},"game_dlss":{"state":"active","vulkan":true}})";
    const auto status = read_status(text);
    require(status.reachable && status.ready && status.message == "say \"hi\", {x} bye" && status.frame_gen == "Presenting" && status.dlss5 == "Active" &&
        status.game_dlss == "active" && status.vulkan_dlss && status.game_fps == 45.5 && status.headset_fps == 90, "Status is read from its own level");
    require(!is_on(status.settings, "Enabled") && value_of(status.settings, "Width") == .625 && !status.settings.contains("Unknown") &&
        status.settings.contains("Height"), "Settings are read");
    const std::string quad_text = R"({"protocol":1,"ready":true,"renderer":0,"nr_details":{"evaluations":4,"hdr_input":true},"apis":[{"reconstruction_feature":0,"crop":{}},)"
        R"({"reconstruction_feature":13}],"support":{"busy":0,"zip":"C:\\a b\\x.zip"},"eye_calibration":{"status":"Ready","active_method":"Full crop search"},)"
        R"("quad_views":{"active":true,"fg_outer_guides":false,"session":"7","status":"Verified","sources":[{"number":1,"id":"21","generation":"2","manual_role":0,"role":"Center Left"},)"
        R"({"number":2,"id":"22","generation":"3","manual_role":4,"role":"a {b"}],"views":[]}})";
    const auto quad = read_status(quad_text);
    require(quad.quad && quad.quad_fg && quad.full_crop && quad.dx11 == Seen::yes && quad.hdr == Seen::yes && quad.ray_reconstruction == Seen::yes && quad.calibration == "Ready" &&
        quad.quad_session == "7" && quad.quad_state == "Verified" && quad.views.size() == 2 && quad.views[0].name == "Center Left" && quad.views[1].id == "22" &&
        quad.views[1].generation == "3" && quad.views[1].role == 4 && quad.report_zip == "C:\\a b\\x.zip" && !quad.report_busy, "What the game does is read");
    require(status.ray_reconstruction == Seen::unknown && status.hdr == Seen::unknown && !status.quad && status.views.empty(), "What is not reported stays unknown");
    for (std::size_t length = 0; length < quad_text.size(); ++length) read_status(std::string_view(quad_text).substr(0, length));
    {
        std::string sample =
#include "sample_stats.inl"
        ;
        std::erase(sample, '\n');
        const std::string base = "{\"protocol\":1,\"ready\":true,\"renderer\":1,\"nr\":\"Running\",\"game_dlss\":{\"state\":\"active\",\"d3d12\":true}," + sample +
            ",\"performance_overlay\":{\"passes\":[{\"name\":\"DLSS-SR\",\"total\":3.1,\"focus\":2,\"periphery\":1.1,\"split\":1},{\"name\":\"DLSS 5\",\"total\":4,\"focus\":4,\"split\":0}]}";
        const std::string all = base + ",\"settings\":{\"Enabled\":1,\"PeripheralDlaa\":1,\"FgEnabled\":1,\"NrEnabled\":1}}";
        const auto find = [](const std::vector<Stat>& stats, std::string_view label) { for (const auto& stat : stats) if (stat.label == label) return stat.value; return std::string("missing"); };
        const auto group = [&](const Status& from, std::string_view title, std::string_view label) {
            for (const auto& one : from.details) if (one.title == title) return find(one.stats, label);
            return std::string("no group");
        };
        const auto measured = read_status(all, true);
        require(read_status(all).details.empty(), "The details are read only when asked for");
        require(find(measured.upscaling_stats, "Game renders at") == "1848 x 2232" && find(measured.upscaling_stats, "Focus upscaled to") == "1384 x 1672" &&
            find(measured.upscaling_stats, "GPU time, both eyes") == "3.10 ms" && find(measured.upscaling_stats, "  Periphery") == "1.10 ms", "Upscaling shows its sizes and times");
        require(find(measured.frame_gen_stats, "Frame rate") == "45 to 90 fps" && find(measured.frame_gen_stats, "Focus made at") == "1384 x 1672", "Frame Gen shows its sizes");
        require(find(measured.dlss5_stats, "Model works at") == "1112 x 1344" && find(measured.dlss5_stats, "GPU time, both eyes") == "4.00 ms" &&
            find(measured.dlss5_stats, "  Periphery") == "missing", "DLSS 5 shows its sizes and times");
        require(status.upscaling_stats.empty() && status.frame_gen_stats.empty() && status.dlss5_stats.empty(), "What does not run has no numbers");
        require(group(measured, "State", "Game's DLSS") == "In use (DX12)" && group(measured, "Upscaling, DX12", "Periphery") == "0.55 ms" &&
            group(measured, "Upscaling, DX12", "Saved by the focus area") == "1.62 ms (61%)" && group(measured, "Foveated DLSS, on and off", "Gain") == "+9.2 fps (+25.7%)" &&
            group(measured, "Frame Gen, GPU time", "Sum of these steps") == "2.71 / 2.72 ms" && group(measured, "Eye tracking", "Left eye") == "Found, 412 matches" &&
            group(measured, "Eye calibration", "Good / all samples") == "1804 / 1821" && group(measured, "DLSS 5", "Calls seen / done / failed") == "36400 / 36388 / 0", "The detailed stats are right");
        require(group(read_status(base + ",\"quad_views\":{\"active\":true},\"settings\":{}}", true), "Eye calibration", "State") == "no group", "Quad views have no eye calibration stats");
        {
            auto live = all;
            const auto swap = [&](std::string_view from, std::string_view to) { const auto at = live.find(from); require(at != std::string::npos, "The sample has what is replaced"); live.replace(at, from.size(), to); };
            swap("\"gaze\":{", "\"gaze\":{\"live\":1,\"using_gaze\":1,");
            swap("\"vram_bytes\":734003200", "\"vram_bytes\":1153433600,\"model_vram_bytes\":524288000");
            swap("\"settings\":{", "\"settings\":{\"CenterMode\":1,");
            const auto without = read_status(live, true);
            require(group(without, "Eye tracking", "Focus area follows them") == "Yes" && group(without, "Eye tracking", "Left eye looks at") == "0.512, 0.481" &&
                group(without, "Eye tracking", "Left eye, DLSS view") == "missing" && group(without, "Eye tracking", "Images matched to eyes") == "missing",
                "Eye tracking without game DLSS leaves out what only DLSS has");
            require(group(without, "Load and memory", "Video memory, DLSS 5") == "About 1100 MB" && group(without, "Load and memory", "  Its model") == "About 500 MB" &&
                group(without, "Load and memory", "Video memory, Frame Gen") == "About 900 MB", "The memory of each feature is right");
            swap("\"FgEnabled\":1", "\"FgEnabled\":0");
            require(group(read_status(live, true), "Load and memory", "Video memory, Frame Gen") == "Off", "Frame Gen that is off takes no memory");
        }
        {
            const std::string vk = R"({"protocol":1,"ready":true,"render_api":"Vulkan","submission_api":"DX11","nr":"Waiting for a compatible DLSS frame",)"
                R"("game_dlss":{"state":"active","vulkan":true,"d3d11":true},"apis":[{"evaluations":100,"input_width":1920,"input_height":1080}],)"
                R"("nr_details":{"run_state":2,"processing_width":3000,"processing_height":3000},)"
                R"("performance_overlay":{"passes":[{"name":"DLSS-SR","total":9},{"name":"DLSS 5","total":10}]},)"
                R"("vulkan":{"evaluations":10,"input_width":1600,"input_height":1200,"output_width":2400,"output_height":1800,)"
                R"("game_sr_ms":4,"foveated_sr_ms":2.5,"sr_focus_ms":1.1,"sr_periphery_ms":0.7,"sr_comparable":true,)"
                R"("nr_running":true,"nr_order":0,"nr_before_ms":1.3,"nr_before_width":1600,"nr_before_height":1200,)"
                R"("nr_after_ms":2.2,"nr_after_width":2400,"nr_after_height":1800})";
            const auto on = read_status(vk + R"(,"settings":{"Enabled":true,"PeripheralDlaa":true,"NrEnabled":true}})", true);
            require(find(on.upscaling_stats, "Game renders at") == "1600 x 1200" &&
                find(on.upscaling_stats, "GPU time per call") == "2.50 ms" &&
                find(on.upscaling_stats, "  Focus area") == "1.10 ms" &&
                find(on.upscaling_stats, "  Periphery DLAA") == "0.70 ms" &&
                find(on.upscaling_stats, "SR GPU time saved") == "1.50 ms (38%)" &&
                find(on.upscaling_stats, "GPU time, both eyes") == "missing" &&
                group(on, "Upscaling, Vulkan", "Periphery DLAA GPU time") == "0.70 ms",
                "Vulkan game rendering uses the per-call SR split with DX11 headset submission");
            require(on.dlss5 == "Running" && find(on.dlss5_stats, "Image") == "2400 x 1800" &&
                find(on.dlss5_stats, "GPU time per call") == "2.20 ms", "DLSS 5 uses the post-SR Vulkan sample");
            auto before_vulkan = vk;
            const std::string_view calls = R"("vulkan":{"evaluations":10)";
            before_vulkan.replace(before_vulkan.find(calls), calls.size(), R"("vulkan":{"evaluations":0)");
            require(find(read_status(before_vulkan + "}").upscaling_stats, "Game renders at") == "1920 x 1080",
                "A renderer with no Vulkan DLSS calls keeps the available Direct3D upscaling stats");
            const auto off = read_status(vk + R"(,"settings":{"Enabled":false,"PeripheralDlaa":true,"NrEnabled":false}})");
            require(find(off.upscaling_stats, "GPU time per call") == "4.00 ms" &&
                find(off.upscaling_stats, "  Periphery DLAA") == "missing" && off.dlss5_stats.empty(),
                "Disabled foveation uses game SR and disabled NR hides its measurements");
            const auto waiting = read_status(vk + R"(,"settings":{"Enabled":true,"NrEnabled":true,"NrProcessingOrder":1}})");
            require(waiting.dlss5_stats.empty() && waiting.dlss5 != "Running" &&
                find(waiting.upscaling_stats, "  Periphery DLAA") == "missing",
                "Switching NR order or disabling peripheral DLAA hides measurements from the previous route");
            auto before = vk;
            const auto order = before.find(R"("nr_order":0)");
            before.replace(order, std::string_view(R"("nr_order":0)").size(), R"("nr_order":1)");
            const auto pre = read_status(before + R"(,"settings":{"NrEnabled":true,"NrProcessingOrder":1}})");
            require(pre.dlss5 == "Running" && find(pre.dlss5_stats, "Image") == "1600 x 1200" &&
                find(pre.dlss5_stats, "GPU time per call") == "1.30 ms", "DLSS 5 uses the pre-SR Vulkan sample");
            const auto headset = read_status(vk + R"(,"settings":{"NrEnabled":true,"NrProcessingOrder":2}})");
            require(find(headset.dlss5_stats, "GPU time, both eyes") == "10.00 ms", "Headset NR uses the headset timings");
        }
        for (std::size_t length = 0; length < all.size(); length += 7) read_status(std::string_view(all).substr(0, length), true);
        require(!read_status(R"({"protocol":1})", true).details.empty(), "A game that reports little is fine");
        Values v = measured.settings;
        const auto calibrates = [&](bool game_dlss) { for (const auto& row : rows::headset()) if (row.key && std::string_view(row.key).starts_with("calibration_") && is_shown(row, v, game_dlss)) return true; return false; };
        require(!calibrates(true), "Consensus has no marker buttons");
        parts::write_eye_identity(v, 1);
        require(calibrates(true) && !calibrates(false), "Eye calibration shows only in games with DLSS");
        v[fact::quad] = 1;
        require(!calibrates(true), "Eye calibration is hidden in quad views");
    }
    for (std::size_t length = 0; length < text.size(); ++length) read_status(std::string_view(text).substr(0, length)); // A cut reply is harmless.

    {   // Made by liblzma; repeats, literals after a match and far distances.
        const std::vector<BYTE> packed{0xe0, 0x01, 0x02, 0x00, 0x4c, 0x5d, 0x00, 0x21, 0x9a, 0x08, 0xb8, 0x6b, 0x3e, 0x50, 0xab, 0xad, 0xd8, 0xec, 0xb4, 0xb8, 0x15, 0x87, 0xea, 0x07, 0xa3, 0xc7, 0xec, 0x16, 0x28, 0x21, 0xc3, 0xd1, 0xc4, 0xb8, 0xf8, 0x04, 0x72, 0x01, 0x2d, 0xed, 0x82, 0x28, 0x24, 0x60, 0xc7, 0x94, 0x36, 0xf1, 0x89, 0x9d, 0x80, 0x09, 0x7b, 0x85, 0xb0, 0x3a, 0xa8, 0x0d, 0xf5, 0x33, 0x68, 0xf3, 0x20, 0x1b, 0xdd, 0x1d, 0x82, 0x9a, 0x08, 0x13, 0x76, 0xea, 0xf1, 0x78, 0x8b, 0x4a, 0x02, 0xe0, 0x7f, 0xc7, 0x4b, 0xd3, 0x00, 0x00
};
        std::string repeated;
        for (int i = 0; i < 9; ++i) repeated += "abcabcabcabcabcd";
        std::string bytes;
        for (char c = 0; c < 40; ++c) bytes += c;
        const auto expected = "Cheeky Cheeky Cheeky foveated " + repeated + bytes + "foveated Cheekyfoveated Cheekyfoveated Cheeky";
        std::vector<BYTE> out(expected.size());
        Lzma2::unpack(packed, out);
        require(std::string(out.begin(), out.end()) == expected, "LZMA2 data is unpacked");
        const auto refused = [&](const std::vector<BYTE>& data, std::size_t size) {
            std::vector<BYTE> ignored(size);
            try { Lzma2::unpack(data, ignored); return false; } catch (const std::runtime_error&) { return true; }
        };
        for (std::size_t length = 0; length < packed.size(); ++length) require(refused({packed.begin(), packed.begin() + length}, expected.size()), "Cut data is refused");
        require(refused(packed, expected.size() - 1) && refused(packed, expected.size() + 1) && refused({2, 0, 0, 65, 0}, 1), "So is data of another size");
        for (std::size_t i = 0; i < packed.size(); ++i) { auto damaged = packed; damaged[i] ^= 0x55; refused(damaged, expected.size()); } // Never writes outside.
        const std::vector<BYTE> stored{1, 0, 2, 'a', 'b', 'c', 0};
        RemoteFile file{L"", L"", 0, 7, 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"};
        require(unpack(file, stored) == std::vector<BYTE>{'a', 'b', 'c'}, "The expected file is accepted");
        file.sha256 = nvidia_files[dlss5_file].library.sha256;
        bool kept = true;
        try { unpack(file, stored); } catch (const std::runtime_error&) { kept = false; }
        require(!kept, "Any other file is refused");
        file = {L"", L"", 0, 3, 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"};
        const auto plain = [&](const std::vector<BYTE>& data) { try { return unpack(file, data).size() == 3; } catch (const std::runtime_error&) { return false; } };
        require(plain({'a', 'b', 'c'}) && !plain({'a', 'b', 'd'}) && !plain({'a', 'b'}), "A file that is not packed is checked too");

        const auto target = root / "shared" / "NGX" / nr_file;
        const std::vector<BYTE> first{'1'}, second{'2'}, third{'3'};
        save_shared(target, first);
        require(read(target) == "1", "The shared folder is made when needed");
        save_shared(target, second);
        const auto only = [&] { return std::distance(fs::directory_iterator(target.parent_path()), fs::directory_iterator()) == 1; };
        require(read(target) == "2" && only(), "An update leaves nothing behind");
        {
            const Handle in_use(CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
            bool saved = true;
            try { save_shared(target, third); } catch (const std::runtime_error&) { saved = false; }
            require(in_use && !saved, "A file that cannot be moved is reported");
        }
        require(read(target) == "2" && only(), "And stays as it was");
        fs::copy_file(bin / "CheekyOpenXRLayer.dll", target, fs::copy_options::overwrite_existing);
        const auto loaded = LoadLibraryExW(target.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
        save_shared(target, third);
        require(loaded && read(target) == "3", "A game that has it loaded does not block an update");
        FreeLibrary(loaded);
        save_shared(target, first);
        require(only(), "Its old file goes the next time");
        require(version_name({310, 9, 16, 0}) == L"310.9.16" && version_name({1, 2, 3, 4}) == L"1.2.3.4" && FileVersion{310, 8, 0, 0} < nvidia_files[dlss5_file].version &&
            file_version(root / "gone.dll") == FileVersion{} && file_version(L"C:\\Windows\\System32\\kernel32.dll")[0] >= 6, "File versions are read and compared");
    }

    // As load_nr_runtime_module: the shared folder, the host's, the layer's, then the game's.
    const auto layer = root / "nr_layer", nr_game = root / "nr_game", nr_shared = root / "nr_shared";
    fs::create_directories(layer / "Host");
    fs::create_directories(nr_game);
    fs::create_directories(nr_shared);
    require(find_nr(nr_shared, layer, nr_game / "a.exe").empty() && find_nr({}, {}, {}).empty(), "No DLSS 5 file");
    for (const auto& directory : {nr_game, layer, layer / "Host", nr_shared}) {
        write(directory / nr_file, "");
        require(find_nr(nr_shared, layer, nr_game / "a.exe") == directory / nr_file, "The DLSS 5 file the game loads is shown");
    }
    require(find_nr({}, {}, nr_game / "a.exe") == nr_game / nr_file && find_nr({}, layer, {}) == layer / "Host" / nr_file, "Either folder can be unknown");
    const auto steam_library = root / "steam_library" / "SteamApps", game = steam_library / "common" / "Some Rally" / "Game" / "Binaries";
    fs::create_directories(game);
    write(game / "Rally.exe", "");
    write(steam_library / "appmanifest_1.acf", "\"AppState\"\n{\n\"appid\" \"1\"\n\"name\" \"installdir\"\n\"installdir\" \"Other\"\n}");
    require(!steam_app(game / "Rally.exe") && launch_command(game / "Rally.exe").target == (game / "Rally.exe").wstring() &&
        launch_command(game / "Rally.exe").directory == game.wstring(), "A game Steam did not install starts directly in its folder");
    write(steam_library / "appmanifest_4242.acf", "\"AppState\"\n{\n\"appid\"\t\t\"4242\"\n\"UserConfig\" { \"language\" \"x\" }\n\"installdir\"\t\"some rally\"\n}");
    require(steam_app(game / "Rally.exe") == 4242U && launch_command(game / "Rally.exe").target == L"steam://rungameid/4242", "A Steam game starts through Steam");
    require(!steam_app(steam_library / "common" / "Rally.exe") && !steam_app(L"C:\\Rally.exe") && !steam_app(L"Rally.exe"), "Other folders are not Steam games");
    {
        const auto store_steam = root / "store-steam";
        const auto other = root / "other-library";
        const auto folder = other / "steamapps" / "common" / "Store Rally";
        const auto exe = folder / "Bin" / "StoreRally.exe";
        fs::create_directories(store_steam / "steamapps");
        fs::create_directories(store_steam / "logs");
        fs::create_directories(exe.parent_path());
        write(exe, "");
        write(store_steam / "steamapps" / "libraryfolders.vdf", "\"libraryfolders\" {\n \"0\" {\n \"path\" \"" + other.generic_string() + "\"\n }\n }");
        write(other / "steamapps" / "appmanifest_54321.acf",
            "\"AppState\" { \"appid\" \"54321\" \"name\" \"Store Rally\" \"StateFlags\" \"4\" \"installdir\" \"Store Rally\" }");
        write(store_steam / "logs" / "gameprocess_log.txt",
            "AppID 54321 adding PID 11 as a tracked process \"\"" + exe.string() + "\"\"\n");
        std::vector<InstalledGame> titles;
        find_steam_games(titles, store_steam, std::atomic<bool>{false});
        require(titles.size() == 1 && titles.front().game.target == L"steam://rungameid/54321" &&
            lower(titles.front().game.program.wstring()) == lower(exe.wstring()), "Steam discovers another library and uses its recorded program");
        write(folder / "Settings.exe", "");
        write(store_steam / "logs" / "gameprocess_log.txt",
            "AppID 54321 \"" + exe.string() + "\"\nAppID 54321 \"" + (folder / "Settings.exe").string() + "\"\n");
        titles.clear();
        find_steam_games(titles, store_steam, std::atomic<bool>{false});
        require(titles.size() == 1 && titles.front().game.program.empty(), "Ambiguous Steam history does not opt in a guessed executable");

        const auto epic = root / "epic-title", launcher = epic / "Launcher.exe", target = epic / "Game" / "Binaries" / "Win64" / "RealGame.exe";
        fs::create_directories(target.parent_path());
        write(target, "");
        fs::copy_file(bin / "cheeky-ctl.exe", launcher, fs::copy_options::overwrite_existing);
        const auto update = BeginUpdateResourceW(launcher.c_str(), FALSE);
        auto relative = target.lexically_relative(epic).wstring();
        require(update && UpdateResourceW(update, RT_RCDATA, MAKEINTRESOURCEW(201), MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL),
            relative.data(), static_cast<DWORD>((relative.size() + 1) * sizeof(wchar_t))) &&
            EndUpdateResourceW(update, FALSE), "Write a launcher fixture with an embedded Unreal program");
        require(unreal_bootstrap_program(launcher) == target, "Resolve the embedded game path without launching it");
        const auto epic_path = epic.generic_string();
        const auto manifest = "{\n \"AppCategories\" : [ \"games\" ],\n \"MainGameAppName\" : \"\",\n"
            " \"AppName\" : \"test-app\",\n \"CatalogNamespace\" : \"test-space\",\n \"CatalogItemId\" : \"test-item\",\n"
            " \"DisplayName\" : \"Epic Test\",\n \"LaunchExecutable\" : \"Launcher.exe\",\n \"InstallLocation\" : \"" + epic_path + "\"\n}";
        const auto imported = epic_game(manifest);
        require(imported && imported->game.program == target &&
            imported->game.target == L"com.epicgames.launcher://apps/test-space%3Atest-item%3Atest-app?action=launch&silent=true",
            "Epic imports pretty-printed manifests and keeps the store launch action");

        RegistryScratch scratch(HKEY_CURRENT_USER);
        const struct RestoreStoreData {
            std::wstring previous;
            ~RestoreStoreData() { SetEnvironmentVariableW(L"LOCALAPPDATA", previous.c_str()); }
        } restore{environment(L"LOCALAPPDATA")};
        require(SetEnvironmentVariableW(L"LOCALAPPDATA", (root / "store-settings").c_str()), "Use isolated store profiles");
        const auto& pending = titles.front().game;
        const auto selection = store_selection(pending.target);
        require(add_store_game(pending) && launch_command_for_game(selection).target == pending.target, "A store game can be added and launched before its executable is known");
        require(already_added(pending, list_games({})), "The picker hides an added title awaiting its executable");
        Game store_choice;
        store_choice.executable = selection;
        store_choice.store_target = pending.target;
        require(!prefers_openxr_launch(store_choice) && remember_openxr_launch(store_choice) && prefers_openxr_launch(store_choice),
            "An unresolved store title can save its OpenXR launch preference");
        Game manual_choice;
        manual_choice.executable = L"manual-openxr-preference.exe";
        require(!prefers_openxr_launch(manual_choice) && remember_openxr_launch(manual_choice) && prefers_openxr_launch(manual_choice),
            "A manually added game has an independent OpenXR launch preference");
        Settings edited;
        std::string message;
        require(load_settings(selection, edited, message) && edited.width == Settings{}.width,
            "An unknown executable has editable defaults");
        const auto draft = store_settings_file(pending.target);
        const std::string legacy = "Width=0.62\n";
        require(!fs::exists(draft) && RegSetKeyValueW(HKEY_CURRENT_USER, store_settings_key, pending.target.c_str(), REG_BINARY,
            legacy.data(), static_cast<DWORD>(legacy.size())) == ERROR_SUCCESS, "Set up a registry draft from an earlier build");
        const auto migrated = settings_file_to_open(selection, message);
        require(migrated == draft && fs::is_regular_file(draft), "Open settings folder migrates the old draft: " + message);
        require(cheeky::foveated_dlss::read_settings_file(draft, edited, message) && std::abs(edited.width - .62F) < .0001F,
            "The normal INI parser reads the migrated setting");
        require(RegGetValueW(HKEY_CURRENT_USER, store_settings_key, pending.target.c_str(), RRF_RT_REG_BINARY, nullptr, nullptr, nullptr) == ERROR_FILE_NOT_FOUND,
            "The registry draft is removed after the INI is saved");
        require(change_settings(selection, "FgEnabled=true\n", message) &&
            send_command(selection, "defaults_fg", {}, message) &&
            change_settings(selection, "Width=0.72\n", message) &&
            load_settings(selection, edited, message) && std::abs(edited.width - .72F) < .0001F && !edited.fg.enabled,
            "Draft edits and page resets can be read back before identification");
        { std::ofstream file(draft, std::ios::app); file << "\r\n; A manual edit\r\n  FgFeather = 0.07\r\n[OtherSection]\r\nHeight=0.91\r\n"; }
        require(load_settings(selection, edited, message) && std::abs(edited.fg.feather - .07F) < .0001F &&
            edited.height == Settings{}.height, "The pending INI uses the normal parser for manual edits");
        const auto executable_name = lower(exe.filename().wstring());
        Settings existing;
        existing.height = .61F;
        existing.fg.enabled = true;
        require(save_settings(executable_name, existing, message), "An existing exe profile has unrelated settings");
        require(!bind_store_game(folder.parent_path() / "Store Rally Extra" / "StoreRally.exe", L"") &&
            !bind_store_game(folder / "gamelaunchhelper.exe", L""), "An adjacent game or Xbox helper cannot claim the pending title");
        require(bind_store_game(exe, L"") && opted_in(L"storerally.exe") && known_path(L"storerally.exe") == exe &&
            launch_command_for_game(L"storerally.exe").target == pending.target, "First OpenXR startup binds the executable and keeps the storefront launch");
        const auto identified = list_games({});
        const auto bound = std::ranges::find(identified, executable_name, &Game::executable);
        require(bound != identified.end() && prefers_openxr_launch(*bound), "The OpenXR preference follows the identified store game");
        require(load_settings(executable_name, edited, message) && std::abs(edited.width - .72F) < .0001F &&
            std::abs(edited.height - .61F) < .0001F && std::abs(edited.fg.feather - .07F) < .0001F &&
            !edited.fg.enabled && !fs::exists(draft), "Identification merges the pending INI into existing exe settings");
        require(settings_file_to_open(selection, message) == settings_file(executable_name),
            "Open settings folder follows the exe profile after identification");
        require(change_settings(selection, "Width=0.66\n", message) &&
            load_settings(executable_name, edited, message) && std::abs(edited.width - .66F) < .0001F,
            "An edit queued with the old store key reaches the identified profile");
        require(initial_game_selection(list_games({}), selection) == L"storerally.exe" &&
            remove_game(L"storerally.exe") && !already_added(pending, list_games({})), "The list follows the bound profile and allows a removed title to be added again");

        const StoreGame package{L"shell:AppsFolder\\Cheeky.Test_8wekyb3d8bbwe!App", L"Protected Xbox title", {},
            L"Cheeky.Test_8wekyb3d8bbwe", {}};
        const auto xbox_selection = store_selection(package.target);
        require(add_store_game(package), "Add an unresolved Xbox package");
        const auto xbox_draft = settings_file_to_open(xbox_selection, message);
        require(xbox_draft == store_settings_file(package.target) && xbox_draft != draft && fs::is_regular_file(xbox_draft),
            "An Xbox package ID has its own Windows-safe settings folder");
        require(set_store_game_enabled(xbox_selection, false) &&
            !store_game_enabled(package.target) && !bind_store_game(exe, L"Cheeky.Other_8wekyb3d8bbwe") &&
            bind_store_game(exe, package.family) && launch_command_for_game(L"storerally.exe").target == package.target &&
            !opted_in(executable_name),
            "A protected Xbox title keeps its launch target and switch state when its package identifies the exe");

        const auto fresh_folder = root / "Fresh store game";
        const auto fresh_exe = fresh_folder / "FreshStoreGame.exe";
        fs::create_directories(fresh_folder);
        write(fresh_exe, "");
        const StoreGame fresh{L"steam://rungameid/234567801", L"Fresh title", fresh_folder};
        const auto fresh_selection = store_selection(fresh.target);
        require(add_store_game(fresh), "Add an unresolved title without a draft");
        const auto fresh_draft = settings_file_to_open(fresh_selection, message);
        require(fresh_draft == store_settings_file(fresh.target) && fresh_draft != draft && fs::is_regular_file(fresh_draft) &&
            read(fresh_draft).find("[CheekyFoveatedDLSS]") != std::string::npos, "Opening an unused profile creates its own INI");
        write(fresh_draft, "[CheekyFoveatedDLSS]\r\n; Keep the draft unchanged when there is no existing file\r\nWidth=0.64\r\n");
        const auto fresh_text = read(fresh_draft);
        require(bind_store_game(fresh_exe, L"") && !fs::exists(fresh_draft) && read(settings_file(fresh_exe)) == fresh_text,
            "Detection moves the normal INI to a fresh executable profile");

        auto with_uevr = titles.front();
        const auto profile = root / "UEVR" / exe.stem();
        const std::vector<UevrGame> profiles{{exe, profile}, {folder.parent_path() / "Other" / exe.filename(), root / "Other"}};
        match_store_uevr(with_uevr, profiles);
        require(with_uevr.game.program == exe && with_uevr.uevr == profile,
            "The picker can identify an unresolved title using an existing UEVR log from its own installation");
        auto ambiguous = titles.front();
        match_store_uevr(ambiguous, {{exe, profile}, {folder / "Another.exe", root / "Another"}});
        require(ambiguous.game.program.empty() && ambiguous.uevr.empty(), "Two UEVR candidates cannot identify a store title");
    }
    require(!launch_command({}).problem.empty() && !launch_command(game / "Gone.exe").problem.empty(), "A missing game is explained");
    require(other_cheeky(game / "Rally.exe").empty(), "No other Cheeky beside the game");
    write(game / "CheekyFoveatedDLSS.asi", "");
    require(other_cheeky(game / "Rally.exe") == game / "CheekyFoveatedDLSS.asi", "Another Cheeky beside the game is found");
    require(readable_name(L"ZeroCaliber_2-Win64-Shipping") == L"Zero Caliber 2" && readable_name(L"FlightSimulator2024") == L"Flight Simulator 2024" &&
        readable_name(L"LMUltimate") == L"LMUltimate", "Program names become readable");
    require(short_code(L"Zero Caliber 2") == L"ZC2" && short_code(L"Flight Simulator 2024") == L"FS24" && short_code(L"LMUltimate") == L"LMU" &&
        short_code(L"dirtrally2") == L"DIRT2" && short_code(L"X") == L"X" && short_code(L"2048") == L"2048" && short_code(L" _ ") == L"?", "Short names for the game list");

    // <root>\\unreal\\{Engine, Game\\Binaries\\Win64\\Game.exe}
    const auto unreal = root / "unreal", program = unreal / "Game" / "Binaries" / "Win64" / "Game.exe", plugin = unreal / "Engine" / "Plugins" / "DLSS" / "Win64";
    const std::atomic<bool> go{}, halt{true};
    fs::create_directories(program.parent_path());
    fs::create_directories(plugin);
    write(program, "");
    require(game_folder(program) == unreal && game_folder(game / "Rally.exe") == steam_library / "common" / "Some Rally" &&
        game_folder(root / "plain" / "Plain.exe") == root / "plain" && game_folder(L"C:\\Bin\\a.exe") == L"C:\\Bin", "The whole game's folder is searched");
    write(program.parent_path() / "nvngx_dlssnr.dll", "");
    write(program.parent_path() / "sl.dlss_nr.dll", "");
    fs::create_directories(program.parent_path() / "CheekyFoveatedDLSS");
    write(program.parent_path() / "CheekyFoveatedDLSS" / "nvngx_dlss.dll", "");
    require(find_dlss(unreal, go).state == GameDlss::none, "DLSS 5 files and Cheeky's own copies are not the game's DLSS");
    require(find_dlss(unreal, halt).state == GameDlss::unknown && find_dlss(unreal / "gone", go).state == GameDlss::unknown && find_dlss({}, go).state == GameDlss::unknown,
        "An unfinished search finds nothing out");
    write(plugin / "NVNGX_DLSS.dll", "");
    write(plugin / "nvngx_dlssd.dll", "");
    write(plugin / "sl.dlss_g.dll", "");
    const auto dlss = find_dlss(unreal, go);
    require(dlss.state == GameDlss::found && dlss.parts == (dlss_upscaling | dlss_frame_generation | dlss_ray_reconstruction), "DLSS is found in the engine's folder");
    require(dlss.files[0] == plugin / "NVNGX_DLSS.dll" && dlss.files[1] == plugin / "nvngx_dlssd.dll" && dlss.files[2].empty(), "And where each file is");
    write(program.parent_path() / "nvngx_dlss.dll", "");
    require(find_dlss(unreal, go, program.parent_path()).files[0] == program.parent_path() / "nvngx_dlss.dll", "The copy beside the program counts");
    {
        const auto json_path = [](const fs::path& path) { std::string out; for (const char c : path.string()) out += c == '\\' ? std::string("\\\\") : std::string(1, c); return out; };
        const auto loaded = [&](const char* kind, const char* version, const fs::path& path) {
            return std::string("{\"kind\":\"") + kind + "\",\"version\":\"" + version + "\",\"path\":\"" + json_path(path) + "\"}";
        };
        const auto running = [&](const std::string& files) { return read_status("{\"protocol\":1,\"ready\":true,\"settings\":{},\"game_dlss\":{\"state\":\"active\"" + files + "}}"); };
        const auto status = running(",\"files\":[" + loaded("sr", "310.6.0.0", plugin / "nvngx_dlss.dll") + "," + loaded("sr", "310.9.16.0", "C:/ProgramData/NVIDIA/NGX/models//dlss/versions/1/files/160.bin") + "," +
            loaded("fg", "310.8.0.0", shared_directory() / fg_file) + "]");
        constexpr FileVersion own{310, 9, 16, 0}, earlier{310, 6, 0, 0};
        const auto lines = dlss_lines(status, dlss, true, {});
        require(lines.size() == 3 && lines[0].text == L"310.6.0, the game's copy\n310.9.16, NVIDIA's shared copy" && !lines[0].old, "A running game shows what it loaded, and the newest counts");
        require(lines[1].text == L"Unknown version, not loaded" && !lines[1].old && lines[2].text == L"310.8.0, Cheeky's copy" && !lines[2].old, "Only the game's own copy is called old");
        const auto old = dlss_lines(running(",\"files\":[" + loaded("sr", "310.6.0.0", plugin / "nvngx_dlss.dll") + "," + loaded("fg", "310.6.0.0", plugin / "nvngx_dlssg.dll") + "]"), {}, true, own);
        require(old.size() == 2 && old[0].old && old[0].text == L"310.6.0, the game's copy (old)", "An old version is marked");
        require(old[1].text == L"310.6.0, older than Cheeky's" && !old[1].old, "But not for frame generation, which DLSS Swapper does not help");
        require(dlss_lines(running(",\"files\":[" + loaded("fg", "310.9.20.0", plugin / "nvngx_dlssg.dll") + "," + loaded("fg", "310.9.16.0", shared_directory() / fg_file) + "]"), {}, true, own)[0].text ==
            L"310.9.16, Cheeky's copy", "Cheeky's copy is shown when it is loaded");
        require(dlss_lines(running(",\"files\":[]"), {}, true, own)[0].text == L"310.9.16, Cheeky's copy, not loaded", "Or that it is not");
        {
            const auto folder = root / "swapper";
            const struct Key { std::wstring name = L"Software\\CheekyFoveatedDLSS\\Companion\\TestSwapper"; ~Key() { RegDeleteTreeW(HKEY_CURRENT_USER, name.c_str()); } } test_key;
            const auto found = [&] { return installed_swapper(HKEY_CURRENT_USER, test_key.name.c_str()); };
            require(found().empty(), "DLSS Swapper is not installed");
            RegSetKeyValueW(HKEY_CURRENT_USER, test_key.name.c_str(), L"InstallLocation", REG_SZ, folder.c_str(), static_cast<DWORD>((folder.wstring().size() + 1) * sizeof(wchar_t)));
            require(found().empty(), "Its folder is gone");
            fs::create_directories(folder);
            std::ofstream(folder / "DLSS Swapper.exe") << "x";
            require(found() == (folder / "DLSS Swapper.exe").wstring(), "It is installed");
        }
        const auto frame_gen = [&](const DlssFiles& files, const std::optional<FileVersion>& shared) { return dlss_lines({}, files, true, shared).back().text; };
        DlssFiles has{GameDlss::found, dlss_frame_generation};
        has.files[2] = plugin / "nvngx_dlssg.dll";
        has.versions[2] = earlier;
        require(frame_gen({}, {}) == L"None in this game" && frame_gen(has, {}) == L"310.6.0, older than Cheeky's" && frame_gen(has, own) == L"310.9.16, Cheeky's copy", "Before a start, the file Cheeky would use");
        require(offers_frame_gen({}, true, false) && offers_frame_gen(has, true, false) && !offers_frame_gen(has, true, true) && !offers_frame_gen(has, false, false) && !offers_frame_gen({}, false, false),
            "The download is for DLSS games without the file or with an older one");
        has.versions[2] = own;
        require(frame_gen(has, {}) == L"310.9.16, the game's copy" && !offers_frame_gen(has, true, false), "A game with the same version needs none");
        require(dlss_lines({}, {}, false, own).empty() && !running("").lists_dlss && dlss_lines(running(""), dlss, true, {}).size() == 3 && dlss_lines({}, dlss, true, {})[0].text == L"Unknown version",
            "Without a list from the game, its folder is shown");
    }

    const auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    require(icon_size(bin / "CheekyCompanion.exe") == 256 && icon_size(bin / "cheeky-ctl.exe") == 0 && icon_size(root / "gone.exe") == 0, "A program's icon is measured");
    require(!game_icon(bin / "cheeky-ctl.exe"), "A program without an icon has none");
    if (SUCCEEDED(initialized)) CoUninitialize();

    const auto paced = read_status(R"({"protocol":1,"ready":true,"frame":{"present_ms":20},"settings":{}})");
    require(paced.game_fps == 50 && paced.headset_fps == 0, "The game's own frame rate without frame generation");
    {
        namespace card = cheeky::performance_card;
        card::Numbers sent;
        sent.game_fps = 44.5; sent.headset_fps = 89; sent.frame_ms = 22.47; sent.low_fps = 31; sent.budget_ms = 11.1; sent.missed = 3.25; sent.cpu_ms = 9.5;
        sent.load.gpu_valid = sent.load.cpu_valid = true; sent.load.gpu_busy = 97.5; sent.load.vram_total_used = 12ULL << 30; sent.load.vram_capacity = 24ULL << 30; sent.load.gpu_flow = 12;
        sent.dlss5 = Dlss5RunState::running; sent.frame_gen = card::RunState::waiting;
        sent.frames = {22.5F, 11, 30.25F};
        sent.passes = {{L"GAME RENDER", 12.5}, {L"FRAME \"GEN\"", 5, 2, 1.5, 1, true, false}, {L"DLSS 5", 6, 6, 0, 0, false, true}};
        const auto got = read_status("{\"protocol\":1,\"ready\":true,\"settings\":{},\"performance_overlay\":" + card::to_json(sent) + "}").performance;
        require(got && got->game_fps == 44.5 && got->budget_ms == 11.1 && got->missed == 3.25 && got->load.gpu_valid && got->load.gpu_busy == 97.5 &&
            got->load.vram_total_used == sent.load.vram_total_used && got->load.vram_capacity == sent.load.vram_capacity && got->load.gpu_flow == 12 &&
            got->dlss5 == Dlss5RunState::running && got->frame_gen == card::RunState::waiting, "The headset overlay's numbers arrive");
        require(got->frames.size() == 3 && std::abs(got->frames[2] - 30.25F) < .1F && got->passes.size() == 3 && got->passes[0].total == 12.5 && got->passes[1].name == L"FRAME GEN" &&
            got->passes[1].split && got->passes[1].periphery == 1.5 && got->passes[2].focus_only, "With the frame times and the parts");
        require(!paced.performance, "No numbers without asking for them");
        sent.frames.assign(150, 12345.6F);
        require(card::to_json(sent).size() < 65536 && read_performance(card::to_json(card::Numbers{})).frames.empty(), "They fit the pipe");
    }
    {
        const auto folder = root / "old_cheeky"; // With older installations in the game's folder.
        fs::create_directories(folder / "CheekyFoveatedDLSS");
        const auto program = folder / "Game.exe";
        write(program, "");
        const std::wstring marked = L"xx CheekyFoveatedDLSS xx";
        const std::string mark(reinterpret_cast<const char*>(marked.data()), marked.size() * sizeof(wchar_t));
        write(folder / "dxgi.dll", "another mod");
        write(folder / "CheekyFoveatedDLSS" / "CheekyFoveatedDLSSHost.dll", "host");
        require(cheeky_loaders(folder).empty() && cheeky_folder(folder) == folder / "CheekyFoveatedDLSS", "Another mod's loader is not Cheeky's");

        const std::vector<Layer> fine{{bin / "xr_apilayer_cheeky_foveated_dlss.json", L"CHEEKY", true, true}, {L"C:\\other.json", L"other", false, false}};
        SetupCheck setup{L"game.exe", program, {}, true, false, false};
        auto problems = find_problems(setup, fine);
        require(problems.size() == 1 && problems[0].harmless && problems[0].fix == Fix::clean_up && problems[0].files.size() == 1, "A folder without its loader is harmless");
        require(!problems[0].legacy_dxgi, "A non-Cheeky DXGI file does not trigger an Overview warning");
        require(find_problems(setup, {}).size() == 2 && find_problems(setup, {{fine[0].manifest, L"", false, true}}).front().title == L"Cheeky's OpenXR layer is turned off", "The layer must be installed and on");
        {
            auto off = setup; off.layer_off = true;
            const auto found = find_problems(off, fine);
            require(found.size() == 3 && found[0].fix == Fix::layer_on && !found[0].harmless && found[1].fix == Fix::layer_off && found[1].harmless, "The layer's own switch is a problem the app can fix");
            require(find_problems(off, {{fine[0].manifest, L"", false, true}}).front().fix == Fix::layer_on, "Also when Windows has it off");
        }
        {
            const RegistryScratch machine(HKEY_LOCAL_MACHINE), user(HKEY_CURRENT_USER);
            const std::wstring manifest = L"C:\\Cheeky\\XR_APILAYER_CHEEKY_foveated_dlss.json", other = L"C:\\other.json";
            const auto value = [](const std::wstring& name) { DWORD number = 99, bytes = sizeof(number); RegGetValueW(HKEY_LOCAL_MACHINE, layers_key, name.c_str(), RRF_RT_REG_DWORD, nullptr, &number, &bytes); return number; };
            require(windows_layer() == LayerState::missing && set_windows_layer(true) == ERROR_FILE_NOT_FOUND && value(manifest) == 99, "A layer that is not installed is not added");
            const DWORD on = 0;
            for (const auto& name : {other, manifest}) require(RegSetKeyValueW(HKEY_LOCAL_MACHINE, layers_key, name.c_str(), REG_DWORD, &on, sizeof(on)) == ERROR_SUCCESS, "List the layers");
            require(windows_layer() == LayerState::on && layer_directory() == L"C:\\Cheeky", "Installed and on");
            require(set_windows_layer(false) == ERROR_SUCCESS && windows_layer() == LayerState::off && value(manifest) == 1 && value(other) == 0, "Off in Windows, other layers stay");
            require(layer_directory() == L"C:\\Cheeky" && openxr_layers().size() == 2 && !openxr_layers()[1].enabled, "Its folder is still known");
            require(set_windows_layer(true) == ERROR_SUCCESS && windows_layer() == LayerState::on && value(manifest) == 0 && value(other) == 0, "And on again");
        }
        write(folder / "version.dll", "xx" + mark);
        write(folder / "CheekyFoveatedDLSS.asi", "");
        setup.enabled = false; setup.nr_on = true;
        auto layers = fine; layers[1].enabled = true;
        problems = find_problems(setup, layers);
        require(problems.size() == 4 && problems[0].fix == Fix::turn_on && problems[1].fix == Fix::clean_up && !problems[1].harmless && problems[1].files.size() == 3 &&
            problems[2].fix == Fix::download_nr && problems[3].harmless && problems[3].text.find(L"1. Cheeky, 2. other") != std::wstring::npos, "Problems come first, then what is good to know");

        // The test's own files are deleted for good, so they don't fill the Recycle Bin.
        constexpr FILEOP_FLAGS quiet = FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
        write(folder / "CheekyFoveatedDLSS-Loader.log", "log");
        fs::create_directories(folder / "CheekyFoveatedDLSS" / "support");
        write(folder / "CheekyFoveatedDLSS" / "support" / "old.zip", "zip");
        write(folder / "version.txt", "the game's");
        const auto files = old_cheeky(folder);
        require(files.size() == 4 && files[2] == folder / "CheekyFoveatedDLSS" && files[3].extension() == ".log", "Loaders come first, then what they load and their log");
        {
            const auto used = CreateFileW(files[0].c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            require(used != INVALID_HANDLE_VALUE && !clean_up({files[0]}, nullptr, quiet) && fs::exists(files[0]), "A file in use stays, and is reported");
            CloseHandle(used);
        }
        require(clean_up(files, nullptr, quiet) && old_cheeky(folder).empty() && !fs::exists(folder / "CheekyFoveatedDLSS") && !fs::exists(files[3]), "Clean up removes all of it");
        require(read(folder / "dxgi.dll") == "another mod" && read(folder / "version.txt") == "the game's" && fs::exists(program), "And nothing of the game or of other mods");
        require(!clean_up({}, nullptr, quiet) && find_problems(setup, fine).back().fix != Fix::clean_up, "Then nothing is left to find");
        write(folder / "CheekyFoveatedDLSS-Loader.log", "log");
        require(old_cheeky(folder).empty(), "A log alone is not worth a message");

        const auto steam_folder = root / "steamapps" / "common" / "Steam Game";
        const auto old_dxgi = steam_folder / "dxgi.dll";
        const auto chained_dxgi = steam_folder / "dxgi2.dll";
        const auto runtime_folder = steam_folder / "CheekyFoveatedDLSS";
        const auto vulkan_layer = steam_folder / "CheekyVulkanLayer.dll";
        const auto loader_log = steam_folder / "CheekyFoveatedDLSS-Loader.log";
        fs::create_directories(runtime_folder);
        write(old_dxgi, mark);
        write(chained_dxgi, "another mod");
        write(runtime_folder / "CheekyFoveatedDLSSHost.dll", "host");
        write(vulkan_layer, "Cheeky Vulkan layer");
        write(loader_log, "log");
        SetupCheck pending{store_selection(L"steam://rungameid/1174180"), {}, {}, true};
        pending.install_folder = steam_folder;
        problems = find_problems(pending, fine);
        require(problems.size() == 1 && problems[0].fix == Fix::clean_up &&
            problems[0].legacy_dxgi &&
            problems[0].files == std::vector<fs::path>{old_dxgi, runtime_folder, vulkan_layer, loader_log} &&
            problems[0].text.find(L"dxgi2.dll") != std::wstring::npos,
            "Cleanup finds legacy files in the Steam folder before the executable is known and keeps the chained mod");
        const auto marker = cheeky::native_vr::marker(steam_folder);
        write(marker, "managed");
        require(find_problems(pending, fine).empty(), "Folder-based cleanup does not offer to remove a managed proxy");
        fs::remove(marker);
        require(clean_up({old_dxgi, runtime_folder, loader_log}, nullptr, quiet), "Simulate cleanup from before Vulkan was included");
        problems = find_problems(pending, fine);
        require(problems.size() == 1 && problems[0].harmless && problems[0].fix == Fix::clean_up &&
            !problems[0].legacy_dxgi && problems[0].files == std::vector<fs::path>{vulkan_layer},
            "Cleanup still finds the Vulkan layer after the other files are gone and clears the Overview warning");
        require(clean_up(problems[0].files, nullptr, quiet) && !fs::exists(vulkan_layer) && fs::exists(chained_dxgi) &&
            find_problems(pending, fine).empty(), "Removing the leftover Vulkan layer keeps the other mod");
        require(legacy_dxgi_version({}) && legacy_dxgi_version({0, 6, 3}) && legacy_dxgi_version({0, 7, 0, 1}) &&
            !legacy_dxgi_version({0, 7, 1}) && !legacy_dxgi_version({1, 0, 0}), "Overview warns through Cheeky 0.7.0");
    }
    {
        const RegistryScratch machine(HKEY_LOCAL_MACHINE), user(HKEY_CURRENT_USER);
        const auto before = environment(L"LOCALAPPDATA");
        const struct RestoreLocalData {
            const std::wstring& path;
            ~RestoreLocalData() { SetEnvironmentVariableW(L"LOCALAPPDATA", path.c_str()); }
        } restore{before};
        require(SetEnvironmentVariableW(L"LOCALAPPDATA", (root / "selected_game").c_str()), "Use isolated game profiles");
        const auto first = root / "CheekySelectionA.exe", second = root / "CheekySelectionB.exe";
        const std::wstring a = L"cheekyselectiona.exe", b = L"cheekyselectionb.exe";
        write(first, ""); write(second, "");
        remember_path(first); remember_path(second);
        require(set_opted_in(a, true) && set_opted_in(b, true), "List both games");
        const auto reopen = [] { return initial_game_selection(list_games(startup_kept_games()), last_selected_game()); };
        require(last_selected_game().empty() && reopen() == a,
            "With no saved preference, open the first game");
        require(remember_selected_game(second.filename().wstring()) && last_selected_game() == b && reopen() == b,
            "Reopening prefers the selected game to the first game");
        require(set_opted_in(b, false) && reopen() == b,
            "The last selected game can reopen with Cheeky off and no saved settings");
        require(remove_game(b) && reopen() == a,
            "A removed game stays off the list and selection falls back to the first game");
        require(remember_selected_game({}) && last_selected_game().empty() && initial_game_selection({}, b).empty(),
            "Clear the saved selection and handle an empty game list");
    }
    {
        const auto folder = root / "launchers";
        const auto shipping = folder / "Game" / "Binaries" / "Win64" / "Game-Win64-Shipping.exe";
        fs::create_directories(shipping.parent_path());
        fs::create_directories(folder / "Content");
        write(folder / "Game.exe", ""); write(shipping, ""); write(folder / "Content" / "Real.exe", "");
        write(folder / "Content" / "gamelaunchhelper.exe", "");
        write(folder / "Content" / "MicrosoftGame.Config", "<Game><ExecutableList><Executable Name=\"Real.exe\" Id=\"Game\"/></ExecutableList></Game>");
        require(real_program(folder / "Game.exe") == shipping && real_program(shipping).empty(), "Unreal Engine's launcher names the game");
        require(real_program(folder / "Content" / "gamelaunchhelper.exe") == folder / "Content" / "Real.exe" && real_program(folder / "Content" / "Real.exe").empty(), "So does the Xbox app's");
        fs::create_directories(folder / "Named");
        write(folder / "Named" / "MicrosoftGame.Config", "<Game>\n<ShellVisuals StoreLogo=\"a.png\" DefaultDisplayName=\"A Game 2024\"/></Game>");
        require(xbox_config(folder / "Named", L"ShellVisuals", L"DefaultDisplayName") == L"A Game 2024" && xbox_config(folder / "Named", L"ShellVisuals", L"Logo").empty() &&
            xbox_config(folder / "Named", L"Executable", L"Name").empty() && xbox_config(folder, L"ShellVisuals", L"StoreLogo").empty(), "What an Xbox game says about itself");

        const auto package = folder / "WindowsApps" / "Cheeky.TestGame_1.0.0.0_x64__8wekyb3d8bbwe";
        fs::create_directories(package);
        write(package / "MicrosoftGame.Config", "<Game><Identity Name=\"Cheeky.TestGame\" Publisher=\"CN=Microsoft Corporation, O=Microsoft Corporation, L=Redmond, S=Washington, C=US\"/>"
            "<ExecutableList><Executable Name=\"Other.exe\" Id=\"Other\"/>\n<Executable\n Name=\"Bin/Real.exe\" Id=\"Game\"/></ExecutableList></Game>");
        require(xbox_app_id(package / "Bin" / "Real.exe") == L"Cheeky.TestGame_8wekyb3d8bbwe!Game" &&
            xbox_app_id(package / "Other.exe") == L"Cheeky.TestGame_8wekyb3d8bbwe!Other" && xbox_app_id(package / "Unlisted.exe").empty(),
            "Use the registered application ID belonging to the selected executable");

        // Done by the app itself: the game takes the launcher's settings and its place in the list.
        const auto before = environment(L"LOCALAPPDATA");
        SetEnvironmentVariableW(L"LOCALAPPDATA", (root / "launcher_data").c_str());
        const struct Restore {
            const std::wstring& before;
            ~Restore() {
                SetEnvironmentVariableW(L"LOCALAPPDATA", before.c_str());
                for (const auto* name : {L"cheekytestlauncher.exe", L"cheekytest-win64-shipping.exe"}) {
                    for (const auto* key : {games_key, paths_key, launchers_key, removed_key}) RegDeleteKeyValueW(HKEY_CURRENT_USER, key, name);
                    RegDeleteTreeW(HKEY_CURRENT_USER, dlss_subkey(name).c_str());
                }
            }
        } restore{before};
        const auto own = folder / "own", starter = own / "CheekyTestLauncher.exe", real = own / "Game" / "Binaries" / "Win64" / "CheekyTest-Win64-Shipping.exe";
        const std::wstring from = L"cheekytestlauncher.exe", to = L"cheekytest-win64-shipping.exe";
        fs::create_directories(real.parent_path());
        write(starter, ""); write(real, "");
        const auto set_up = [&] {
            fs::create_directories(config_directory(starter));
            write(settings_file(from), "[CheekyFoveatedDLSS]\r\nWidth=0.7\r\n");
            remember_path(starter);
            require(set_opted_in(from, true), "The launcher is on");
            set_dlss_flag(from, L"ShowAll", true);
        };
        const auto names = [] { std::set<std::wstring> all; for (const auto& entry : list_games({})) all.insert(entry.executable); return all; };
        set_up();
        const auto find = [&](const std::wstring& name) { for (const auto& entry : list_games({})) if (entry.executable == name) return entry; return Game{}; };
        auto entry = find(from);
        require(replacement(entry) == real, "The app finds the launcher");
        entry.pid = 1;
        require(replacement(entry).empty() && replacement(Game{}).empty(), "Not one that runs Cheeky now, or has no path");
        entry.pid = 0;
        write(config_directory(starter) / "CheekyFoveatedDLSS-OpenXR.log", "");
        require(replacement(entry).empty(), "Nor one that Cheeky ran in");
        fs::remove(config_directory(starter) / "CheekyFoveatedDLSS-OpenXR.log");
        write(config_directory(starter) / "icon.png", "");
        require(names().contains(from) && launcher_of(real).empty() && launch_command(real).target == real.wstring(), "Before: only the launcher is listed");
        require(replace_launcher(starter, real).empty(), "The launcher is replaced");
        require(!names().contains(from) && names().contains(to) && opted_in(to) && !opted_in(from), "One entry, which is on");
        require(read(settings_file(to)).find("Width=0.7") != std::string::npos && !fs::exists(config_directory(starter)), "The settings moved");
        require(replacement(find(to)).empty(), "The game itself stays");
        require(dlss_flag(to, L"ShowAll") && !dlss_flag(from, L"ShowAll") && known_path(to) == real && known_path(from).empty(), "So did the rest");
        require(launcher_of(real) == starter && launch_command(real).target == starter.wstring() && launch_command(real).directory == own.wstring(), "Launch still uses the launcher");
        set_up();
        write(settings_file(from), "other");
        require(set_opted_in(from, false) && set_opted_in(to, false) && replace_launcher(starter, real).empty() && !opted_in(to), "A launcher that is off turns nothing on");
        require(read(settings_file(to)).find("Width=0.7") != std::string::npos && read(fs::path(settings_file(from).wstring() + L".bak")) == "other" && !names().contains(from), "The program's own settings stay, the launcher's are kept aside");
        require(set_opted_in(to, true) && remove_game(to) && !opted_in(to) && !names().contains(to) && fs::exists(settings_file(to)), "A removed game is off and not listed; its settings stay");
        require(list_games({to}).size() == list_games({}).size(), "Also when it was listed before");
        require(set_opted_in(to, true) && names().contains(to) && !is_removed(to), "Turned on again, it is back");
        require(remove_game(to), "Remove it again");
        set_removed(to, false);
        require(names().contains(to) && read(settings_file(to)).find("Width=0.7") != std::string::npos, "Added again, with its settings");
        fs::remove(starter);
        require(launcher_of(real).empty() && launch_command(real).target == real.wstring(), "Without its launcher, the program starts directly");
        const auto xbox = launch_command(folder / "Content" / "Real.exe");
        require(xbox.target == (folder / "Content" / "gamelaunchhelper.exe").wstring() && xbox.directory == (folder / "Content").wstring(),
            "Use the helper in its own folder when there is no registered package entry");
    }
    {
        const auto before = environment(L"LOCALAPPDATA"), profile = environment(L"USERPROFILE");
        const auto data = root / "data", temporary = root / "temp";
        fs::create_directories(temporary);
        SetEnvironmentVariableW(L"LOCALAPPDATA", data.c_str());
        const auto settings = config_directory(L"zipped.exe");
        fs::create_directories(settings);
        write(settings / "CheekyFoveatedDLSS.ini", "[CheekyFoveatedDLSS]\r\nEnabled=1\r\n");
        write(settings / "CheekyFoveatedDLSS-OpenXR.log", "opened " + narrow(profile) + "\\secret\\game");
        write(temporary / "CheekyOpenXR-1-2.log", "config=C:\\x\\zipped");
        write(temporary / "CheekyOpenXR-3-4.log", "config=C:\\x\\another");
        const auto zip = create_support_zip({L"zipped.exe", {}, {}, true, false, false}, {}, temporary);
        SetEnvironmentVariableW(L"LOCALAPPDATA", before.c_str());
        const auto files = read_support_zip(zip.file);
        const auto contents = [&](const char* name) { for (const auto& file : files) if (file.name == name) return file.contents; return std::string{}; };
        require(zip.file.parent_path() == settings / "support" && contents("settings.ini").find("Enabled=1") != std::string::npos, "A closed game's settings are in the ZIP");
        require(contents("CheekyFoveatedDLSS-OpenXR.log") == "opened %USERPROFILE%\\secret\\game", "Its logs, without the user's name");
        require(!contents("CheekyOpenXR-1-2.log").empty() && contents("CheekyOpenXR-3-4.log").empty(), "Only this game's starts");
        require(contents("companion.txt").find("zipped.exe, closed") != std::string::npos && contents("companion.txt").find("OpenXR layers") != std::string::npos &&
            contents("windows-events.txt").find("Graphics driver messages") != std::string::npos, "What the companion knows, and Windows' crash reports");
        for (const auto& file : files) if (file.name != "companion.txt") require(file.contents.find(narrow(profile) + "\\") == std::string::npos, "No user folder in " + file.name);
    }
    { // A game that UEVR starts Cheeky in has its switch and settings in the same places as any other.
        const std::wstring name = L"cheeky-uevr-test.exe";
        const struct Forget {
            const std::wstring& name;
            ~Forget() { RegDeleteKeyValueW(HKEY_CURRENT_USER, uevr_key, name.c_str()); RegDeleteKeyValueW(HKEY_CURRENT_USER, paths_key, name.c_str()); set_opted_in(name, false); set_removed(name, false); }
        } forget{name};
        const auto before = environment(L"LOCALAPPDATA");
        SetEnvironmentVariableW(L"LOCALAPPDATA", (root / "uevr-data").c_str());
        const auto vr = root / "UnrealVRMod", game_profile = vr / "cheeky-uevr-test";
        fs::create_directories(game_profile);
        write(game_profile / "CheekyFoveatedDLSS.ini", "[CheekyFoveatedDLSS]\r\nWidth=0.4\r\n");
        require(uevr_profile(name).empty(), "Other games have no UEVR folder");
        remember_uevr(root / name, game_profile);
        require(uevr_profile(name) == game_profile && settings_file(name) == config_directory(name) / "CheekyFoveatedDLSS.ini", "Settings are where every game has them");
        const auto listed = [&] {
            for (const auto& entry : list_games({})) if (entry.executable == name) return entry;
            return Game{};
        };
        require(listed().uevr == game_profile && !listed().enabled, "The game is listed, and off until it is turned on");
        require(set_opted_in(name, true) && listed().enabled, "With the switch of every game");
        std::string message;
        Settings settings;
        require(load_settings(name, settings, message) && settings.width == .4F && fs::exists(settings_file(name)), "Settings from UEVR's folder are carried over");
        require(change_settings(name, "Width=0.3\nFgReleasePoint=5\n", message) && load_settings(name, settings, message) && settings.width == .3F && settings.fg.release_point == 5,
            "Once only, and settings without a control are kept");
        require(read(game_profile / "CheekyFoveatedDLSS.ini").find("Width=0.4") != std::string::npos, "The old file stays as it was");
        const auto problem = [&](const wchar_t* title, bool harmless, UevrState state) {
            SetupCheck setup{name, {}, {}, true, false, false, game_profile};
            setup.in_uevr = state;
            const auto problems = find_problems(setup, {});
            return std::any_of(problems.begin(), problems.end(), [&](const Problem& found) { return found.title == title && found.harmless == harmless; });
        };
        constexpr auto no_bridge = L"Cheeky is not in UEVR yet", old_bridge = L"Cheeky in UEVR is another version";
        require(problem(no_bridge, false, UevrState::missing) && problem(L"Cheeky's OpenXR layer is not installed", true, UevrState::missing), "UEVR needs the bridge, not the layer");
        require(problem(old_bridge, false, UevrState::outdated) && !problem(old_bridge, false, UevrState::current) && !problem(no_bridge, false, UevrState::current), "And the one of this version");
        require(remove_game(name) && !opted_in(name) && listed().executable.empty(), "A UEVR game is removed the same way");
        require(set_opted_in(name, true) && listed().enabled && set_opted_in(name, false), "And comes back when UEVR's menu turns it on");
        write(game_profile / "log.txt", "UEVR's own log");
        const auto zip = create_support_zip({name, {}, {}, true, false, false, game_profile}, {}, root / "temp");
        const auto files = read_support_zip(zip.file);
        require(zip.file.parent_path() == config_directory(name) / "support" && zip.file.filename().wstring().starts_with(L"Cheeky-UEVR-") && zip.summary.find("(UEVR)") != std::string::npos, "Its support ZIP names UEVR");
        require(std::any_of(files.begin(), files.end(), [](const SupportFile& file) { return file.name == "log.txt" && file.contents == "UEVR's own log"; }), "And has UEVR's log");
        require(read_status(R"({"protocol":1,"attached":false})").detached && !read_status(R"({"protocol":1,"attached":false})").reachable && read_status(R"({"protocol":1,"attached":true})").reachable,
            "Turned off while the game runs");
        remember_uevr(root / name, {});
        require(uevr_profile(name).empty(), "Started another way, it is an ordinary game again");
        SetEnvironmentVariableW(L"LOCALAPPDATA", before.c_str());
    }
    { // Set up for UEVR.
        constexpr FILEOP_FLAGS quiet = FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
        const auto vr = root / "SetUp" / "UnrealVRMod", package = root / "SetUp" / "app", programs = root / "SetUp" / "games";
        require(uevr_state(package, vr) == UevrState::none && scan_uevr(vr).empty() && old_uevr_plugins(vr).empty(), "Without UEVR there is nothing to set up");
        const auto game = [&](const std::wstring& folder, const std::wstring& program, const char* menu = nullptr) {
            const auto path = programs / program;
            fs::create_directories(path.parent_path()); write(path, "");
            fs::create_directories(vr / folder / "data");
            const auto name = path.u8string();
            write(vr / folder / "log.txt", "[2026-01-01] [UnrealVR] [info] Start\r\n[2026-01-01] [UnrealVR] [info] [PluginLoader] Module path " + std::string(name.begin(), name.end()) + "\r\nmore\r\n");
            if (menu) write(vr / folder / "data" / "cheeky.txt", menu);
            fs::create_directories(vr / folder / "plugins" / "CheekyFoveatedDLSS"); fs::create_directories(vr / folder / "scripts");
            write(vr / folder / "plugins" / "CheekyFoveatedDLSS.dll", "old"); write(vr / folder / "scripts" / "cheeky_foveated_dlss.lua", "old"); write(vr / folder / "scripts" / "mine.lua", "");
            return path;
        };
        const auto first = game(L"cheeky-scan-one", L"One\\Binaries\\Win64\\Cheeky-Scan-One.exe", "disableMod=0\n"), second = game(L"cheeky-scan-tw\u00f6", L"Two\\Binaries\\Win64\\cheeky-scan-tw\u00f6.exe", "disableMod=1\n");
        game(L"cheeky-scan-one_backup", L"One\\Binaries\\Win64\\Cheeky-Scan-One.exe", "disableMod=0\n");
        game(L"tool", L"Tool\\tool.exe");
        fs::remove(game(L"gone", L"Gone\\Binaries\\Win64\\gone.exe"));
        fs::create_directories(vr / "no-log" / "plugins"); write(vr / "no-log" / "plugins" / "CheekyFoveatedDLSS.dll", "old");
        const auto found = scan_uevr(vr);
        require(found == std::vector<UevrGame>{{first, vr / "cheeky-scan-one", true}, {second, vr / L"cheeky-scan-tw\u00f6", false}}, "Only installed Unreal games in their own folder are found");

        require(uevr_state(package, vr) == UevrState::none, "Without the files beside the app nothing is offered");
        fs::create_directories(package); write(package / "CheekyUEVRBridge.dll", "bridge 1"); write(package / "cheeky_foveated_dlss.lua", "script 1");
        require(uevr_state(package, vr) == UevrState::missing, "Not set up yet");
        fs::create_directories(vr / "UEVR" / "plugins" / "CheekyFoveatedDLSS"); fs::create_directories(vr / "UEVR" / "scripts");
        write(vr / "UEVR" / "plugins" / "CheekyFoveatedDLSS.dll", "old"); write(vr / "UEVR" / "scripts" / "cheeky_foveated_dlss.lua", "old");
        require(install_uevr(package, vr) == ERROR_SUCCESS && uevr_state(package, vr) == UevrState::current && read(vr / "UEVR" / "scripts" / "cheeky_foveated_dlss.lua") == "script 1", "Both files are in UEVR's folder for all games");
        write(package / "cheeky_foveated_dlss.lua", "script 2");
        require(uevr_state(package, vr) == UevrState::outdated, "A newer app has newer files");
        {
            write(package / "CheekyUEVRBridge.dll", "bridge 2");
            const Handle used(CreateFileW((vr / "UEVR" / "plugins" / "CheekyUEVRBridge.dll").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
            require(used && install_uevr(package, vr) != ERROR_SUCCESS && uevr_state(package, vr) == UevrState::outdated && !fs::exists(vr / "UEVR" / "plugins" / "CheekyUEVRBridge.dll.new"), "A file in use is reported, and nothing is left over");
        }
        require(install_uevr(package, vr) == ERROR_SUCCESS && uevr_state(package, vr) == UevrState::current, "Updated");

        const auto old = old_uevr_plugins(vr);
        const auto is_old = [&](const fs::path& file) { return std::find(old.begin(), old.end(), file) != old.end(); };
        require(is_old(vr / "UEVR" / "plugins" / "CheekyFoveatedDLSS.dll") && is_old(vr / "UEVR" / "plugins" / "CheekyFoveatedDLSS") && !is_old(vr / "UEVR" / "scripts" / "cheeky_foveated_dlss.lua"), "The shared script is the new one");
        require(is_old(vr / "cheeky-scan-one" / "scripts" / "cheeky_foveated_dlss.lua") && is_old(vr / "cheeky-scan-one" / "plugins" / "CheekyFoveatedDLSS.dll"), "Old ones in a game's folder are found");
        require(std::none_of(old.begin(), old.end(), [](const fs::path& file) { return file.wstring().find(L"_backup") != std::wstring::npos || file.wstring().find(L"no-log") != std::wstring::npos || file.filename() == "mine.lua"; }), "The user's own copies and scripts are left alone");
        require(clean_up(old, nullptr, quiet) && old_uevr_plugins(vr).empty() && uevr_state(package, vr) == UevrState::current && fs::exists(vr / "cheeky-scan-one" / "scripts" / "mine.lua") &&
            fs::exists(vr / "cheeky-scan-one_backup" / "plugins" / "CheekyFoveatedDLSS.dll"), "Clean up takes only those");

        for (const auto& entry : found) add_uevr_game(entry);
        const auto one = first.filename().wstring(), two = second.filename().wstring();
        const auto games = list_games({});
        const auto has = [&](const std::wstring& name, bool enabled) { return std::any_of(games.begin(), games.end(), [&](const Game& entry) { return entry.executable == lower(name) && entry.enabled == enabled && !entry.uevr.empty() && !entry.path.empty(); }); };
        require(has(one, true) && has(two, false), "Found games are listed, and on only if they were on in UEVR");
        for (const auto& name : {one, two}) { set_opted_in(name, false); remember_uevr(name, {}); RegDeleteKeyValueW(HKEY_CURRENT_USER, paths_key, lower(name).c_str()); }
    }
    {
        require(parse_version("v0.7.0") == FileVersion{0, 7, 0, 0} && parse_version("0.10.2.1-beta3") == FileVersion{0, 10, 2, 1} && parse_version("v1.2-beta") == FileVersion{1, 2, 0, 0} &&
            parse_version("nightly") == FileVersion{} && parse_version("") == FileVersion{} && parse_version("v99999999999.1") == FileVersion{}, "Versions from tags");
        const std::string pages = "https://github.com/ClarkCheekyKent/CheekyFoveatedDLSS/releases/", sha(64, 'a'), other(64, 'b');
        const auto asset = [&](const std::string& tag, const std::string& name, const std::string& hash, const std::string& from = {}) {
            return "{\"uploader\":{\"login\":\"x\"},\"name\": \"" + name + "\",\n \"size\": 4777576, \"digest\":" + (hash.empty() ? "null" : "\"sha256:" + hash + "\"") +
                ", \"browser_download_url\": \"" + (from.empty() ? pages : from) + "download/" + tag + "/" + name + "\"}";
        };
        const auto release = [&](const std::string& tag, const std::string& assets, bool test = false, bool draft = false) {
            return "{\n  \"html_url\": \"" + pages + "tag/" + tag + "\", \"author\": {\"draft\": true}, \"tag_name\": \"" + tag + "\", \"draft\": " + (draft ? "true" : "false") + ", \"prerelease\": " +
                (test ? "true" : "false") + ",\n  \"assets\": [" + assets + "], \"body\": \"A \\\"quoted\\\" {brace] \\r\\n\\\\\"\n}";
        };
        const auto zip = [&](const std::string& tag, const std::string& hash) { return asset(tag, "CheekyFoveatedDLSS-" + tag.substr(1) + "-Standalone-TEST-SIGNED.zip", hash); };
        const auto uevr = asset("v0.7.0", "CheekyFoveatedDLSS-0.7.0-UEVR-TEST-SIGNED.zip", other);
        const auto list = "[" + release("v0.9.0", zip("v0.9.0", sha), false, true) + "," + release("v0.8.0", zip("v0.8.0", sha), true) + ",\n" + release("v0.6.9", zip("v0.6.9", sha)) + "," +
            release("v0.7.0", uevr + "," + zip("v0.7.0", sha)) + "," + release("v0.10.0", uevr) + "," + release("v0.11.0", zip("v0.11.0", "")) + "]";
        auto newest = newest_release(list, false);
        require(newest && newest->version == FileVersion{0, 7, 0, 0} && newest->zip && newest->sha256 == sha && newest->size == 4777576 && newest->page == pages + "tag/v0.7.0" &&
            newest->download == pages + "download/v0.7.0/CheekyFoveatedDLSS-0.7.0-Standalone-TEST-SIGNED.zip", "The highest version with a checked installer, not the first one");
        newest = newest_release(list, true);
        require(newest && newest->version == FileVersion{0, 8, 0, 0}, "Test versions only when asked for, drafts never");
        newest = newest_release("[" + release("v0.8.0", zip("v0.8.0", sha) + "," + asset("v0.8.0", "CheekyCompanionSetup.exe", other) + "," + zip("v0.8.0", sha)) + "]", false);
        require(newest && !newest->zip && newest->sha256 == other && newest->download.ends_with("/CheekyCompanionSetup.exe"), "A release can publish just the renamed installer");
        const auto legacy = newest_release("[" + release("v0.7.0", asset("v0.7.0", "CheekyOpenXRSetup.exe", sha)) + "]", false);
        require(legacy && !legacy->zip && legacy->download.ends_with("/CheekyOpenXRSetup.exe"), "Older direct installer downloads are recognized");
        require(!newest_release("[" + release("v0.8.0", asset("v0.8.0", "CheekyCompanionSetup.exe", sha, "https://example.com/")) + "]", false) && !newest_release("[]", false), "Only from this project's releases");
        require(!release_address(pages + "download/../x", pages, "download/") && !release_address(pages + "tag/v1\" & calc", pages, "tag/"), "Only plain addresses");
        bool refused{};
        try { newest_release(R"({"message":"API rate limit exceeded"})", false); } catch (const std::exception&) { refused = true; }
        require(refused, "An error message is not a list");

        const auto folder = root / "update";
        const std::string setup = "the installer";
        const std::span bytes(reinterpret_cast<const BYTE*>(setup.data()), setup.size());
        const auto saved = save_update(bytes, false, folder);
        require(saved == folder / "CheekyCompanionSetup.exe" && read(saved) == setup, "Save the direct installer under its new name");
        write(folder / "stale.dll", "");
        cheeky::foveated_dlss::write_support_zip(root / "release.zip", {{"dxgi.dll", "loader"}, {"CheekyOpenXRSetup.exe", setup}});
        const auto packed = read(root / "release.zip");
        const auto unpacked = save_update({reinterpret_cast<const BYTE*>(packed.data()), packed.size()}, true, folder);
        require(unpacked == folder / "CheekyOpenXRSetup.exe" && read(unpacked) == setup && !fs::exists(folder / "stale.dll"),
            "Older release ZIPs still work and remove earlier temporary downloads");
        cheeky::foveated_dlss::write_support_zip(root / "release.zip", {{"dxgi.dll", "loader"}});
        const auto empty = read(root / "release.zip");
        refused = false;
        try { save_update({reinterpret_cast<const BYTE*>(empty.data()), empty.size()}, true, folder); } catch (const std::exception&) { refused = true; }
        require(refused, "A release without an installer is refused");
    }
    {
        // Pretend libraries and programs: only their header and a few names count.
        const auto binary = [](const std::string& text, WORD machine = IMAGE_FILE_MACHINE_AMD64) {
            std::string data(256, '\0');
            IMAGE_DOS_HEADER dos{};
            dos.e_magic = IMAGE_DOS_SIGNATURE; dos.e_lfanew = 128;
            std::memcpy(data.data(), &dos, sizeof(dos));
            std::memcpy(data.data() + 132, &machine, sizeof(machine));
            return data + text;
        };
        const auto wide_text = [](const std::string& text) { std::string data; for (const char c : text) { data += c; data += '\0'; } return data; };
        const auto game = root / "SteamVR Game", programs = game / "Shooter" / "Binaries" / "Win64", plugin = game / "Engine" / "Binaries" / "ThirdParty" / "OpenVR" / "Win64", second = game / "Other";
        for (const auto& folder : {programs, plugin, second, game / "x86", game / "backup", game / "mod" / "qvfr", root / "Unity" / "Shooter_Data" / "Plugins"}) fs::create_directories(folder);
        const auto shooter = programs / "Cheeky Test Shooter.exe", library = plugin / openvr_file, other = second / openvr_file;
        const auto valve = binary("Valve"), composite = binary("OpenComposite 1"), newer = binary("OpenComposite 2"), own_build = binary("OpenOVR, the user's own");
        write(shooter, binary(std::string(5U << 20, 'x') + wide_text("openvr_api.dll")));
        write(library, valve); write(other, valve);
        write(game / "x86" / openvr_file, binary("Valve", IMAGE_FILE_MACHINE_I386)); write(game / "backup" / openvr_file, valve); write(game / "mod" / openvr_file, valve);
        const std::atomic<bool> go{};
        require(find_dlss(game, go).vr.managed, "Sim-QVFR is in it");
        fs::remove_all(game / "mod" / "qvfr"); fs::remove(game / "mod" / openvr_file);
        auto found = find_dlss(game, go).vr;
        std::sort(found.copies.begin(), found.copies.end());
        const auto uses = [](const fs::path& program, std::vector<fs::path> copies) { OpenVr vr{std::move(copies)}; read_program(vr, program); return vr; };
        read_program(found, shooter);
        require(found.only_steamvr() && found.copies == std::vector<fs::path>{library, other}, "The 64-bit copies that belong to the game, not those of mods");
        write(programs / "flat.exe", binary("flat"));
        write(programs / "both.exe", binary("openvr_api.dll openxr_loader.dll"));
        write(programs / "old.exe", binary("openvr_api.dll", IMAGE_FILE_MACHINE_I386));
        require(!uses(programs / "flat.exe", found.copies).game && !uses(programs / "old.exe", found.copies).game && !uses(shooter, {}).game,
            "Not a flat game that only has the file, or a 32-bit one");
        auto both = uses(programs / "both.exe", found.copies);
        require(both.game && both.openxr && !both.only_steamvr() && !both.can_install_native_vr(), "A game that knows both can use OpenXR");
        both.seen = true;
        require(both.can_install_native_vr(), "An observed SteamVR run allows the proxy even with OpenXR support present");
        both.works = true;
        require(!both.can_install_native_vr(), "The proxy stays unavailable once native OpenXR is working");
        write(programs / "oculus.exe", binary("LibOVRRT64_1.dll"));
        require(uses(programs / "oculus.exe", {}).can_install_native_vr(), "A LibOVR game can use the native VR proxy without SteamVR files");
        require(uses(programs / "both.exe", {}).openxr, "OpenXR support is detected without SteamVR files");
        write(root / "Unity" / "Shooter.exe", binary("stub")); write(root / "Unity" / "Shooter_Data" / "Plugins" / openvr_file, valve);
        require(uses(root / "Unity" / "Shooter.exe", {root / "Unity" / "Shooter_Data" / "Plugins" / openvr_file}).only_steamvr(), "Unity keeps it in its data folder");
        write(second / "openxr_loader.dll", "");
        require(find_dlss(game, go).vr.openxr, "The folder scan recognizes an OpenXR loader file");
        fs::remove(second / "openxr_loader.dll");
        fs::create_directories(game / "extension" / "internal"); write(game / "extension" / "internal" / "openxr_loader.dll", "");
        fs::create_directories(game / "system" / "x64"); write(game / "system" / "x64" / openvr_file, valve);
        const std::atomic<bool> halted{true};
        const auto early = find_dlss(game, halted).vr;
        require(!find_dlss(game, go).vr.openxr && find_dlss(game, go).vr.copies.size() == 3 && early.copies == std::vector<fs::path>{game / "system" / "x64" / openvr_file},
            "A mod's OpenXR does not count, and the usual places are found even when the search ends early");
        fs::remove_all(game / "system");

        const auto inspect_root = root / "Install folder without exe";
        fs::create_directories(inspect_root / "bin" / "win64");
        const auto plain_dll = inspect_root / openvr_file;
        const auto composite_dll = inspect_root / "bin" / "win64" / openvr_file;
        write(plain_dll, valve);
        write(composite_dll, composite);
        write(backup_of(composite_dll), valve);
        write(other_build_of(composite_dll), own_build);
        const auto folder_dlss = inspect_root / "nvngx_dlss.dll";
        write(folder_dlss, binary("DLSS"));
        const Builds folder_builds{{{0, 1, 0, 0}, sha256(composite)}};
        const auto folder_scan = inspect_store_folder(inspect_root, go, folder_builds);
        require(folder_scan.scan_complete && folder_scan.files[0] == folder_dlss &&
            folder_scan.vr.installed && folder_scan.vr.version == FileVersion{0, 1, 0, 0} &&
            folder_scan.vr.can_roll_back && folder_scan.original_openvr_backup && folder_scan.previous_opencomposite_backup &&
            !folder_scan.vr.game && read(composite_dll) == composite,
            "The install folder supplies DLSS and OpenComposite facts before an executable is known");
        require(!inspect_store_folder(inspect_root / "missing", go, folder_builds).scan_complete &&
            !inspect_store_folder(inspect_root, halted, folder_builds).scan_complete,
            "A missing folder or interrupted scan cannot authorize a folder change");
        SetupCheck store_setup{L"store:steam://rungameid/1", {}, {}, true, false, false};
        store_setup.vr = folder_scan.vr;
        const std::vector<Layer> good_layers{{bin / "xr_apilayer_cheeky_foveated_dlss.json", L"CHEEKY", true, true}};
        const auto store_problems = find_problems(store_setup, good_layers);
        require(store_problems.size() == 1 && store_problems[0].title == L"Cheeky's OpenComposite 0.1.0 is installed" &&
            store_problems[0].fix == Fix::roll_back && store_problems[0].harmless,
            "A folder-detected installation gets the same OpenComposite card and rollback action");
        require(change_store_openvr_files(folder_scan, {}, folder_builds, StoreOpenVrChange::restore_previous) == ERROR_SUCCESS &&
            read(composite_dll) == own_build && read(backup_of(composite_dll)) == valve && read(plain_dll) == valve,
            "Folder rollback restores the chosen previous build and keeps other OpenVR files");
        const auto switched_back = inspect_store_folder(inspect_root, go, folder_builds);
        require(change_store_openvr_files(switched_back, {}, folder_builds, StoreOpenVrChange::restore_original) == ERROR_SUCCESS &&
            read(composite_dll) == valve && read(plain_dll) == valve,
            "Folder rollback can restore the original OpenVR DLL without an executable");

        // Restoring the original DLL in an unresolved store title should offer installation again.
        const auto original_only = inspect_store_folder(inspect_root, go, folder_builds);
        store_setup.vr = original_only.vr;
        const auto original_problems = find_problems(store_setup, good_layers);
        require(original_only.vr.offers_opencomposite(true) && !original_only.vr.offers_opencomposite(false) &&
            !original_only.vr.needs_opencomposite() && !folder_scan.vr.offers_opencomposite(true),
            "The Overview can offer setup from the folder without treating it as proof of the launch runtime");
        require(original_problems.size() == 1 && original_problems[0].fix == Fix::opencomposite &&
            original_problems[0].also == Fix::install_native_vr && !original_only.vr.game,
            "Original OpenVR files offer the regular setup options without guessing which runtime the game chooses");
        require(!original_only.vr.openxr && original_only.vr.prompt_for_opencomposite(true, false) &&
            !original_only.vr.prompt_for_opencomposite(true, true),
            "A user's OpenXR choice dismisses the banner even without a bundled OpenXR loader");
        store_setup.prefer_openxr = true;
        const auto optional_store_problems = find_problems(store_setup, good_layers);
        require(optional_store_problems.size() == 1 && optional_store_problems[0].fix == Fix::opencomposite &&
            optional_store_problems[0].harmless, "The pending game's Diagnostics still offers OpenComposite after choosing OpenXR");
        const auto install_source = root / "folder-opencomposite.dll";
        write(install_source, composite);
        require(change_store_openvr_files(original_only, install_source, folder_builds, StoreOpenVrChange::install) == ERROR_SUCCESS &&
            read(composite_dll) == composite && read(backup_of(composite_dll)) == valve &&
            read(plain_dll) == composite && read(backup_of(plain_dll)) == valve,
            "OpenComposite installs and keeps original DLL backups without needing an exe");

        const auto source = root / "opencomposite.dll", update = root / "opencomposite2.dll";
        write(source, composite); write(update, newer);
        const auto bak = backup_of(library), other_bak = backup_of(other);
        const auto state = [&](const std::string& hash = {}) { auto now = found; read_openvr(now, Builds{{{0, 1, 0, 0}, hash}}, false); return now; };
        require(state().needs_opencomposite() && !state().installed, "It needs OpenComposite");
        SetupCheck setup{L"shooter.exe", {}, {}, true, false, false};
        const std::vector<Layer> fine{{bin / "xr_apilayer_cheeky_foveated_dlss.json", L"CHEEKY", true, true}};
        setup.vr = state();
        auto problems = find_problems(setup, fine);
        require(problems.size() == 1 && problems[0].fix == Fix::opencomposite && problems[0].also == Fix::install_native_vr && !problems[0].harmless,
            "A native SteamVR game recommends OpenComposite and offers the proxy as an alternative");
        require(problems[0].title == L"This game uses SteamVR, not OpenXR", "It has no OpenXR");
        setup.vr.openxr = true;
        problems = find_problems(setup, fine);
        require(problems[0].title == L"This game starts in SteamVR" && problems[0].fix == Fix::opencomposite && problems[0].also == Fix::none,
            "A dual-mode game that starts in SteamVR does not offer the native VR proxy");
        require(setup.vr.prompt_for_opencomposite(false, false) && !setup.vr.prompt_for_opencomposite(false, true),
            "The OpenXR preference suppresses the identified game's launch prompt");
        setup.prefer_openxr = setup.vr.works = true;
        problems = find_problems(setup, fine);
        require(problems.size() == 1 && problems[0].fix == Fix::opencomposite && problems[0].harmless,
            "A confirmed OpenXR launch still leaves OpenComposite available for the chosen OpenXR game");
        setup.prefer_openxr = setup.vr.works = false;
        setup.vr.game = setup.vr.openxr = false;
        problems = find_problems(setup, fine);
        require(problems.empty(), "A leftover OpenVR file is not evidence of native SteamVR use");
        setup.vr.seen = true;
        require(setup.vr.needs_opencomposite() && !find_problems(setup, fine)[0].harmless, "Once SteamVR was in it, it is a problem again");
        setup.vr.works = true;
        require(!setup.vr.needs_opencomposite() && find_problems(setup, fine).empty(), "Unless it was then seen on OpenXR");
        setup.vr = state();
        write(root / "vrclient_Cheeky Test Shooter.txt", "log");
        require(steamvr_time(root, shooter) > 0 && !steamvr_time(root, library) && !steamvr_time({}, shooter), "SteamVR's log of a program");
        setup.uevr = root / "profile"; problems = find_problems(setup, fine);
        require(std::none_of(problems.begin(), problems.end(), [](const Problem& problem) { return problem.fix == Fix::opencomposite; }), "Not with UEVR");
        setup.uevr.clear();

        require(install_opencomposite(found.copies, shooter, {}, false) == ERROR_BAD_EXE_FORMAT && read(library) == valve, "Only OpenComposite is ever put in a game");
        {
            const auto used = CreateFileW(other.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            require(install_opencomposite(found.copies, source, {}, false) == ERROR_SHARING_VIOLATION && read(library) == valve && read(other) == valve && !fs::exists(bak) && !fs::exists(other_bak), "All of them change, or none");
            CloseHandle(used);
        }
        const auto hash = sha256(composite), newer_hash = sha256(newer);
        const Builds ours{{{0, 1, 0, 0}, hash}};
        write(other_bak, "something older");
        require(install_opencomposite(found.copies, source, {}, false) == ERROR_SUCCESS && read(library) == composite && read(bak) == valve && read(other) == composite && read(other_bak) == valve &&
            read(other_bak.wstring() + L"2") == "something older", "The game's file is kept as _bak, and an earlier _bak is not lost");
        auto now = state(hash);
        require(now.installed && !now.original && now.can_roll_back && !now.needs_opencomposite() && now.version == FileVersion{0, 1, 0, 0} && state().version == FileVersion{}, "Installed, and by which version");
        setup.vr = now; setup.opencomposite = {0, 1, 0, 0};
        problems = find_problems(setup, fine);
        require(problems.size() == 1 && problems[0].harmless && problems[0].fix == Fix::roll_back && problems[0].also == Fix::none, "Then it is only good to know, with the way back");
        setup.opencomposite = {0, 2, 0, 0};
        problems = find_problems(setup, fine);
        require(problems.size() == 1 && problems[0].fix == Fix::update_opencomposite && problems[0].also == Fix::roll_back, "A newer one is offered");

        write(library, valve); // As Steam's file check does.
        require(state(hash).needs_opencomposite() && install_opencomposite(found.copies, source, ours, false) == ERROR_SUCCESS && read(library) == composite && read(bak) == valve && !fs::exists(bak.wstring() + L"2") &&
            !fs::exists(library.wstring() + L"_old"), "Steam can undo it, and it installs again");
        write(other, own_build);
        require(install_opencomposite(found.copies, update, ours, false) == ERROR_SUCCESS && read(library) == newer && read(bak) == valve && read(other) == own_build, "An update replaces the app's own build, not the user's");
        require(roll_back_opencomposite(found.copies, Builds{{{0, 2, 0, 0}, newer_hash}}, false) == ERROR_SUCCESS && read(library) == valve && !fs::exists(bak) && !fs::exists(library.wstring() + L"_opencomposite") &&
            read(other) == valve && read(other.wstring() + L"_opencomposite") == own_build, "Rolling back restores the game's files and keeps the user's build");
        require(state().needs_opencomposite() && roll_back_opencomposite(found.copies, Builds{{{0, 2, 0, 0}, newer_hash}}, false) == ERROR_SUCCESS && read(library) == valve, "Back to where it was");

        const auto builds = known_builds();
        require(!builds.empty() && builds[0].version == FileVersion{0, 1, 0, 0} && find_build(builds, "149ca2d29c312345e821876592ec286cd0c2b956a4fc79283908f8efedc00d61") && !find_build(builds, hash) && !find_build(builds, ""), "The first release is known without asking");
        const auto released = binary("xrCreateInstance and no name");
        write(library, released); write(other, released); write(bak, "");
        now = found; read_openvr(now, Builds{{{0, 3, 0, 0}, sha256(released)}}, false);
        require(!now.other && now.version == FileVersion{0, 3, 0, 0} && state().other, "A release is known by its SHA-256 alone");
        setup.vr = now; setup.opencomposite = {0, 3, 0, 0};
        problems = find_problems(setup, fine);
        require(problems.size() == 1 && problems[0].harmless && problems[0].fix == Fix::none, "Nothing to roll back to");
        // Another build, where the app offers its own.
        write(library, own_build); write(other, own_build); write(bak, valve);
        fs::remove(other.wstring() + L"_opencomposite"); fs::remove(other_bak);
        setup.vr = state(); setup.opencomposite = {};
        problems = find_problems(setup, fine);
        require(setup.vr.other && problems.size() == 1 && problems[0].harmless && problems[0].fix == Fix::switch_opencomposite && problems[0].also == Fix::roll_back, "Another build works, so switching is only offered");
        require(install_opencomposite(found.copies, source, {}, true) == ERROR_SUCCESS && read(library) == composite && read(other) == composite && read(other_build_of(library)) == own_build && read(bak) == valve && state().other && !state(hash).other, "Switching keeps it, and only the SHA-256 tells which is which");
        now = found; read_openvr(now, ours, true);
        require(now.can_roll_back && roll_back_opencomposite(found.copies, ours, true) == ERROR_SUCCESS && read(library) == own_build && read(other) == own_build && !fs::exists(other_build_of(library)) && read(bak) == valve &&
            !fs::exists(library.wstring() + L"_old"), "Rolling that back restores the other build, also without the game's own file");
        fs::create_directories(second / "qvfr");
        found = {}; add_openvr(found, other, game); add_openvr(found, library, game);
        require(found.managed && found.copies == std::vector<fs::path>{library} && (found.game = found.original = true) && !found.needs_opencomposite(), "Sim-QVFR's games are left to it");

        const std::string pages = "https://github.com/ClarkCheekyKent/OpenComposite/releases/";
        const auto list = "[{\"tag_name\":\"v0.1.0-experimental\",\"html_url\":\"" + pages + "tag/v0.1.0-experimental\",\"draft\":false,\"prerelease\":true,\"assets\":[{\"name\":\"openvr_api-x86.dll\",\"size\":5,\"digest\":\"sha256:" +
            newer_hash + "\",\"browser_download_url\":\"" + pages + "download/v0.1.0-experimental/openvr_api-x86.dll\"},{\"name\":\"openvr_api-x64.dll\",\"size\":2530816,\"digest\":\"sha256:" + hash +
            "\",\"browser_download_url\":\"" + pages + "download/v0.1.0-experimental/openvr_api-x64.dll\"}]}]";
        const auto release = newest_release(list, true, opencomposite_project);
        require(release && release->version == FileVersion{0, 1, 0, 0} && release->sha256 == hash && !release->zip && !newest_release(list, true) && releases_in(list, true, opencomposite_project).size() == 1,
            "Its releases have the file for 64-bit games");
    }
    std::puts("PASS: companion setting tables, status, DLSS 5 file, game launch, problems, support ZIP, UEVR games, updates, OpenComposite");
}

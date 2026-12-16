// The companion app without its window: its setting tables, the status it
// reads, and the DLSS 5 file copy. The live connection is covered by the
// layer-dx11 and layer-dx12 modes.
#include "registry_scratch.hpp"
#include "../companion/launch.hpp"
#include "../companion/snapshot.hpp"
#include "../companion/support.hpp"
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

void run_companion_test(const std::filesystem::path& bin, const std::filesystem::path& root) {
    namespace fs = std::filesystem;
    std::set<std::string> keys;
    for (const auto* rows : {&rows::upscaling(), &rows::frame_gen(), &rows::dlss5(), &rows::headset(), &rows::diagnostics()}) check_rows(*rows, keys);

    for (const auto& [key, value] : settings_values(Settings{}))
        require(keys.contains(key) || key.starts_with("Afw") || key == "D3D11D3D12Transport" || key == "FgPacingClock" || key == "FgCarryMissedTicks" ||
            key == "FgPacingHeadroom" || key.starts_with("EyeCalibrationLearned") || key == "QuadSavedSourceCount" || (key.starts_with("QuadView") && key.ends_with("Role")) ||
            key == "SchemaVersion", "Every setting has a place: " + key);
    for (unsigned method = 0; method <= cheeky_fg_previous; ++method)
        require(parts::fg_method(parts::fg_type(method), parts::fg_interpolation(method)) == method, "Type and interpolation give back the method");
    for (const auto& option : choices::fg_periphery_type)
        require(option.game_dlss == cheeky_fg_needs_game(parts::fg_method(option.value, 2)), "Frame generation types that need game DLSS are marked");
    {
        auto values = settings_values(Settings{});
        const auto find = [](const std::vector<Row>& rows, std::string_view key) -> const Row& {
            for (const auto& row : rows) if (row.key && row.key == key) return row;
            throw std::runtime_error("No row " + std::string(key));
        };
        const auto on = [&](const std::vector<Row>& rows, const char* key) { return is_shown(find(rows, key), values, true); };
        require(on(rows::frame_gen(), "FgReleasePoint") == cheeky::foveated_dlss::debug_controls, "Debug-only settings need a debug build");
        values[fact::sr] = 1;
        require(on(rows::upscaling(), "CenterPreset") && !on(rows::upscaling(), "RrCenterPreset"), "Only the presets in use are offered");
        values[fact::sr] = 0; values[fact::rr] = 1;
        require(!on(rows::upscaling(), "CenterPreset") && on(rows::upscaling(), "RrCenterPreset") && on(rows::upscaling(), "D3D12LowerHook"), "Ray Reconstruction has its own");
        values[fact::dx11] = 1;
        require(!on(rows::upscaling(), "D3D12LowerHook"), "DX12 options are left out in DX11 games");
        values["NrProcessingOrder"] = 2;
        require(on(rows::dlss5(), "NrOpticalPreset") && !on(rows::dlss5(), "NrOpticalShare"), "DLSS 5 has its own optical flow");
        values["FgEnabled"] = 1; values["FgCenterMethod"] = cheeky_fg_optical_flow;
        require(!on(rows::dlss5(), "NrOpticalPreset") && on(rows::dlss5(), "NrOpticalShare"), "Or Frame Gen's");
        values["NrUniversalMotion"] = 2;
        require(!on(rows::dlss5(), "NrOpticalShare") && !on(rows::dlss5(), "NrAutomaticMask"), "Without optical flow there is none to set");
        values["@look"] = 1;
        require(on(rows::dlss5(), "NrAutomaticMask") && !on(rows::dlss5(), "NrPaperWhiteScale"), "An open fold shows its rows");
        require(!on(rows::headset(), "@view1") && on(rows::headset(), "AutoStereoAlignment"), "Views are for games that draw them");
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
            (saved.center_mode == cheeky::foveated_dlss::FoveationCenterMode::fixed) != debug, "Saved values without a control are not used");
        saved.performance_overlay = 2;
        require(cheeky::foveated_dlss::reset_settings_group(saved, "overlay") && !saved.performance_overlay && saved.width == .3F, "The overlay has a reset of its own");
    }
    Settings dlss_settings;
    dlss_settings.fg.center_method = cheeky_fg_dlss;
    dlss_settings.fg.peripheral_method = cheeky_fg_optical_depth;
    auto left = without_game_dlss(settings_values(dlss_settings));
    require(left == settings_values(cheeky::foveated_dlss::without_game_inputs(dlss_settings, true, true)), "A game without DLSS shows what Cheeky falls back to");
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
        R"("settings":{"Enabled":false,"Width":0.625,"Unknown":3},"game_dlss":{"state":"active"}})";
    const auto status = read_status(text);
    require(status.reachable && status.ready && status.message == "say \"hi\", {x} bye" && status.frame_gen == "Presenting" && status.dlss5 == "Active" &&
        status.game_dlss == "active" && status.game_fps == 45.5 && status.headset_fps == 90, "Status is read from its own level");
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
        for (std::size_t length = 0; length < all.size(); length += 7) read_status(std::string_view(all).substr(0, length), true);
        require(!read_status(R"({"protocol":1})", true).details.empty(), "A game that reports little is fine");
        Values v = measured.settings;
        const auto calibrates = [&](bool game_dlss) { for (const auto& row : rows::headset()) if (row.key && std::string_view(row.key).starts_with("calibration_") && is_shown(row, v, game_dlss)) return true; return false; };
        require(calibrates(true) && !calibrates(false), "Eye calibration shows only in games with DLSS");
        v[fact::quad] = 1;
        require(!calibrates(true), "Eye calibration is hidden in quad views");
    }
    for (std::size_t length = 0; length < text.size(); ++length) read_status(std::string_view(text).substr(0, length)); // A cut reply is harmless.

    const auto target = root / "installed";
    const auto installed = target / nr_file, library = bin / "CheekyOpenXRLayer.dll";
    require(install_nr(library, target) == ERROR_PATH_NOT_FOUND, "A missing layer folder is reported");
    fs::create_directories(target);
    write(root / "text.dll", "not a library");
    require(install_nr(root / "text.dll", target) == ERROR_BAD_EXE_FORMAT && install_nr(bin / "cheeky-ctl.exe", target) == ERROR_BAD_EXE_FORMAT &&
        fs::is_empty(target), "Only a 64-bit DLL is installed");
    require(!signed_by_nvidia(library), "A file without NVIDIA's signature is recognized");
    require(install_nr(library, target) == ERROR_SUCCESS && read(installed) == read(library), "The DLL is copied under its fixed name");
    require(install_nr(installed, target) == ERROR_SUCCESS && fs::exists(installed), "Choosing the installed file keeps it");
    write(installed, "previous");
    require(install_nr(library, target) == ERROR_SUCCESS && read(installed) == read(library) && read(target / "nvngx_dlssnr.dll.bak") == "previous",
        "A replaced file is kept as a backup");
    {
        const Handle in_use(CreateFileW(installed.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        require(in_use && install_nr(library, target) != ERROR_SUCCESS && !fs::exists(target / "nvngx_dlssnr.dll.new"), "A file in use is left alone");
    }
    require(read(installed) == read(library), "A failed copy keeps the installed file");

    // As load_nr_runtime_module: the host's folder, the game's, then the layer's.
    const auto layer = root / "nr_layer", nr_game = root / "nr_game";
    fs::create_directories(layer / "Host");
    fs::create_directories(nr_game);
    require(find_nr(layer, nr_game / "a.exe").empty() && find_nr({}, {}).empty(), "No DLSS 5 file");
    for (const auto& directory : {layer, nr_game, layer / "Host"}) {
        write(directory / nr_file, "");
        require(find_nr(layer, nr_game / "a.exe") == directory / nr_file, "The DLSS 5 file the game loads is shown");
    }
    require(find_nr({}, nr_game / "a.exe") == nr_game / nr_file && find_nr(layer, {}) == layer / "Host" / nr_file, "Either folder can be unknown");

    const auto steam_library = root / "steam_library" / "SteamApps", game = steam_library / "common" / "Some Rally" / "Game" / "Binaries";
    fs::create_directories(game);
    write(game / "Rally.exe", "");
    write(steam_library / "appmanifest_1.acf", "\"AppState\"\n{\n\"appid\" \"1\"\n\"name\" \"installdir\"\n\"installdir\" \"Other\"\n}");
    require(!steam_app(game / "Rally.exe") && launch_command(game / "Rally.exe").target == (game / "Rally.exe").wstring() &&
        launch_command(game / "Rally.exe").directory == game.wstring(), "A game Steam did not install starts directly in its folder");
    write(steam_library / "appmanifest_4242.acf", "\"AppState\"\n{\n\"appid\"\t\t\"4242\"\n\"UserConfig\" { \"language\" \"x\" }\n\"installdir\"\t\"some rally\"\n}");
    require(steam_app(game / "Rally.exe") == 4242U && launch_command(game / "Rally.exe").target == L"steam://rungameid/4242", "A Steam game starts through Steam");
    require(!steam_app(steam_library / "common" / "Rally.exe") && !steam_app(L"C:\\Rally.exe") && !steam_app(L"Rally.exe"), "Other folders are not Steam games");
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
        require(problems.size() == 1 && problems[0].harmless && problems[0].fix == Fix::move_files && problems[0].files.size() == 1, "A folder without its loader is harmless");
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
        require(problems.size() == 4 && problems[0].fix == Fix::turn_on && problems[1].fix == Fix::move_files && !problems[1].harmless && problems[1].files.size() == 3 &&
            problems[2].fix == Fix::locate_nr && problems[3].harmless && problems[3].text.find(L"1. Cheeky, 2. other") != std::wstring::npos, "Problems come first, then what is good to know");

        auto files = problems[1].files, gone = files;
        gone.push_back(folder / "gone.dll");
        fs::path backup;
        require(!move_to_backup(gone, backup).empty() && !fs::exists(backup) && fs::exists(files[0]) && fs::exists(files[2]), "All of them move, or none");
        require(move_to_backup(files, backup).empty() && backup.parent_path() == folder && !fs::exists(files[0]) && read(backup / "version.dll") == "xx" + mark &&
            read(backup / "CheekyFoveatedDLSS" / "CheekyFoveatedDLSSHost.dll") == "host" && read(folder / "dxgi.dll") == "another mod", "Cheeky's files move to a backup, others stay");
        require(cheeky_loaders(folder).empty() && cheeky_folder(folder).empty(), "Then nothing is left to find");
        write(folder / "version.dll", "xx" + mark);
        const auto first = backup;
        require(move_to_backup({folder / "version.dll"}, backup).empty() && backup != first && fs::exists(first / "version.dll"), "A second backup keeps the first");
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
        require(xbox_config(folder / "Named", "ShellVisuals", "DefaultDisplayName") == L"A Game 2024" && xbox_config(folder / "Named", "ShellVisuals", "Logo").empty() &&
            xbox_config(folder / "Named", "Executable", "Name").empty() && xbox_config(folder, "ShellVisuals", "StoreLogo").empty(), "What an Xbox game says about itself");

        // Done by the app itself: the game takes the launcher's settings and its place in the list.
        const auto before = environment(L"LOCALAPPDATA");
        SetEnvironmentVariableW(L"LOCALAPPDATA", (root / "launcher_data").c_str());
        const struct Restore {
            const std::wstring& before;
            ~Restore() {
                SetEnvironmentVariableW(L"LOCALAPPDATA", before.c_str());
                for (const auto* name : {L"cheekytestlauncher.exe", L"cheekytest-win64-shipping.exe"}) {
                    for (const auto* key : {games_key, paths_key, launchers_key}) RegDeleteKeyValueW(HKEY_CURRENT_USER, key, name);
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
        fs::remove(starter);
        require(launcher_of(real).empty() && launch_command(real).target == real.wstring(), "Without its launcher, the program starts directly");
        require(launch_command(folder / "Content" / "Real.exe").target == (folder / "Content" / "gamelaunchhelper.exe").wstring(), "An Xbox game always starts through its helper");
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
    { // A game that UEVR starts Cheeky in: UEVR's folder has its settings and its switch.
        const std::wstring name = L"cheeky-uevr-test.exe";
        const struct Forget { const std::wstring& name; ~Forget() { RegDeleteKeyValueW(HKEY_CURRENT_USER, uevr_key, name.c_str()); RegDeleteKeyValueW(HKEY_CURRENT_USER, paths_key, name.c_str()); } } forget{name};
        const auto vr = root / "UnrealVRMod", game_profile = vr / "cheeky-uevr-test";
        fs::create_directories(game_profile);
        require(uevr_profile(name).empty() && settings_directory(name) == config_directory(name) && !uevr_enabled({}) && uevr_runtime_directory({}).empty(), "Other games keep their own folder");
        remember_uevr(root / name, game_profile);
        require(uevr_profile(name) == game_profile && settings_file(name) == game_profile / "CheekyFoveatedDLSS.ini", "Settings are read from UEVR's folder");
        const auto listed = [&] {
            for (const auto& entry : list_games({})) if (entry.executable == name) return entry;
            return Game{};
        };
        require(listed().uevr == game_profile && !listed().enabled, "The game is listed, and off until it is turned on");
        require(set_uevr_enabled(game_profile, true) && read(game_profile / "data" / "cheeky.txt") == "disableMod=0\n" && uevr_enabled(game_profile) && listed().enabled, "The switch is the one in UEVR's menu");
        write(game_profile / "data" / "cheeky.txt", " disableMod = 0 \r\n"); require(uevr_enabled(game_profile), "As the script reads it");
        write(game_profile / "data" / "cheeky.txt", "disableMod=2"); require(!uevr_enabled(game_profile), "A damaged file is off");
        std::string message;
        Settings settings;
        require(change_settings(name, "Width=0.3\nFgReleasePoint=5\n", message) && load_settings(name, settings, message) && settings.width == .3F && settings.fg.release_point == 5,
            "Edits reach that file, and what only UEVR's menu shows is kept");
        const auto problem = [&](const wchar_t* title, bool harmless) {
            const auto problems = find_problems({name, {}, {}, true, false, false, game_profile}, {});
            return std::any_of(problems.begin(), problems.end(), [&](const Problem& found) { return found.title == title && found.harmless == harmless; });
        };
        require(problem(L"Cheeky's UEVR plugin is missing", false) && problem(L"Cheeky's OpenXR layer is not installed", true), "UEVR needs the plugin, not the layer");
        const auto plugin = vr / "UEVR" / "plugins" / "CheekyFoveatedDLSS";
        fs::create_directories(plugin); write(plugin / "CheekyFoveatedDLSSRuntime.dll", "");
        require(uevr_runtime_directory(game_profile) == plugin && !problem(L"Cheeky's UEVR plugin is missing", false), "The plugin can be installed for every game");
        write(plugin / nr_file, "");
        require(find_nr(layer, nr_game / "a.exe", plugin) == plugin / nr_file, "The plugin looks for the DLSS 5 file beside itself first");
        const auto zip = create_support_zip({name, {}, {}, true, false, false, game_profile}, {}, root / "temp");
        require(zip.file.parent_path() == game_profile / "support" && zip.file.filename().wstring().starts_with(L"Cheeky-UEVR-") && zip.summary.find("(UEVR)") != std::string::npos, "Its support ZIP names UEVR");
        require(read_status(R"({"protocol":1,"attached":false})").detached && !read_status(R"({"protocol":1,"attached":false})").reachable && read_status(R"({"protocol":1,"attached":true})").reachable,
            "Turned off in UEVR's menu");
        remember_uevr(root / name, {});
        require(uevr_profile(name).empty() && listed().executable.empty(), "Started another way, it is an ordinary game again");
    }
    std::puts("PASS: companion setting tables, status, DLSS 5 file copy, game launch, problems, support ZIP, UEVR games");
}

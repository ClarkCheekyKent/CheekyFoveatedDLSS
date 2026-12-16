// The companion app without its window: its setting tables, the status it
// reads, and the DLSS 5 file copy. The live connection is covered by the
// layer-dx11 and layer-dx12 modes.
#include "../companion/launch.hpp"
#include "../companion/snapshot.hpp"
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
    const auto accepts = [&](const Row& row, double value) {
        Settings settings;
        char text[32]{};
        sprintf_s(text, "%.5g", value);
        require(cheeky::foveated_dlss::set_named_setting(settings, row.key, text), std::string(row.key) + " accepts " + text);
        const auto stored = value_of(settings_values(within_limits(settings)), row.key);
        require(std::abs(stored - value) < .0001, std::string(row.key) + " keeps " + text + ", not " + std::to_string(stored));
    };
    for (const auto& row : rows) {
        require(row.label && *row.label, "Rows have a label");
        if (row.kind == RowKind::heading || row.kind == RowKind::note) continue;
        require(defaults.contains(row.key), std::string("The game knows ") + row.key);
        require(keys.insert(row.key).second, std::string("Shown once: ") + row.key);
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
    for (const auto* rows : {&rows::upscaling(), &rows::frame_gen(), &rows::dlss5(), &rows::headset()}) check_rows(*rows, keys);

    const std::string text = R"({"protocol":1,"message":"say \"hi\", {x}\nbye","ready":true,"nr":"Active","list":[{"ready":false},2],)"
        R"("fg":{"state":"Presenting","ready":false,"cadence":{"valid":true,"game_fps":45.5,"unique_fps":90}},)"
        R"("settings":{"Enabled":false,"Width":0.625,"Unknown":3},"game_dlss":{"state":"active"}})";
    const auto status = read_status(text);
    require(status.reachable && status.ready && status.message == "say \"hi\", {x} bye" && status.frame_gen == "Presenting" && status.dlss5 == "Active" &&
        status.game_dlss == "active" && status.game_fps == 45.5 && status.headset_fps == 90, "Status is read from its own level");
    require(!is_on(status.settings, "Enabled") && value_of(status.settings, "Width") == .625 && !status.settings.contains("Unknown") &&
        status.settings.contains("Height"), "Settings are read");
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
    const auto paced = read_status(R"({"protocol":1,"ready":true,"frame":{"present_ms":20},"settings":{}})");
    require(paced.game_fps == 50 && paced.headset_fps == 0, "The game's own frame rate without frame generation");
    std::puts("PASS: companion setting tables, status, DLSS 5 file copy, game launch");
}

// Command-line access to games started by the OpenXR layer. Also the test
// harness for the companion app, which uses the same code.
#include "../../companion/launch.hpp"
#include <cstdio>
#include <objbase.h>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

using namespace cheeky::companion;
namespace {
std::string utf8(const std::wstring& text) {
    const auto size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}
int usage() {
    std::fputs("cheeky-ctl list                          running and enabled games\n"
        "cheeky-ctl enable|disable <Game.exe>     start Cheeky in this OpenXR game (next launch)\n"
        "cheeky-ctl layer on|off                  the whole OpenXR layer, for all games (next launch)\n"
        "cheeky-ctl launch <Game.exe|path>        start a game, through Steam if it installed it\n"
        "cheeky-ctl get <Game.exe>                show its settings\n"
        "cheeky-ctl set <Game.exe> Name=value...  live while it runs, otherwise for the next launch\n"
        "cheeky-ctl snapshot <Game.exe|pid>       status JSON of a running game\n"
        "cheeky-ctl command <Game.exe|pid> <action>\n", stderr);
    return 2;
}
int finish(bool ok, const std::string& message) {
    if (!message.empty()) std::fprintf(ok ? stdout : stderr, "%s\n", message.c_str());
    return ok ? 0 : 1;
}
DWORD find_running(const std::wstring& target) {
    const bool by_pid = !target.empty() && target.find_first_not_of(L"0123456789") == target.npos;
    for (const auto& game : running_games())
        if (by_pid ? std::to_wstring(game.pid) == target : same_game(game.executable, target)) return game.pid;
    return 0;
}
}
int wmain(int argc, wchar_t** argv) {
    try {
        SetConsoleOutputCP(CP_UTF8);
        const std::wstring verb = argc > 1 ? argv[1] : L"", target = argc > 2 ? argv[2] : L"";
        if (verb == L"list" && argc == 2) {
            if (layer_off() || windows_layer() != LayerState::on) std::puts("layer    off for all games");
            const auto running = running_games();
            for (const auto& game : running)
                std::printf("running  %-32s pid=%lu settings=%s\n", utf8(game.executable.filename().wstring()).c_str(), game.pid, utf8(game.config.wstring()).c_str());
            for (const auto& game : enabled_games())
                std::printf("enabled  %s\n", utf8(game).c_str());
            return 0;
        }
        if (target.empty()) return usage();
        if ((verb == L"enable" || verb == L"disable") && argc == 3) {
            const bool ok = set_opted_in(target, verb == L"enable");
            return finish(ok, ok ? "Takes effect when the game next starts" : "Could not change it; give the executable name, such as Game.exe");
        }
        if (verb == L"layer" && argc == 3 && (target == L"on" || target == L"off")) {
            const bool on = target == L"on", changed = set_layer_off(!on);
            const auto windows = set_windows_layer(on);
            if (windows == ERROR_FILE_NOT_FOUND) return finish(false, "The OpenXR layer is not installed");
            if (!changed || (on && windows)) return finish(false, "Could not turn it on in Windows; run this as administrator");
            return finish(true, windows ? "Off when a game next starts. Run this as administrator to show it as off in other tools too" : "Takes effect when a game next starts");
        }
        std::string message;
        if (verb == L"launch" && argc == 3) {
            const std::filesystem::path path(target);
            if (path.has_parent_path()) remember_path(std::filesystem::absolute(path));
            const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE); // For steam: links.
            const auto problem = launch(path.filename().wstring());
            if (SUCCEEDED(com)) CoUninitialize();
            return finish(problem.empty(), problem.empty() ? "Starting" : utf8(problem));
        }
        if ((verb == L"get" || verb == L"set") && !valid_executable_name(target)) return usage(); // Settings belong to a name, not a pid.
        if (verb == L"get" && argc == 3) {
            Settings settings;
            // A running game saves every change, so its file is current.
            if (!load_settings(target, settings, message)) return finish(false, message);
            std::fputs(cheeky::foveated_dlss::serialize_settings(settings).c_str(), stdout);
            return 0;
        }
        if (verb == L"set" && argc > 3) {
            std::string changes;
            for (int i = 3; i < argc; ++i) changes += utf8(argv[i]) + '\n';
            const bool ok = change_settings(target, changes, message);
            return finish(ok, message);
        }
        if ((verb == L"snapshot" && argc == 3) || (verb == L"command" && argc == 4)) {
            const auto pid = find_running(target);
            if (!pid) return finish(false, "That game is not running with Cheeky from the OpenXR layer");
            const bool ok = send_request(pid, verb == L"snapshot" ? "snapshot" : "1\n1\n" + utf8(argv[3]) + '\n', message);
            return finish(ok, message);
        }
        return usage();
    } catch (const std::exception& error) { return finish(false, error.what()); }
}

#pragma once
// Starting a game, and the checks to make first. Steam games go through Steam,
// so its overlay, DRM and launch options behave as usual.
#include "games.hpp"
#include <shellapi.h>
#include <fstream>
#include <iterator>
#include <optional>

namespace cheeky::companion {
// The value after "key" in a Steam .acf file, which is a list of quoted strings.
inline std::string acf_value(std::string_view text, std::string_view key) {
    std::vector<std::string> strings;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '{' || text[i] == '}') { strings.clear(); continue; } // Keys and values never span a brace.
        if (text[i] != '"') continue;
        std::string value;
        for (++i; i < text.size() && text[i] != '"'; ++i) {
            if (text[i] == '\\' && i + 1 < text.size()) ++i;
            value += text[i];
        }
        strings.push_back(std::move(value));
        if (strings.size() == 2) {
            if (_stricmp(strings[0].c_str(), std::string(key).c_str()) == 0) return strings[1];
            strings.clear();
        }
    }
    return {};
}
// The Steam app that installed this file, from <library>\steamapps\common\<folder>\...
inline std::optional<std::uint32_t> steam_app(const std::filesystem::path& executable) {
    std::filesystem::path folder = executable.parent_path();
    while (folder.has_relative_path() && lower(folder.parent_path().filename().wstring()) != L"common") folder = folder.parent_path();
    const auto library = folder.parent_path().parent_path();
    if (lower(library.filename().wstring()) != L"steamapps") return {};
    std::error_code error;
    for (std::filesystem::directory_iterator entry(library, error), end; !error && entry != end; entry.increment(error)) {
        const auto name = lower(entry->path().filename().wstring());
        if (!name.starts_with(L"appmanifest_") || !name.ends_with(L".acf")) continue;
        std::ifstream file(entry->path(), std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(file), {}};
        const auto directory = acf_value(text, "installdir");
        if (lower(std::filesystem::path(std::u8string(directory.begin(), directory.end())).wstring()) != lower(folder.filename().wstring())) continue;
        const auto id = std::strtoul(acf_value(text, "appid").c_str(), nullptr, 10);
        if (id) return static_cast<std::uint32_t>(id);
    }
    return {};
}
// Another way of loading Cheeky beside the game. The layer then stays off, so
// the app could not control it. Empty when there is none.
inline std::filesystem::path other_cheeky(const std::filesystem::path& executable) {
    const auto folder = executable.parent_path();
    std::error_code error;
    for (const auto* name : {L"CheekyFoveatedDLSS\\CheekyFoveatedDLSSHost.dll", L"CheekyFoveatedDLSS.asi", L"CheekyFoveatedDLSS.addon64"})
        if (std::filesystem::is_regular_file(folder / name, error)) return folder / name;
    return {};
}

struct LaunchCommand { std::wstring target, directory, problem; };
inline LaunchCommand launch_command(const std::filesystem::path& executable) {
    std::error_code error;
    if (executable.empty()) return {{}, {}, L"Choose this game's program file first"};
    if (!std::filesystem::is_regular_file(executable, error)) return {{}, {}, L"The game was moved or uninstalled: " + executable.wstring()};
    if (const auto app = steam_app(executable)) return {L"steam://rungameid/" + std::to_wstring(*app), {}, {}};
    if (lower(executable.wstring()).find(L"\\windowsapps\\") != std::wstring::npos) return {{}, {}, L"Start this Microsoft Store game from the Start menu"};
    return {executable.wstring(), executable.parent_path().wstring(), {}};
}
// Returns what went wrong, or nothing once Windows has accepted the request.
inline std::wstring launch(const std::wstring& name) {
    for (const auto& running : running_games())
        if (lower(running.executable.filename().wstring()) == lower(name)) return L"The game is already running";
    const auto command = launch_command(known_path(name));
    if (!command.problem.empty()) return command.problem;
    SHELLEXECUTEINFOW run{sizeof(run)};
    run.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI; run.lpVerb = L"open"; run.lpFile = command.target.c_str();
    run.lpDirectory = command.directory.empty() ? nullptr : command.directory.c_str(); run.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&run) ? std::wstring{} : L"Windows could not start the game (error " + std::to_wstring(GetLastError()) + L")";
}
}

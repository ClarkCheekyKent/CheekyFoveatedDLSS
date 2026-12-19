#pragma once
// Starting a game, and the checks to make first. Steam games go through Steam,
// so its overlay, DRM and launch options behave as usual.
#include "inspect.hpp"
#include <appmodel.h>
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
    const auto folder = steam_folder(executable);
    if (folder.empty()) return {};
    const auto library = folder.parent_path().parent_path();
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
// ---- Launchers ----
inline constexpr wchar_t xbox_helper[] = L"gamelaunchhelper.exe";
// Unreal's Windows bootstrap embeds its relative executable path as RCDATA 201.
// Map only the resources, so the launcher and its imports are never run.
inline std::filesystem::path unreal_bootstrap_program(const std::filesystem::path& executable) {
    const auto module = LoadLibraryExW(executable.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!module) return {};
    struct Unload { HMODULE module; ~Unload() { FreeLibrary(module); } } unload{module};
    const auto resource = FindResourceW(module, MAKEINTRESOURCEW(201), RT_RCDATA);
    if (!resource) return {};
    const auto data = static_cast<const wchar_t*>(LockResource(LoadResource(module, resource)));
    const auto bytes = SizeofResource(module, resource);
    if (!data || bytes < sizeof(wchar_t) || bytes > 32768 || bytes % sizeof(wchar_t)) return {};
    const auto capacity = bytes / sizeof(wchar_t);
    const auto length = wcsnlen(data, capacity);
    if (!length || length == capacity) return {};
    const std::filesystem::path relative(std::wstring(data, length));
    if (relative.has_root_path() || !valid_executable_name(relative.filename().wstring())) return {};
    const auto program = (executable.parent_path() / relative).lexically_normal();
    const auto name = lower(program.wstring());
    if (name.find(L"\\binaries\\win64\\") == name.npos && name.find(L"\\binaries\\wingdk\\") == name.npos) return {};
    std::error_code error;
    return in_install_folder(program, executable.parent_path()) && name != lower(executable.wstring()) &&
        std::filesystem::is_regular_file(program, error) ? program : std::filesystem::path{};
}
// The program that becomes the game, when the listed one only starts it: the
// small program Unreal Engine puts in the game's folder, or the Xbox app's helper.
inline std::filesystem::path real_program(const std::filesystem::path& executable) {
    std::error_code error;
    const auto folder = executable.parent_path();
    const auto name = lower(executable.filename().wstring());
    if (name == xbox_helper) {
        const auto program = folder / xbox_config(folder, L"Executable", L"Name");
        return lower(program.filename().wstring()) != name && std::filesystem::is_regular_file(program, error) ? program : std::filesystem::path{};
    }
    if (name.ends_with(L"-shipping.exe")) return {};
    if (const auto program = unreal_bootstrap_program(executable); !program.empty()) return program;
    std::filesystem::path found;
    for (std::filesystem::directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error))
        for (const auto* platform : {L"Win64", L"WinGDK"}) {
            std::error_code ignored;
            for (std::filesystem::directory_iterator file(entry->path() / L"Binaries" / platform, ignored), last; !ignored && file != last; file.increment(ignored)) {
                if (!lower(file->path().filename().wstring()).ends_with(L"-shipping.exe")) continue;
                if (!found.empty() && found != file->path()) return {}; // More than one: do not guess.
                found = file->path();
            }
        }
    return found;
}
// The launcher of each program that took its launcher's place in the game list.
inline constexpr wchar_t launchers_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\Launchers";
// What starts this program: the launcher it replaced, or the Xbox app's helper beside it. Empty when it starts by itself.
inline std::filesystem::path launcher_of(const std::filesystem::path& program) {
    for (const auto& launcher : {std::filesystem::path(registry_text(HKEY_CURRENT_USER, launchers_key, lower(program.filename().wstring()).c_str())), program.parent_path() / xbox_helper}) {
        std::error_code error;
        if (!launcher.empty() && std::filesystem::is_regular_file(launcher, error) && lower(real_program(launcher).wstring()) == lower(program.wstring())) return launcher;
    }
    return {};
}
inline bool has_settings(const std::filesystem::path& program) {
    std::error_code error;
    return std::filesystem::exists(settings_file(program.filename().wstring()), error);
}
// Gives the launcher's settings and its place in the game list to the program it
// starts. Settings that program already has stay, and the launcher's are then
// kept as a .bak file. Returns what went wrong.
inline std::string replace_launcher(const std::filesystem::path& launcher, const std::filesystem::path& program) {
    const auto from = launcher.filename().wstring(), to = program.filename().wstring();
    std::error_code error;
    if (has_settings(launcher)) {
        const auto source = settings_file(from);
        const auto target = has_settings(program) ? std::filesystem::path(source.wstring() + L".bak") : settings_file(to);
        std::filesystem::create_directories(target.parent_path(), error);
        if (!MoveFileExW(source.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) return "Could not move the settings (error " + std::to_string(GetLastError()) + ")";
    }
    if (opted_in(from) && !set_opted_in(to, true)) return "Could not turn Cheeky on for this program";
    remember_path(program);
    remember_folder(launchers_key, program, launcher);
    if (dlss_flag(from, L"ShowAll")) set_dlss_flag(to, L"ShowAll", true);
    if (!set_opted_in(from, false)) return "Could not turn Cheeky off for the launcher";
    RegDeleteKeyValueW(HKEY_CURRENT_USER, paths_key, lower(from).c_str());
    RegDeleteTreeW(HKEY_CURRENT_USER, dlss_subkey(from).c_str());
    DeleteFileW((config_directory(launcher) / L"icon.png").c_str()); // game_icon's copy.
    RemoveDirectoryW(config_directory(launcher).c_str()); // Only when nothing else is in it.
    return {};
}
// The program that should have this game's place, or nothing when it is right as it is.
inline std::filesystem::path replacement(const Game& game) {
    std::error_code error;
    if (game.path.empty() || game.pid || !game.store_target.empty() || game.native_vr || !game.uevr.empty() || !std::filesystem::is_regular_file(game.path, error)) return {};
    if (std::filesystem::exists(config_directory(game.path) / L"CheekyFoveatedDLSS-OpenXR.log", error)) return {}; // Cheeky ran in it, so it is the game.
    return real_program(game.path);
}

inline std::wstring xbox_package_family(const std::filesystem::path& folder) {
    auto name = xbox_config(folder, L"Identity", L"Name");
    auto publisher = xbox_config(folder, L"Identity", L"Publisher");
    if (name.empty() || publisher.empty()) return {};
    PACKAGE_ID package{};
    package.name = name.data();
    package.publisher = publisher.data();
    wchar_t family[PACKAGE_FAMILY_NAME_MAX_LENGTH + 1]{};
    UINT32 size = ARRAYSIZE(family);
    return PackageFamilyNameFromId(&package, &size, family) == ERROR_SUCCESS ? family : std::wstring{};
}

// The Start menu entry supplies the package context when Windows runs the Xbox launcher.
inline std::wstring xbox_app_id(const std::filesystem::path& executable) {
    for (auto folder = executable.parent_path(); folder.has_relative_path(); folder = folder.parent_path()) {
        const auto relative = executable.lexically_relative(folder).lexically_normal();
        const auto id = xbox_config(folder, L"Executable", L"Id", lower(relative.wstring()) == xbox_helper ? std::filesystem::path{} : relative);
        if (id.empty()) continue;
        const auto family = xbox_package_family(folder);
        wchar_t app[APPLICATION_USER_MODEL_ID_MAX_LENGTH + 1]{};
        UINT32 size = ARRAYSIZE(app);
        if (!family.empty() && FormatApplicationUserModelId(family.c_str(), id.c_str(), &size, app) == ERROR_SUCCESS) return app;
        return {};
    }
    return {};
}

struct LaunchCommand { std::wstring target, directory, problem; };
inline LaunchCommand launch_command(const std::filesystem::path& executable) {
    std::error_code error;
    if (executable.empty()) return {{}, {}, L"Choose this game's program file first"};
    if (!std::filesystem::is_regular_file(executable, error)) return {{}, {}, L"The game was moved or uninstalled: " + executable.wstring()};
    if (const auto app = steam_app(executable)) return {L"steam://rungameid/" + std::to_wstring(*app), {}, {}};
    if (const auto app = xbox_app_id(executable); !app.empty()) {
        const auto family = app.substr(0, app.find(L'!'));
        UINT32 packages{}, length{};
        if (GetPackagesByPackageFamily(family.c_str(), &packages, nullptr, &length, nullptr) == ERROR_INSUFFICIENT_BUFFER && packages)
            return {L"shell:AppsFolder\\" + app, {}, {}};
    }
    if (lower(executable.wstring()).find(L"\\windowsapps\\") != std::wstring::npos) return {{}, {}, L"Start this Microsoft Store game from the Start menu"};
    const auto launcher = launcher_of(executable);
    const auto& start = launcher.empty() ? executable : launcher;
    return {start.wstring(), start.parent_path().wstring(), {}};
}
inline LaunchCommand launch_command_for_game(const std::wstring& name) {
    const auto stored = store_game_for(name);
    return stored ? LaunchCommand{stored->target, {}, {}} : launch_command(known_path(name));
}
// Returns what went wrong, or nothing once Windows has accepted the request.
inline std::wstring launch(const std::wstring& name) {
    for (const auto& running : running_games())
        if (lower(running.executable.filename().wstring()) == lower(name)) return L"The game is already running";
    const auto command = launch_command_for_game(name);
    if (!command.problem.empty()) return command.problem;
    SHELLEXECUTEINFOW run{sizeof(run)};
    run.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI; run.lpVerb = L"open"; run.lpFile = command.target.c_str();
    run.lpDirectory = command.directory.empty() ? nullptr : command.directory.c_str(); run.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&run) ? std::wstring{} : L"Windows could not start the game (error " + std::to_wstring(GetLastError()) + L")";
}
}

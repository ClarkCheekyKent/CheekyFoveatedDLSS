#pragma once
// Cheeky's part in UEVR: whether it is there, the games UEVR was used with, and
// what is left of the older plugin. Everything here works on the folder it is
// given, %APPDATA%\UnrealVRMod outside the tests.
#include "games.hpp"

namespace cheeky::companion {
// none: UEVR was never used here, or this copy of the app came without the files for it.
enum class UevrState { none, missing, outdated, current };
struct UevrFile { std::filesystem::path source, target; };

inline std::filesystem::path uevr_root() { return uevr_folder(L"any.exe").parent_path(); }
// What the installer put beside this app.
inline std::filesystem::path uevr_package() { return module_file().parent_path() / L"UEVR"; }
// UEVR loads these in every game.
inline std::array<UevrFile, 2> uevr_files(const std::filesystem::path& package, const std::filesystem::path& root) {
    return {{{package / L"CheekyUEVRBridge.dll", root / L"UEVR" / L"plugins" / L"CheekyUEVRBridge.dll"},
        {package / L"cheeky_foveated_dlss.lua", root / L"UEVR" / L"scripts" / L"cheeky_foveated_dlss.lua"}}};
}
inline std::string start_of(const std::filesystem::path& path, std::size_t limit) {
    std::ifstream file(path, std::ios::binary);
    std::string text(limit, '\0');
    file.read(text.data(), static_cast<std::streamsize>(limit));
    text.resize(static_cast<std::size_t>(file.gcount()));
    return text;
}
inline UevrState uevr_state(const std::filesystem::path& package, const std::filesystem::path& root) {
    std::error_code error;
    if (root.empty() || !std::filesystem::is_directory(root, error)) return UevrState::none;
    const auto files = uevr_files(package, root);
    for (const auto& file : files) if (!std::filesystem::is_regular_file(file.source, error)) return UevrState::none;
    if (!std::filesystem::is_regular_file(files[0].target, error)) return UevrState::missing;
    constexpr std::size_t most = 32U << 20;
    for (const auto& file : files) if (start_of(file.source, most) != start_of(file.target, most)) return UevrState::outdated;
    return UevrState::current;
}

struct UevrGame {
    std::filesystem::path program, profile; // The game, and UEVR's folder for it.
    bool enabled{};                         // In the older plugin's menu.
    bool operator==(const UevrGame&) const = default;
};
// UEVR's log names the program it was in. A folder the user copied or renamed
// has another name than that program, and is theirs.
inline std::filesystem::path logged_program(const std::filesystem::path& profile) {
    const auto log = start_of(profile / L"log.txt", 64U << 10);
    constexpr std::string_view mark = "[PluginLoader] Module path ";
    const auto at = log.find(mark);
    if (at == log.npos) return {};
    const auto from = at + mark.size();
    auto name = log.substr(from, log.find_first_of("\r\n", from) - from);
    while (!name.empty() && name.back() == ' ') name.pop_back();
    const std::filesystem::path program(std::u8string(name.begin(), name.end()));
    return lower(program.stem().wstring()) == lower(profile.filename().wstring()) ? program : std::filesystem::path{};
}
inline std::vector<UevrGame> scan_uevr(const std::filesystem::path& root) {
    std::vector<UevrGame> games;
    std::error_code error;
    for (std::filesystem::directory_iterator entry(root, error), end; !error && entry != end; entry.increment(error)) {
        std::error_code ignored;
        const auto& profile = entry->path();
        if (!entry->is_directory(ignored) || lower(profile.filename().wstring()) == L"uevr") continue;
        const auto program = logged_program(profile);
        if (program.empty() || !is_unreal_game(program) || !std::filesystem::is_regular_file(program, ignored)) continue;
        auto menu = start_of(profile / L"data" / L"cheeky.txt", 256);
        std::erase_if(menu, [](unsigned char c) { return isspace(c); });
        games.push_back({program, profile, menu == "disableMod=0"});
    }
    std::sort(games.begin(), games.end(), [](const UevrGame& a, const UevrGame& b) { return lower(a.profile.wstring()) < lower(b.profile.wstring()); });
    return games;
}
// A unique UEVR log can establish which program actually ran from the store install.
inline const UevrGame* find_store_uevr(const StoreGame& game, const std::vector<UevrGame>& profiles) {
    const UevrGame* found{};
    for (const auto& profile : profiles) {
        const bool matches = game.program.empty() ? same_store_install(game, profile.program)
            : lower(game.program.wstring()) == lower(profile.program.wstring());
        if (!matches) continue;
        if (found) return nullptr;
        found = &profile;
    }
    return found;
}
// The older plugin, in UEVR's folder for all games and in those of single games.
// The script in the shared folder is the new one's, so it is never listed.
inline std::vector<std::filesystem::path> old_uevr_plugins(const std::filesystem::path& root) {
    std::vector<std::filesystem::path> found;
    std::error_code error;
    for (std::filesystem::directory_iterator entry(root, error), end; !error && entry != end; entry.increment(error)) {
        std::error_code ignored;
        const auto& folder = entry->path();
        const bool shared = lower(folder.filename().wstring()) == L"uevr";
        if (!entry->is_directory(ignored) || (!shared && logged_program(folder).empty())) continue;
        for (const auto* name : {L"plugins\\CheekyFoveatedDLSS.dll", L"plugins\\CheekyFoveatedDLSS", L"scripts\\cheeky_foveated_dlss.lua"})
            if (!(shared && std::wstring_view(name).starts_with(L"scripts")) && std::filesystem::exists(folder / name, ignored)) found.push_back(folder / name);
    }
    std::sort(found.begin(), found.end());
    return found;
}

// Windows does not replace a DLL that a running game has loaded.
inline DWORD install_uevr(const std::filesystem::path& package, const std::filesystem::path& root) {
    for (const auto& file : uevr_files(package, root)) {
        std::error_code error;
        std::filesystem::create_directories(file.target.parent_path(), error);
        auto partial = file.target;
        partial += L".new";
        if (!CopyFileW(file.source.c_str(), partial.c_str(), FALSE)) return GetLastError();
        if (MoveFileExW(partial.c_str(), file.target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) continue;
        const auto problem = GetLastError();
        DeleteFileW(partial.c_str());
        return problem;
    }
    return ERROR_SUCCESS;
}
// Puts a game on the list. It is on only if it was on with the older plugin.
inline void add_uevr_game(const UevrGame& game) {
    const auto name = game.program.filename().wstring();
    remember_uevr(game.program, game.profile);
    remember_path(game.program);
    set_removed(name, false);
    if (game.enabled) set_opted_in(name, true);
}
}

#pragma once

#include "store_settings.hpp"
#include <appmodel.h>
#include <optional>

namespace cheeky::companion {
inline constexpr wchar_t store_switches_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\StoreGameOff";
inline constexpr wchar_t store_games_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\StoreGames";

struct StoreGame {
    std::wstring target, title;
    std::filesystem::path folder;
    std::wstring family; // Xbox package, which survives package updates and folder aliases.
    std::filesystem::path program; // Empty until the game first creates an OpenXR instance.
};

inline bool store_target(std::wstring_view target) {
    return target.starts_with(L"steam://rungameid/") || target.starts_with(L"com.epicgames.launcher://apps/") ||
        target.starts_with(L"shell:AppsFolder\\");
}
inline std::wstring store_selection(std::wstring_view target) { return L"store:" + lower(std::wstring(target)); }
inline bool pending_selection(std::wstring_view name) { return name.starts_with(L"store:"); }

inline std::optional<StoreGame> read_store_game(const std::wstring& target) {
    if (!store_target(target)) return {};
    const auto data = registry_text(HKEY_CURRENT_USER, store_games_key, target.c_str());
    const auto folder = data.find(L'\n');
    const auto family = folder == data.npos ? data.npos : data.find(L'\n', folder + 1);
    const auto program = family == data.npos ? data.npos : data.find(L'\n', family + 1);
    if (folder == 0 || program == data.npos) return {};
    return StoreGame{target, data.substr(0, folder), data.substr(folder + 1, family - folder - 1),
        data.substr(family + 1, program - family - 1), data.substr(program + 1)};
}

inline std::vector<StoreGame> stored_games() {
    Key key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, store_games_key, 0, KEY_QUERY_VALUE, &key.value) != ERROR_SUCCESS) return {};
    std::vector<StoreGame> games;
    wchar_t name[16384];
    for (DWORD index = 0;; ++index) {
        DWORD length = ARRAYSIZE(name);
        const auto result = RegEnumValueW(key.value, index, name, &length, nullptr, nullptr, nullptr, nullptr);
        if (result == ERROR_NO_MORE_ITEMS) return games;
        if (result == ERROR_SUCCESS) if (auto game = read_store_game(std::wstring(name, length))) games.push_back(std::move(*game));
    }
}

inline std::optional<StoreGame> store_game_for(const std::wstring& selection) {
    for (auto& game : stored_games())
        if (selection == store_selection(game.target) ||
            (!game.program.empty() && selection == lower(game.program.filename().wstring()))) return game;
    return {};
}

inline bool valid_store_game(const StoreGame& game) {
    if (!store_target(game.target) || game.title.empty() ||
        (!game.folder.is_absolute() && game.family.empty()) ||
        (!game.program.empty() && (!game.program.is_absolute() || !valid_executable_name(game.program.filename().wstring())))) return false;
    const auto folder = game.folder.wstring(), program = game.program.wstring();
    for (const auto* field : {&game.title, &folder, &game.family, &program})
        if (field->find_first_of(L"\r\n") != field->npos) return false;
    return true;
}

inline bool save_store_game(const StoreGame& game) {
    if (!valid_store_game(game)) return false;
    const auto data = game.title + L'\n' + game.folder.wstring() + L'\n' + game.family + L'\n' + game.program.wstring();
    return RegSetKeyValueW(HKEY_CURRENT_USER, store_games_key, game.target.c_str(), REG_SZ,
        data.c_str(), static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

// A component boundary matters. C:\Games\Rally2 is not inside C:\Games\Rally.
inline bool in_install_folder(const std::filesystem::path& file, const std::filesystem::path& root) {
    if (!file.is_absolute() || !root.is_absolute() || !root.has_relative_path()) return false;
    auto folder = lower(root.lexically_normal().wstring());
    if (folder.empty()) return false;
    if (folder.back() != L'\\') folder += L'\\';
    return lower(file.lexically_normal().wstring()).starts_with(folder);
}

inline bool same_store_install(const StoreGame& game, const std::filesystem::path& program, const std::wstring& family = {}) {
    if (!game.family.empty() && !family.empty()) return lower(game.family) == lower(family);
    return in_install_folder(program, game.folder);
}

// Add, remove and first OpenXR startup can touch the same registration.
struct StoreGamesLock {
    Handle mutex{CreateMutexW(nullptr, FALSE, L"Local\\CheekyFoveatedDLSS-StoreGames")};
    bool held{};
    StoreGamesLock() {
        if (mutex) {
            const auto result = WaitForSingleObject(mutex.value, 300);
            held = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
        }
    }
    ~StoreGamesLock() { if (held) ReleaseMutex(mutex.value); }
};

inline bool store_game_enabled(const std::wstring& target) {
    return RegGetValueW(HKEY_CURRENT_USER, store_switches_key, target.c_str(), RRF_RT_REG_DWORD,
        nullptr, nullptr, nullptr) != ERROR_SUCCESS;
}

inline bool set_store_game_enabled(const std::wstring& selection, bool enabled) {
    const StoreGamesLock lock;
    if (!lock.held) return false;
    const auto game = store_game_for(selection);
    if (!game) return false;
    if (!game->program.empty()) return set_opted_in(game->program.filename().wstring(), enabled);
    if (enabled) {
        const auto result = RegDeleteKeyValueW(HKEY_CURRENT_USER, store_switches_key, game->target.c_str());
        return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND;
    }
    const DWORD off = 1;
    return RegSetKeyValueW(HKEY_CURRENT_USER, store_switches_key, game->target.c_str(), REG_DWORD,
        &off, sizeof(off)) == ERROR_SUCCESS;
}

inline bool resolve_store_game(const StoreGame& game, bool enabled, const std::filesystem::path& profile) {
    if (!valid_store_game(game)) return false;
    const auto name = lower(game.program.filename().wstring());
    if (!remember_folder(paths_key, game.program, game.program)) return false;
    const bool was_enabled = opted_in(name);
    if (!set_opted_in(name, enabled)) return false;
    if (!merge_store_edits(game.target, game.program, profile) || !save_store_game(game)) {
        set_opted_in(name, was_enabled);
        return false;
    }
    clear_store_settings(game.target);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, store_switches_key, game.target.c_str());
    if (!profile.empty()) remember_uevr(game.program, profile);
    set_removed(name, false);
    return true;
}

inline bool add_store_game(const StoreGame& game, const std::filesystem::path& profile = {}) {
    const StoreGamesLock lock;
    if (!lock.held) return false;
    const auto previous = read_store_game(game.target);
    if (previous && !previous->program.empty() && game.program.empty()) return true;
    if (game.program.empty()) return save_store_game(game);
    return resolve_store_game(game, !previous || !previous->program.empty() || store_game_enabled(game.target), profile);
}

inline bool bind_store_game(const std::filesystem::path& program, const std::wstring& family, const std::filesystem::path& profile = {}) {
    const auto name = lower(program.filename().wstring());
    if (!valid_executable_name(name) || name == L"gamelaunchhelper.exe") return false;
    const StoreGamesLock lock;
    if (!lock.held) return false;
    std::optional<StoreGame> match;
    for (auto& game : stored_games()) {
        if (!game.program.empty() || !same_store_install(game, program, family)) continue;
        if (match) return false;
        match = std::move(game);
    }
    if (!match) return false;
    match->program = program;
    return resolve_store_game(*match, store_game_enabled(match->target), profile);
}

inline void bind_current_store_game(const std::filesystem::path& program) {
    Key key;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, store_games_key, 0, KEY_QUERY_VALUE, &key.value) != ERROR_SUCCESS) return;
    wchar_t family[PACKAGE_FAMILY_NAME_MAX_LENGTH + 1]{};
    UINT32 size = ARRAYSIZE(family);
    if (GetCurrentPackageFamilyName(&size, family) != ERROR_SUCCESS) family[0] = 0;
    bind_store_game(program, family);
}
}

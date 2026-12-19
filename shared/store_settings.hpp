#pragma once
// Before detection, keep the game's INI under its store launch ID.
#include "companion.hpp"
#include "sha256.hpp"
#include "../uevr/settings_io.hpp"
#include <sstream>

namespace cheeky::companion {
inline constexpr wchar_t store_settings_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\StoreSettings";
using StoreEdits = foveated_dlss::SettingsEdits;

inline StoreEdits store_edits_from(std::string_view text) {
    StoreEdits edits;
    std::istringstream lines{std::string(text)};
    for (std::string line; std::getline(lines, line);) {
        const auto split = line.find('=');
        if (split != line.npos) edits[line.substr(0, split)] = line.substr(split + 1);
    }
    return edits;
}
inline std::filesystem::path store_settings_file(const std::wstring& target) {
    if (target.empty()) return {};
    const auto directory = config_directory(L"Store Settings");
    if (directory.empty()) return {};
    const auto id = lower(target); // Store registrations and selection keys are case-insensitive.
    constexpr std::wstring_view steam_prefix = L"steam://rungameid/";
    if (id.starts_with(steam_prefix)) {
        const auto number = id.substr(steam_prefix.size());
        if (!number.empty() && number.size() <= 20 && number.find_first_not_of(L"0123456789") == number.npos)
            return directory / (L"steam-" + number) / L"CheekyFoveatedDLSS.ini";
    }
    const auto key = sha256(std::span(reinterpret_cast<const BYTE*>(id.data()), id.size() * sizeof(wchar_t)));
    if (key.empty()) return {};
    // Keep non-Steam IDs filesystem-safe and short enough for the INI and its temporary file.
    return directory / key.substr(0, 32) / L"CheekyFoveatedDLSS.ini";
}
struct StoreSettingsFile {
    std::filesystem::path path;
    bool exists{};
};
inline bool save_store_edits(const std::filesystem::path& file, const StoreEdits& edits, std::string& error) {
    std::error_code failed;
    std::filesystem::create_directories(file.parent_path(), failed);
    if (failed) { error = "Cannot create the game's settings folder"; return false; }
    return foveated_dlss::write_settings_overrides(file, edits, error);
}
// Migrate drafts from builds that saved the edits in the registry. The file is
// authoritative once it exists, including when a user removes a line from it.
inline bool prepare_store_settings(const std::wstring& target, StoreSettingsFile& file, std::string& error, bool create = false) {
    file.path = store_settings_file(target);
    if (file.path.empty()) { error = "No settings folder"; return false; }
    std::error_code failed;
    file.exists = std::filesystem::exists(file.path, failed);
    if (failed) { error = "Cannot find the game's settings file"; return false; }
    if (file.exists) return true;
    DWORD size{};
    const auto legacy = RegGetValueW(HKEY_CURRENT_USER, store_settings_key, target.c_str(), RRF_RT_REG_BINARY, nullptr, nullptr, &size);
    if (legacy != ERROR_SUCCESS && legacy != ERROR_FILE_NOT_FOUND && legacy != ERROR_PATH_NOT_FOUND) {
        error = "Cannot read the game's previous settings";
        return false;
    }
    std::string text(size, '\0');
    if (size && RegGetValueW(HKEY_CURRENT_USER, store_settings_key, target.c_str(), RRF_RT_REG_BINARY, nullptr, text.data(), &size) != ERROR_SUCCESS) {
        error = "Cannot read the game's previous settings";
        return false;
    }
    if (!create && legacy != ERROR_SUCCESS) return true;
    text.resize(size);
    if (!save_store_edits(file.path, store_edits_from(text), error)) return false;
    file.exists = true;
    if (legacy == ERROR_SUCCESS) RegDeleteKeyValueW(HKEY_CURRENT_USER, store_settings_key, target.c_str());
    return true;
}
inline bool apply_store_edits(const StoreEdits& edits, foveated_dlss::Settings& settings, std::string& error) {
    auto updated = settings;
    for (const auto& [key, value] : edits) {
        if (key.starts_with("EyeCalibrationLearned") || !foveated_dlss::set_named_setting(updated, key, value)) {
            error = "Invalid setting: " + key;
            return false;
        }
    }
    settings = updated;
    return true;
}
// Called with the store lock held, before publishing the executable to Companion.
inline bool merge_store_edits(const std::wstring& target, const std::filesystem::path& program, const std::filesystem::path& profile) {
    StoreSettingsFile draft;
    std::string message;
    if (!prepare_store_settings(target, draft, message)) return false;
    if (!draft.exists) return true;
    const auto directory = config_directory(program);
    if (directory.empty()) return false;
    carry_over_settings(program, profile.empty() ? uevr_profile(program) : profile);
    const auto file = directory / L"CheekyFoveatedDLSS.ini";
    std::error_code error;
    const bool exists = std::filesystem::exists(file, error);
    if (error) return false;
    foveated_dlss::Settings settings;
    StoreEdits edits;
    if ((exists && !foveated_dlss::read_settings_file(file, settings, message)) ||
        !foveated_dlss::read_settings_overrides(draft.path, settings, message, &edits)) return false;
    if (edits.empty() && exists) return true;
    std::filesystem::create_directories(directory, error);
    if (error) return false;
    if (exists) return foveated_dlss::write_settings_file(file, settings, message);

    // Keep the draft until the registration succeeds. Publish a complete file
    // without overwriting settings that another process created in the meantime.
    auto temporary = file;
    temporary += L".store.tmp";
    if (!CopyFileW(draft.path.c_str(), temporary.c_str(), FALSE) ||
        !MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        return false;
    }
    return true;
}
inline void clear_store_settings(const std::wstring& target) {
    const auto file = store_settings_file(target);
    if (!file.empty()) {
        DeleteFileW(file.c_str());
        RemoveDirectoryW(file.parent_path().c_str());
    }
    RegDeleteKeyValueW(HKEY_CURRENT_USER, store_settings_key, target.c_str());
}
}

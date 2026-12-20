#pragma once
#include "auto_inject.hpp"
#include <fstream>
#include <mutex>

namespace cheeky::companion {
inline constexpr wchar_t vulkan_loader_settings_key[] = L"SOFTWARE\\Khronos\\Vulkan\\LoaderSettings";
inline constexpr wchar_t vulkan_settings_filename[] = L"vk_loader_settings.json";
inline constexpr wchar_t vulkan_manifest_filename[] = L"VK_LAYER_CHEEKY_foveated_dlss.json";

enum class VulkanProfile { ready, other_configuration, failed };

inline std::string vulkan_loader_path(const std::filesystem::path& path) {
    // The Windows Vulkan loader compares and opens narrow paths using the
    // process code page. Avoid substitutions that could match a different path.
    const auto& wide = path.native();
    if (wide.empty()) return {};
    const auto size = static_cast<int>(wide.size());
    const auto cp = GetACP();
    BOOL substituted{};
    const auto lossy = cp == CP_UTF8 ? nullptr : &substituted;
    const DWORD flags = cp == CP_UTF8 ? 0 : WC_NO_BEST_FIT_CHARS;
    const auto count = WideCharToMultiByte(cp, flags, wide.data(), size, nullptr, 0, nullptr, nullptr);
    if (count <= 0) return {};
    std::string result(count, '\0');
    if (!WideCharToMultiByte(cp, flags, wide.data(), size, result.data(), count, nullptr, lossy) || substituted)
        return {};
    return result;
}

inline bool has_other_vulkan_profile(HKEY hive, const std::filesystem::path& own) {
    Key key;
    const auto opened = RegOpenKeyExW(hive, vulkan_loader_settings_key, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key.value);
    if (opened == ERROR_FILE_NOT_FOUND) return false;
    if (opened != ERROR_SUCCESS) return true;
    std::array<wchar_t, 16384> name{};
    for (DWORD index = 0;; ++index) {
        DWORD length = static_cast<DWORD>(name.size());
        const auto status = RegEnumValueW(key.value, index, name.data(), &length, nullptr, nullptr, nullptr, nullptr);
        if (status == ERROR_NO_MORE_ITEMS) return false;
        if (status != ERROR_SUCCESS) return true;
        const std::filesystem::path candidate(std::wstring(name.data(), length));
        if (candidate.filename() == vulkan_settings_filename && _wcsicmp(candidate.c_str(), own.c_str()) != 0)
            return true;
    }
}

inline bool remove_vulkan_profile(const std::filesystem::path& file) {
    Key key;
    const auto opened = RegOpenKeyExW(HKEY_CURRENT_USER, vulkan_loader_settings_key, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &key.value);
    if (opened == ERROR_FILE_NOT_FOUND) return true;
    if (opened != ERROR_SUCCESS) return false;
    const auto result = RegDeleteValueW(key.value, file.c_str());
    return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND;
}

inline VulkanProfile sync_vulkan_profile(const std::filesystem::path& file, const std::filesystem::path& manifest) noexcept {
    try {
        static std::mutex mutex;
        std::lock_guard lock(mutex);
        if (file.empty()) return VulkanProfile::failed;

        std::error_code error;
        const auto manifest_path = std::filesystem::is_regular_file(manifest, error) ? vulkan_loader_path(manifest) : std::string{};
        std::vector<std::string> paths;
        if (!manifest_path.empty() && !layer_off() && windows_layer() == LayerState::on) {
            for (const auto& game : enabled_games()) {
                if (is_removed(game)) continue;
                const auto program = known_path(game);
                if (!program.is_absolute() || lower(program.filename().wstring()) != game ||
                    !std::filesystem::is_regular_file(program, error)) continue;
                auto path = vulkan_loader_path(program);
                if (!path.empty()) paths.push_back(std::move(path));
                // The loader matches the full path byte for byte, including case.
                // Keep the recorded path and its long spelling as possible aliases.
                std::array<wchar_t, 1024> long_name{};
                const auto length = GetLongPathNameW(program.c_str(), long_name.data(), static_cast<DWORD>(long_name.size()));
                if (length && length < long_name.size()) {
                    path = vulkan_loader_path(long_name.data());
                    if (!path.empty()) paths.push_back(std::move(path));
                }
            }
        }
        if (paths.empty()) {
            if (!remove_vulkan_profile(file)) return VulkanProfile::failed;
            std::filesystem::remove(file, error);
            return error ? VulkanProfile::failed : VulkanProfile::ready;
        }
        // The loader selects one settings file. Yield to a configuration from
        // another tool, including a machine-wide one that ours would shadow.
        if (has_other_vulkan_profile(HKEY_CURRENT_USER, file) || has_other_vulkan_profile(HKEY_LOCAL_MACHINE, {})) {
            return remove_vulkan_profile(file) ? VulkanProfile::other_configuration : VulkanProfile::failed;
        }
        std::ranges::sort(paths);
        paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
        std::string contents = "{\"file_format_version\":\"1.0.1\",\"settings\":{\"app_keys\":[";
        for (const auto& path : paths) {
            if (contents.back() != '[') contents += ',';
            contents += auto_inject::json_string(path);
        }
        contents += "],\"layers\":[{\"control\":\"auto\",\"name\":\"VK_LAYER_CHEEKY_foveated_dlss\",\"path\":";
        contents += auto_inject::json_string(manifest_path);
        contents += ",\"treat_as_implicit_manifest\":true},{\"control\":\"unordered_layer_location\"}]}}\n";

        std::ifstream existing(file, std::ios::binary);
        const std::string previous((std::istreambuf_iterator<char>(existing)), {});
        existing.close();
        if (contents != previous) {
            std::filesystem::create_directories(file.parent_path());
            const auto temporary = file.parent_path() / (L"vk_loader_settings." + std::to_wstring(GetCurrentProcessId()) + L".tmp");
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            output << contents;
            output.close();
            if (!output || !MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                DeleteFileW(temporary.c_str());
                remove_vulkan_profile(file);
                return VulkanProfile::failed;
            }
        }
        Key key;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, vulkan_loader_settings_key, 0, nullptr, 0,
                KEY_SET_VALUE | KEY_QUERY_VALUE | KEY_WOW64_64KEY, nullptr, &key.value, nullptr) != ERROR_SUCCESS)
            return VulkanProfile::failed;
        DWORD value{}, bytes = sizeof(value), type{};
        if (RegQueryValueExW(key.value, file.c_str(), nullptr, &type, reinterpret_cast<BYTE*>(&value), &bytes) == ERROR_SUCCESS &&
            type == REG_DWORD && value == 0) return VulkanProfile::ready;
        value = 0;
        return RegSetValueExW(key.value, file.c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value)) == ERROR_SUCCESS
            ? VulkanProfile::ready : VulkanProfile::failed;
    } catch (...) {
        if (!file.empty()) remove_vulkan_profile(file);
        return VulkanProfile::failed;
    }
}

inline VulkanProfile sync_vulkan_profile() noexcept {
    try {
        const auto directory = config_directory(L"Vulkan");
        const auto layer = layer_directory();
        if (directory.empty()) return VulkanProfile::failed;
        return sync_vulkan_profile(directory / vulkan_settings_filename, layer.empty() ? layer : layer / vulkan_manifest_filename);
    } catch (...) { return VulkanProfile::failed; }
}
}

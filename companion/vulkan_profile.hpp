#pragma once
#include "auto_inject.hpp"
#include "games.hpp"
#include <fstream>
#include <mutex>
#include <span>

namespace cheeky::companion {
inline constexpr wchar_t vulkan_loader_settings_key[] = L"SOFTWARE\\Khronos\\Vulkan\\LoaderSettings";
inline constexpr wchar_t vulkan_settings_filename[] = L"vk_loader_settings.json";
inline constexpr wchar_t vulkan_manifest_filename[] = L"VK_LAYER_CHEEKY_foveated_dlss.json";
inline constexpr wchar_t vulkan_aliases_key[] = L"Software\\CheekyFoveatedDLSS\\Companion\\Games\\VulkanAliases";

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

inline std::vector<std::filesystem::path> vulkan_running_paths(std::span<const std::wstring> games) {
    std::vector<std::filesystem::path> paths;
    if (games.empty()) return paths;
    const Handle processes(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!processes) return paths;
    // Learn the spelling even if the loader missed the layer on this launch.
    std::wstring path(32768, L'\0');
    PROCESSENTRY32W entry{sizeof(entry)};
    for (BOOL more = Process32FirstW(processes.value, &entry); more; more = Process32NextW(processes.value, &entry)) {
        if (std::ranges::none_of(games, [&](const auto& game) { return _wcsicmp(entry.szExeFile, game.c_str()) == 0; })) continue;
        // The process-image query can normalize the spelling read by the Vulkan loader.
        const Handle modules(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, entry.th32ProcessID));
        MODULEENTRY32W executable{sizeof(executable)};
        if (modules && Module32FirstW(modules.value, &executable) &&
            _wcsicmp(executable.szModule, entry.szExeFile) == 0 &&
            wcsnlen_s(executable.szExePath, MAX_PATH) < MAX_PATH - 1) {
            paths.emplace_back(executable.szExePath);
            continue;
        }
        const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
        DWORD length = static_cast<DWORD>(path.size());
        if (process && QueryFullProcessImageNameW(process.value, 0, path.data(), &length))
            paths.emplace_back(std::wstring_view(path.data(), length));
    }
    return paths;
}

inline std::vector<std::wstring> vulkan_saved_paths(const std::wstring& game) {
    std::vector<std::wstring> paths;
    DWORD bytes{};
    if (RegGetValueW(HKEY_CURRENT_USER, vulkan_aliases_key, game.c_str(), RRF_RT_REG_MULTI_SZ,
            nullptr, nullptr, &bytes) != ERROR_SUCCESS || bytes % sizeof(wchar_t)) return paths;
    std::wstring list(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, vulkan_aliases_key, game.c_str(), RRF_RT_REG_MULTI_SZ,
            nullptr, list.data(), &bytes) != ERROR_SUCCESS) return paths;
    for (size_t offset = 0; offset < list.size() && list[offset];) {
        const auto end = list.find(L'\0', offset);
        if (end == std::wstring::npos) break;
        paths.emplace_back(list.substr(offset, end - offset));
        offset = end + 1;
    }
    return paths;
}

inline std::vector<std::wstring> vulkan_app_paths(const std::filesystem::path& program,
    std::span<const std::filesystem::path> running) {
    const auto game = lower(program.filename().wstring());
    const auto same_program = [&](const std::filesystem::path& candidate) {
        std::error_code error;
        return candidate.is_absolute() && std::filesystem::equivalent(program, candidate, error);
    };
    const auto saved = vulkan_saved_paths(game);
    auto paths = saved;
    for (const auto& candidate : running)
        if (lower(candidate.filename().wstring()) == game) paths.push_back(candidate.native());
    std::erase_if(paths, [&](const auto& candidate) { return !same_program(candidate); });
    std::ranges::sort(paths); // Keep distinct spellings for the loader's case-sensitive comparison.
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
    if (paths != saved) {
        if (paths.empty()) RegDeleteKeyValueW(HKEY_CURRENT_USER, vulkan_aliases_key, game.c_str());
        else {
            std::wstring list;
            for (const auto& path : paths) { list += path; list += L'\0'; }
            RegSetKeyValueW(HKEY_CURRENT_USER, vulkan_aliases_key, game.c_str(), REG_MULTI_SZ,
                list.c_str(), static_cast<DWORD>((list.size() + 1) * sizeof(wchar_t)));
        }
    }

    const auto include_spelling = [&](const std::filesystem::path& spelling) {
        paths.push_back(spelling.native());
        // Steam can lowercase the library prefix and keep the game's own path.
        if (const auto prefix = steam_folder(spelling).parent_path(); !prefix.empty()) {
            const auto alias = prefix.root_path() / lower(prefix.relative_path().wstring()) /
                spelling.lexically_relative(prefix);
            if (alias.native() != spelling.native() && same_program(alias)) paths.push_back(alias.native());
        }
    };
    include_spelling(program);
    std::array<wchar_t, 1024> long_name{};
    const auto length = GetLongPathNameW(program.c_str(), long_name.data(), static_cast<DWORD>(long_name.size()));
    if (length && length < long_name.size() && std::wstring_view(long_name.data(), length) != program.native())
        include_spelling(long_name.data());
    return paths;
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
            auto games = enabled_games();
            std::erase_if(games, is_removed);
            const auto running = vulkan_running_paths(games);
            for (const auto& game : games) {
                const auto program = known_path(game);
                if (!program.is_absolute() || lower(program.filename().wstring()) != game ||
                    !std::filesystem::is_regular_file(program, error)) continue;
                for (const auto& spelling : vulkan_app_paths(program, running)) {
                    auto path = vulkan_loader_path(spelling);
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

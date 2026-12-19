#pragma once
#include <Windows.h>
#include <array>
#include <cwchar>
#include <iterator>

namespace cheeky::foveated_dlss {
struct RuntimeLibrarySearch {
    HMODULE module{};
    DWORD error{ERROR_MOD_NOT_FOUND};
    std::array<wchar_t, 32768> path{};
};
// Where Cheeky Companion keeps NVIDIA's files for DLSS 5 and Cheeky's frame
// generation, one copy for every game of this user. Empty when unknown.
inline std::array<wchar_t, 32768> shared_runtime_directory() noexcept {
    constexpr wchar_t folder[] = L"\\CheekyFoveatedDLSS\\NGX";
    std::array<wchar_t, 32768> path{};
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", path.data(), static_cast<DWORD>(path.size()));
    if (!length || length + std::size(folder) > path.size()) path[0] = L'\0';
    else wcscat_s(path.data(), path.size(), folder);
    return path;
}
// Search the shared copy, a Native VR game's Cheeky folder if provided, beside
// Cheeky, the OpenXR install folder and last the game's own folder.
inline RuntimeLibrarySearch load_runtime_library(const wchar_t* filename,
    const wchar_t* primary, const wchar_t* executable,
    void (*report)(const wchar_t*, DWORD) = nullptr,
    const wchar_t* layer = nullptr, const wchar_t* layer_host = nullptr,
    const wchar_t* shared = nullptr, const wchar_t* native_game_data = nullptr) noexcept {
    RuntimeLibrarySearch result;
    const wchar_t* directories[]{shared, native_game_data, primary, layer, layer_host, executable};
    for (unsigned i = 0; i < std::size(directories); ++i) {
        const auto directory = directories[i];
        if (!directory || !*directory) continue;
        bool searched{};
        for (unsigned j = 0; j < i; ++j) searched |= directories[j] && _wcsicmp(directories[j], directory) == 0;
        if (searched) continue;
        if (std::wcslen(directory) + std::wcslen(filename) + 2 > result.path.size()) {
            result.error = ERROR_FILENAME_EXCED_RANGE;
            continue;
        }
        swprintf_s(result.path.data(), result.path.size(), L"%s\\%s", directory, filename);
        result.module = LoadLibraryExW(result.path.data(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        result.error = result.module ? ERROR_SUCCESS : GetLastError();
        if (report) report(result.path.data(), result.error);
        if (result.module) break;
    }
    return result;
}
}

#pragma once
// Loads Cheeky's host from the OpenXR layer's own folder, for games whose
// folder has no Cheeky loader. Strictly opt-in per executable: without the
// registry value the layer behaves as if this file did not exist.
#include <Windows.h>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <string>
#include "../shared/runtime_host_api.hpp"
#pragma comment(lib, "advapi32.lib")

namespace cheeky::layer_host {
inline constexpr wchar_t games_key[] = L"Software\\CheekyFoveatedDLSS\\OpenXR\\Games";
inline constexpr std::uint32_t host_kind = static_cast<std::uint32_t>(CheekyRuntimeHost::openxr_layer);
using Log = void (*)(const char*, ...);
using StartWithConfigFn = bool (*)(std::uint32_t, const wchar_t*);
using GraphicsFn = void (*)(std::uint32_t, void*, void*);

inline std::filesystem::path module_path(HMODULE module) {
    std::wstring path(32768, L'\0');
    const auto length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    path.resize(length);
    return path;
}

// HKCU decides when it has a value, so a user can turn off a machine-wide one.
inline bool opted_in(std::wstring executable) {
    if (executable.empty()) return false;
    for (auto& c : executable) c = static_cast<wchar_t>(std::towlower(c));
    for (const auto root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        DWORD value{}, bytes = sizeof(value);
        if (RegGetValueW(root, games_key, executable.c_str(), RRF_RT_REG_DWORD, nullptr, &value, &bytes) == ERROR_SUCCESS)
            return value == 1;
    }
    return false;
}

// One folder per game: the layer's own folder is shared and not user-writable.
inline std::filesystem::path config_directory(const std::filesystem::path& executable) {
    wchar_t local[32768]{};
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", local, static_cast<DWORD>(std::size(local)));
    const auto name = executable.stem();
    if (!length || length >= std::size(local) || name.empty()) return {};
    return std::filesystem::path(local) / L"CheekyFoveatedDLSS" / name;
}

// Only one Cheeky may own a process. A game-folder loader can be present
// before its worker has loaded the host, so check for the loader as well.
inline const wchar_t* loaded_cheeky_module() noexcept {
    for (const auto* name : {L"CheekyFoveatedDLSSHost.dll", L"CheekyFoveatedDLSSRuntime.dll", L"CheekyFoveatedDLSS.addon64"})
        if (GetModuleHandleW(name)) return name;
    for (const auto* name : {L"dxgi.dll", L"version.dll", L"CheekyFoveatedDLSS.asi"}) {
        const auto module = GetModuleHandleW(name);
        if (module && GetProcAddress(module, "CheekyBootstrap_Status")) return name;
    }
    return nullptr;
}

// Never throws and never reports failure to OpenXR: the game must start anyway.
inline void start(const std::filesystem::path& layer_directory, Log log) noexcept {
    try {
        const auto executable = module_path(nullptr);
        if (!opted_in(executable.filename().wstring())) return;
        if (const auto* present = loaded_cheeky_module()) {
            log("LAYER-HOST skipped: %ls is already loaded\n", present);
            return;
        }
        const auto config = config_directory(executable);
        std::error_code error;
        if (!config.empty()) std::filesystem::create_directories(config, error);
        if (config.empty() || error) {
            log("LAYER-HOST skipped: settings folder unavailable error=%d\n", error.value());
            return;
        }
        const auto path = layer_directory / L"Host" / L"CheekyFoveatedDLSSHost.dll";
        const auto host = LoadLibraryExW(path.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!host) {
            log("LAYER-HOST load failed error=%lu path=%ls\n", GetLastError(), path.c_str());
            return;
        }
        // Keep the reference even if startup fails: hooks may already be installed.
        const auto begin = reinterpret_cast<StartWithConfigFn>(GetProcAddress(host, "CheekyHost_StartWithConfig"));
        const bool started = begin && begin(host_kind, config.c_str());
        log("LAYER-HOST %s host=%ls settings=%ls\n", started ? "started" : "start failed; see the host log",
            path.c_str(), config.c_str());
    } catch (...) {
        log("LAYER-HOST startup exception contained\n");
    }
}

// The session's graphics device, for games that never present a desktop window.
// The host ignores this unless the layer started it. A null device pauses
// processing. Call without any layer lock held.
inline void graphics(unsigned api, void* device, void* queue) noexcept {
    if (device && api != 11 && api != 12) return;
    const auto host = GetModuleHandleW(L"CheekyFoveatedDLSSHost.dll");
    const auto notify = host ? reinterpret_cast<GraphicsFn>(GetProcAddress(host, "CheekyHost_OpenXRGraphics")) : nullptr;
    if (notify) notify(api == 12 ? 1U : 0U, device, queue);
}
}

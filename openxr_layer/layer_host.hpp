#pragma once
// Loads Cheeky's host from the OpenXR layer's own folder, for games whose
// folder has no Cheeky loader. A store game explicitly added by the user
// can register its executable the first time OpenXR starts in that game.
#include <Windows.h>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include "../shared/store_games.hpp"
#include "../shared/native_vr_install.hpp"
#include "../shared/runtime_host_api.hpp"

namespace cheeky::layer_host {
using companion::games_key;
using companion::opted_in;
using companion::config_directory;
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

// Only one Cheeky may own a process. A game-folder loader can be present
// before its worker has loaded the host, so check for it and retired loaders.
inline const wchar_t* loaded_cheeky_module(HMODULE observer = nullptr) noexcept {
    for (const auto* name : {L"CheekyFoveatedDLSSHost.dll", L"CheekyFoveatedDLSSRuntime.dll", L"CheekyFoveatedDLSS.addon64"}) {
        const auto module = GetModuleHandleW(name);
        if (module && module != observer) return name;
    }
    for (const auto* name : {L"dxgi.dll", L"version.dll", L"CheekyFoveatedDLSS.asi"}) {
        const auto module = GetModuleHandleW(name);
        if (module && GetProcAddress(module, "CheekyBootstrap_Status")) return name;
    }
    return nullptr;
}

// In a game that UEVR made a VR game, Cheeky's bridge in UEVR starts it.
inline bool uevr_is_host() noexcept {
    if (GetModuleHandleW(L"UEVRBackend.dll") || GetModuleHandleW(L"CheekyUEVRBridge.dll")) return true;
    const auto old_plugin = GetModuleHandleW(L"CheekyFoveatedDLSS.dll");
    return old_plugin && GetProcAddress(old_plugin, "uevr_plugin_initialize");
}

// Never throws and never reports failure to OpenXR: the game must start anyway.
inline void start(const std::filesystem::path& layer_directory, Log log, bool headset_menu11 = false) noexcept {
    try {
        const auto executable = module_path(nullptr);
        if (!companion::layer_off()) companion::bind_current_store_game(executable);
        if (!opted_in(executable.filename().wstring())) return;
        if (native_vr::manages(executable)) {
            log("LAYER-HOST skipped: game uses the native VR proxy\n");
            return;
        }
        if (uevr_is_host()) {
            log("LAYER-HOST skipped: UEVR\n");
            return;
        }
        const auto runtime_path = layer_directory / L"Host" / L"CheekyFoveatedDLSSRuntime.dll";
        const auto runtime = GetModuleHandleW(runtime_path.c_str());
        using ObserverActive = bool (*)();
        const auto observe = runtime ? reinterpret_cast<ObserverActive>(
            GetProcAddress(runtime, "CheekyVkSharedObserverActive")) : nullptr;
        const bool vulkan = observe && observe();
        if (const auto* present = loaded_cheeky_module(vulkan ? runtime : nullptr)) {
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
        const auto* entry = headset_menu11 ? "CheekyHost_StartOpenXRMenu11" :
            vulkan ? "CheekyHost_StartVulkanWithConfig" : "CheekyHost_StartWithConfig";
        const auto begin = reinterpret_cast<StartWithConfigFn>(GetProcAddress(host, entry));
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

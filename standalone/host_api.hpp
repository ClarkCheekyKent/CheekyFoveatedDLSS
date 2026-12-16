#pragma once
#include <Windows.h>
#include <cstdint>

// Start once, outside DllMain. Host values match CheekyRuntimeHost.
using CheekyHostStartFn = bool (*)(std::uint32_t);
// Same, but keeps the log, settings and reports in config_directory (created if
// missing) instead of the host DLL's folder.
using CheekyHostStartWithConfigFn = bool (*)(std::uint32_t, const wchar_t*);
// OpenXR layer host only. Renderer 0 is D3D11 and 1 is D3D12, as in Tick. A null
// device means the session ended.
using CheekyHostOpenXRGraphicsFn = void (*)(std::uint32_t, void*, void*);
using CheekyHostSnapshotFn = bool (*)(char*, std::uint32_t);
// For a program that starts the runtime and knows its presentation itself, as
// the UEVR plugin does: only the in-game menu, on the desktop and in the
// headset. It installs no graphics hooks and refuses once Start has succeeded.
struct CheekyHostMenu {
    std::uint32_t size{sizeof(CheekyHostMenu)};
    std::uint32_t reserved{};
    void* swapchain{}; // IDXGISwapChain
    void* queue{};     // The swap chain's own ID3D12CommandQueue; null for D3D11.
    std::uint64_t attachment{};
    bool (*command)(std::uint64_t, const char*){};
    bool (*snapshot)(char*, std::uint32_t){};
    bool (*watch)(char*, std::uint32_t){}; // Optional.
    const wchar_t* config_directory{};     // Read by the first call only.
    const char* name{};                    // Shown in the menu. Must stay valid.
};
// Every frame, right before the game's Present.
using CheekyHostPresentMenuFn = bool (*)(const CheekyHostMenu*);
// Before the swap chain is resized or replaced, and when the calls above end.
using CheekyHostReleaseMenuFn = void (*)();

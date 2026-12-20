#pragma once
#include <Windows.h>
#include <cstdint>

// Process-local ABI between the standalone DXGI host and the OpenXR API layer.
// texture is AddRef'd by acquire and must be released by the caller.
struct CheekyOpenXRMenuFrame {
    std::uint32_t size{sizeof(CheekyOpenXRMenuFrame)};
    std::uint32_t graphics_api{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t format{};
    float display_width{};
    float display_height{};
    void* device{};
    void* queue{};
    void* texture{};
};

// How large the desktop canvas is in the headset, 1.5 m away: the menu at 100%
// then takes up about 48 degrees.
inline constexpr float cheeky_menu_meters_per_pixel = 1.35F / 1010.F;

using CheekyOpenXRMenuAcquire = bool(__cdecl*)(CheekyOpenXRMenuFrame*);
// Additive non-blocking exports: 0 ready, 1 closed/no update, E_PENDING busy.
using CheekyOpenXRMenuTryAcquire = std::int32_t(__cdecl*)(CheekyOpenXRMenuFrame*);
// On success returns an AddRef'd D3D11 texture and a keyed mutex held at key 1.
// The consumer releases key 0 after copying, then releases both COM references.
using CheekyOpenXRMenuShared11 = std::int32_t(__cdecl*)(void*, void*, void**, void**);
// Render the menu from the OpenXR frame callback on its D3D11 device.
using CheekyOpenXRMenuDraw11 = void(__cdecl*)(void*, void*, HWND);
using CheekyOpenXRMenuPointer = void(__cdecl*)(float, float, bool, bool);
using CheekyOpenXRMenuCopy11 = bool(__cdecl*)(void*, void*);
using CheekyOpenXRMenuExecute11 = bool(__cdecl*)(void*, void*);
using CheekyOpenXRMenuSubmit12 = bool(__cdecl*)(void*, void*, void*, void*, std::uint64_t);
using CheekyOpenXRMenuTrySubmit12 = std::int32_t(__cdecl*)(void*, void*, void*, void*, std::uint64_t);
using CheekyOpenXRMenuReport = void(__cdecl*)(std::uint32_t);
using CheekyOpenXRMenuDiagnosticFn = void(__cdecl*)(const char*);

struct CheekyOpenXRMenuCursorInput {
    std::uint32_t size{sizeof(CheekyOpenXRMenuCursorInput)};
    float u{}, v{}; // Normalized desktop pointer, independent of menu refresh.
    std::uint32_t valid{}, controllers{1}, down{};
    std::uint64_t desktop_activity{};
};
using CheekyOpenXRMenuCursorInputFn = bool(__cdecl*)(CheekyOpenXRMenuCursorInput*);
using CheekyOpenXRMenuCursorLayerFn = void(__cdecl*)(bool);

enum CheekyOpenXRMenuStatus : std::uint32_t {
    cheeky_xr_menu_submitted,
    cheeky_xr_menu_graphics_mismatch,
    cheeky_xr_menu_device_mismatch,
    cheeky_xr_menu_format_unavailable,
    cheeky_xr_menu_swapchain_failed,
    cheeky_xr_menu_tracking_unavailable,
    cheeky_xr_menu_image_failed,
    cheeky_xr_menu_copy_failed,
    cheeky_xr_menu_end_frame_rejected,
};

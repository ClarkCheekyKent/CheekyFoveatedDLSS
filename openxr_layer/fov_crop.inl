// Included after the overlay upload helpers and before the OpenXR entry points.
namespace headset_crop {
using namespace cheeky::fov_crop;

bool explicit_directx_launch() {
    int count{};
    auto* args = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!args) return false;
    bool directx{};
    for (int i = 1; i < count; ++i)
        directx |= !_wcsicmp(args[i], L"-dx11") || !_wcsicmp(args[i], L"-d3d11") ||
            !_wcsicmp(args[i], L"-dx12") || !_wcsicmp(args[i], L"-d3d12");
    LocalFree(args);
    return directx;
}

bool startup_size_supported(const XrInstanceCreateInfo& info, bool acc_process, bool forced_directx = false) noexcept {
    bool d3d11{}, d3d12{}, other_graphics{};
    for (uint32_t i = 0; i < info.enabledExtensionCount; ++i) {
        const auto* name = info.enabledExtensionNames[i];
        d3d11 |= std::strcmp(name, XR_KHR_D3D11_ENABLE_EXTENSION_NAME) == 0;
        d3d12 |= std::strcmp(name, XR_KHR_D3D12_ENABLE_EXTENSION_NAME) == 0;
        other_graphics |= std::strcmp(name, "XR_KHR_vulkan_enable") == 0 || std::strcmp(name, "XR_KHR_vulkan_enable2") == 0 ||
            std::strcmp(name, "XR_KHR_opengl_enable") == 0 || std::strcmp(name, "XR_KHR_opengl_es_enable") == 0;
    }
    // OpenComposite caches stereo sizes before creating even its temporary
    // session. ACC renders on D3D11 despite OpenComposite enabling other APIs.
    const bool acc_opencomposite = acc_process && d3d11 &&
        std::strcmp(info.applicationInfo.applicationName, "OpenComposite_AC2-Win64-Shipping") == 0;
    return ((d3d11 || d3d12) && (!other_graphics || forced_directx)) || acc_opencomposite;
}

Settings read_profile() noexcept {
    try {
        const auto executable = cheeky::layer_host::module_path(nullptr);
        if (!cheeky::layer_host::opted_in(executable.filename().wstring())) return {};
        const auto folder = cheeky::layer_host::config_directory(executable);
        if (folder.empty()) return {};
        const auto path = folder / L"CheekyFoveatedDLSS.ini";
        const auto value = [&](const wchar_t* key, float fallback) {
            wchar_t wide[32]{};
            const auto length = GetPrivateProfileStringW(L"CheekyFoveatedDLSS", key, L"", wide, unsigned(std::size(wide)), path.c_str());
            char ascii[32]{};
            if (!length || length >= std::size(wide) - 1) return fallback;
            for (unsigned i = 0; i < length; ++i) {
                if (wide[i] > 127) return fallback;
                ascii[i] = static_cast<char>(wide[i]);
            }
            float number{};
            const auto result = std::from_chars(ascii, ascii + length, number);
            return result.ec == std::errc{} && result.ptr == ascii + length && std::isfinite(number) ? number : fallback;
        };
        wchar_t mode[8]{};
        GetPrivateProfileStringW(L"CheekyFoveatedDLSS", L"FovCropAdvanced", L"0", mode, unsigned(std::size(mode)), path.c_str());
        Settings settings;
        settings.advanced = std::wcscmp(mode, L"1") == 0 || _wcsicmp(mode, L"true") == 0;
        settings.horizontal = value(L"FovCropHorizontal", 1);
        settings.vertical = value(L"FovCropVertical", 1);
        settings.up = value(L"FovCropUp", 1);
        settings.down = value(L"FovCropDown", 1);
        settings.outer = value(L"FovCropOuter", 1);
        settings.inner = value(L"FovCropInner", 1);
        return settings;
    } catch (...) { return {}; }
}

enum class StereoFov { unknown, mutable_fov, fixed_fov };

bool can_write(const Dispatch& dispatch) {
    return dispatch.create_swapchain && dispatch.destroy_swapchain && dispatch.enumerate_swapchain_images &&
        dispatch.acquire_swapchain_image && dispatch.wait_swapchain_image && dispatch.release_swapchain_image &&
        dispatch.locate_views;
}

StereoFov stereo_fov(const Dispatch& dispatch, XrInstance instance, XrSystemId system) {
    XrViewConfigurationProperties properties{XR_TYPE_VIEW_CONFIGURATION_PROPERTIES};
    if (!dispatch.get_view_configuration_properties || XR_FAILED(dispatch.get_view_configuration_properties(
            instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, &properties))) return StereoFov::unknown;
    if (properties.fovMutable) return StereoFov::mutable_fov;
    return can_write(dispatch) ? StereoFov::fixed_fov : StereoFov::unknown;
}

bool needs_pixels(const SessionState& state) {
    return state.crop_fixed || (state.crop_overlay.preview.preview && enabled(state.crop_overlay.preview));
}

bool compatible(const SessionState& state) {
    return (state.graphics_api == 11 || state.graphics_api == 12) && !state.quad_output && state.view_space &&
        state.view_configuration == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
}

extern "C" __declspec(dllexport) PreviewStatus __cdecl CheekyFovCrop_GetPreviewStatusV1() noexcept {
    std::lock_guard lock(state_mutex);
    const SessionState* current{};
    for (const auto& [handle, state] : sessions)
        if (state.running && (!current || state.generation > current->generation)) current = &state;
    if (!current) return PreviewStatus::waiting;
    return compatible(*current) ? current->crop_overlay.status : PreviewStatus::incompatible;
}

bool locate_optics(XrSession session, XrSpace view_space, const Dispatch& dispatch, XrTime time,
    std::array<XrView, 2>& optics, bool require_pose = true) {
    XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
    locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locate.displayTime = time;
    locate.space = view_space;
    XrViewState tracking{XR_TYPE_VIEW_STATE};
    for (auto& eye : optics) eye.type = XR_TYPE_VIEW;
    std::uint32_t count{};
    constexpr auto valid_pose = XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
    return dispatch.locate_views && XR_SUCCEEDED(dispatch.locate_views(session, &locate, &tracking,
        unsigned(optics.size()), &count, optics.data())) && count == optics.size() &&
        (!require_pose || (tracking.viewStateFlags & valid_pose) == valid_pose) && valid(optics[0].fov) && valid(optics[1].fov);
}

#include "fov_padding.inl"

void update(SessionState& state, const XrFrameEndInfo* source) {
    if (!compatible(state) || !state.running || !source || !source->layerCount) return;
    auto& overlay = state.crop_overlay;
    const auto now = GetTickCount64();
    if (now < overlay.next_query) return;
    overlay.next_query = now + 120;
    PreviewV1 options;
    const auto runtime = GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll");
    const auto query = runtime ? reinterpret_cast<GetPreviewV1>(GetProcAddress(runtime, "CheekyFovCrop_GetPreviewV1")) : nullptr;
    const auto preview = query && query(&options) ? options.settings : Settings{};
    std::lock_guard lock(state_mutex);
    overlay.preview = preview;
    overlay.status = state.crop_padding && source->environmentBlendMode == XR_ENVIRONMENT_BLEND_MODE_OPAQUE
        ? PreviewStatus::available : PreviewStatus::incompatible;
}

}

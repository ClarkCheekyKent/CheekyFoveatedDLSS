// Included after the overlay upload helpers and before the OpenXR entry points.
namespace headset_crop {
using namespace cheeky::fov_crop;

bool startup_size_supported(const XrInstanceCreateInfo& info, bool acc_process) noexcept {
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
    return ((d3d11 || d3d12) && !other_graphics) || acc_opencomposite;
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

StereoFov stereo_fov(const Dispatch& dispatch, XrInstance instance, XrSystemId system) {
    XrViewConfigurationProperties properties{XR_TYPE_VIEW_CONFIGURATION_PROPERTIES};
    if (!dispatch.get_view_configuration_properties || XR_FAILED(dispatch.get_view_configuration_properties(
            instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, &properties))) return StereoFov::unknown;
    if (properties.fovMutable) return StereoFov::mutable_fov;
    return dispatch.create_swapchain && dispatch.destroy_swapchain && dispatch.enumerate_swapchain_images &&
        dispatch.acquire_swapchain_image && dispatch.wait_swapchain_image && dispatch.release_swapchain_image &&
        dispatch.locate_views ? StereoFov::fixed_fov : StereoFov::unknown;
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

// Prepare display-only pixels on the app thread. The presenter uses the last
// released atlas while the game updates the second swapchain.
void update(SessionState& state, const Dispatch& dispatch, const XrFrameEndInfo* source) {
    if (!compatible(state) || !state.running || !source || !source->layerCount) return;
    auto& overlay = state.crop_overlay;
    if (source->environmentBlendMode != XR_ENVIRONMENT_BLEND_MODE_OPAQUE) {
        std::lock_guard lock(state_mutex);
        overlay.status = PreviewStatus::incompatible;
        return;
    }
    const auto now = GetTickCount64();
    if (!overlay.next_query || now >= overlay.next_query) {
        overlay.next_query = now + 120;
        PreviewV1 options;
        const auto runtime = GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll");
        const auto query = runtime ? reinterpret_cast<GetPreviewV1>(GetProcAddress(runtime, "CheekyFovCrop_GetPreviewV1")) : nullptr;
        overlay.preview = query && query(&options) ? options.settings : Settings{};
    }

    Mask mask;
    mask.preview = overlay.preview.preview;
    for (unsigned eye = 0; eye < mask.active.size(); ++eye) {
        mask.active[eye] = bounds(state.fov_crop, eye);
        mask.desired[eye] = mask.preview ? bounds(overlay.preview, eye) : mask.active[eye];
    }
    if (mask.needed() && now >= overlay.next_optics) {
        overlay.next_optics = now + 120;
        std::array<XrView, 2> optics{};
        if (locate_optics(state.session, state.view_space, dispatch, source->displayTime, optics)) {
            std::lock_guard lock(state_mutex);
            overlay.optics = optics;
            overlay.optics_valid = true;
        }
    }
    {
        std::lock_guard lock(state_mutex);
        overlay.visible = mask.needed() && overlay.optics_valid && overlay.published < overlay.buffers.size() &&
            overlay.published_mask.preview == mask.preview;
        if (source->layerCount > state.max_layers || state.max_layers - source->layerCount < 2) {
            overlay.status = PreviewStatus::layer_limit;
            return;
        }
        if (now < overlay.retry_at) return;
        overlay.status = mask.needed() && !overlay.optics_valid ? PreviewStatus::waiting : PreviewStatus::available;
    }
    if (!mask.needed() || !overlay.optics_valid || (overlay.visible && mask == overlay.published_mask)) return;

    const unsigned index = overlay.published == 0 ? 1 : 0;
    auto& pending = overlay.buffers[index];
    // The presenter may still be submitting the previous atlas. The unpublished
    // buffer can only lose readers until this function publishes it again.
    if (pending && pending.use_count() > 1) return;
    if (!pending) pending = std::make_shared<SessionState::CropOverlay::Buffer>();
    auto& buffer = *pending;
    const auto failed = [&] {
        destroy_menu(buffer.colors, dispatch);
        buffer.uploads.clear();
        overlay.prepared = {};
        overlay.retry_at = now + 1000;
        std::lock_guard lock(state_mutex);
        overlay.status = PreviewStatus::upload_failed;
    };
    if (!performance_overlay::create_chain(state, dispatch, buffer.colors, buffer.uploads, atlas_size, atlas_size)) {
        failed();
        return;
    }
    const bool bgra = buffer.colors.format == DXGI_FORMAT_B8G8R8A8_UNORM || buffer.colors.format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (overlay.prepared.pixels.empty() || overlay.prepared_mask != mask) {
        overlay.prepared = {atlas_size, atlas_size, paint_mask(mask, bgra)};
        overlay.prepared_mask = mask;
    }
    std::unique_lock<std::recursive_mutex> gate;
    if (state.graphics_api == 11 || gate_swapchain_calls.load(std::memory_order_acquire)) {
        gate = std::unique_lock(cheeky::quad_capture::d3d11_dispatch_mutex, std::try_to_lock);
        if (!gate.owns_lock()) return;
    }
    const auto result = performance_overlay::upload(state, dispatch, buffer.colors, buffer.uploads, overlay.prepared);
    if (gate.owns_lock()) gate.unlock();
    if (result == performance_overlay::Upload::later) return;
    if (result == performance_overlay::Upload::failed) {
        failed();
        return;
    }
    overlay.prepared = {};
    std::lock_guard lock(state_mutex);
    overlay.published = index;
    overlay.published_mask = mask;
    overlay.visible = true;
}

struct Frame {
    std::array<XrCompositionLayerQuad, 2> overlays;
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    std::shared_ptr<SessionState::CropOverlay::Buffer> mask_image;
    XrFrameEndInfo frame{};

    const XrFrameEndInfo* apply(XrSession session, const XrFrameEndInfo* source, std::uint32_t application_layers) {
        if (!source || !source->layers || !source->layerCount ||
            source->environmentBlendMode != XR_ENVIRONMENT_BLEND_MODE_OPAQUE) return source;

        application_layers = std::min(application_layers, source->layerCount);
        XrSwapchain colors{};
        XrSpace view_space{};
        std::array<XrView, 2> optics;
        bool preview{};
        {
            std::lock_guard lock(state_mutex);
            const auto it = sessions.find(session);
            if (it == sessions.end() || !it->second.running || !compatible(it->second)) return source;
            auto& state = it->second;
            auto& overlay = state.crop_overlay;
            if (source->layerCount > state.max_layers || state.max_layers - source->layerCount < 2) {
                overlay.status = PreviewStatus::layer_limit;
                return source;
            }
            if (!overlay.visible) return source;
            mask_image = overlay.buffers[overlay.published];
            colors = mask_image->colors.swapchain;
            optics = overlay.optics;
            view_space = state.view_space;
            preview = overlay.published_mask.preview;
        }
        const auto* end = source->layers + application_layers;
        if (std::none_of(source->layers, end, [](const auto* layer) { return layer && layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION; }))
            return source;
        // Keep the mask in the headset's original eye projections. Its pose
        // follows the head, independently of game and Frame Gen scene poses.
        const bool flash = preview && source->displayTime % 1'000'000'000 < 330'000'000;
        layers.reserve(source->layerCount + overlays.size());
        layers.assign(source->layers, end);
        for (unsigned eye = 0; eye < overlays.size(); ++eye) {
            const auto& fov = optics[eye].fov;
            const float left = std::tan(fov.angleLeft), right = std::tan(fov.angleRight);
            const float up = std::tan(fov.angleUp), down = std::tan(fov.angleDown);
            auto& quad = overlays[eye];
            quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            quad.space = view_space;
            quad.eyeVisibility = eye == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
            quad.subImage = {colors, mask_tile(eye, flash), 0};
            quad.pose = optics[eye].pose;
            const auto center = rotate_menu_vector(quad.pose.orientation, {(left + right) * .5F, (up + down) * .5F, -1.F});
            quad.pose.position.x += center.x;
            quad.pose.position.y += center.y;
            quad.pose.position.z += center.z;
            quad.size = {std::abs(right - left), std::abs(up - down)};
            layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad));
        }
        layers.insert(layers.end(), end, source->layers + source->layerCount);
        frame = *source;
        frame.layerCount = static_cast<std::uint32_t>(layers.size());
        frame.layers = layers.data();
        return &frame;
    }
};
}

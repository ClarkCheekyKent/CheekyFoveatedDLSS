// Included after the overlay upload helpers and before the OpenXR entry points.
namespace headset_crop {
using namespace cheeky::fov_crop;

constexpr UINT outline_size = 512, outline_stroke = 2;
constexpr XrRect2Di black_tile{{2, outline_size + 2}, {4, 4}};
constexpr XrRect2Di outline_tile{{0, 0}, {outline_size, outline_size}};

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

bool mutable_stereo(const Dispatch& dispatch, XrInstance instance, XrSystemId system) {
    XrViewConfigurationProperties properties{XR_TYPE_VIEW_CONFIGURATION_PROPERTIES};
    return dispatch.get_view_configuration_properties && XR_SUCCEEDED(dispatch.get_view_configuration_properties(
        instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, &properties)) && properties.fovMutable;
}

// Called on the application thread. The presenter can submit repeatedly using
// the same released image. It never acquires or changes the colors swapchain.
void update(SessionState& state, const Dispatch& dispatch, const XrFrameEndInfo* source) {
    if (!state.fov_crop_supported || !state.running || state.quad_output ||
        state.view_configuration != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO || !source ||
        source->environmentBlendMode != XR_ENVIRONMENT_BLEND_MODE_OPAQUE || !source->layerCount) return;
    auto& overlay = state.crop_overlay;
    const auto now = GetTickCount64();
    if (now >= overlay.next_query) {
        overlay.next_query = now + 120;
        PreviewV1 options;
        const auto runtime = GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll");
        const auto query = runtime ? reinterpret_cast<GetPreviewV1>(GetProcAddress(runtime, "CheekyFovCrop_GetPreviewV1")) : nullptr;
        const auto preview = query && query(&options) ? options.settings : Settings{};
        std::lock_guard lock(state_mutex);
        overlay.preview = preview;
    }
    if (overlay.ready || overlay.failed || (!overlay.preview.preview && !enabled(state.fov_crop))) return;
    constexpr UINT width = outline_size, height = outline_size + 8;
    if (!performance_overlay::create_chain(state, dispatch, overlay.colors, overlay.uploads, width, height)) {
        overlay.failed = true;
        log_startup("FOV-CROP color swapchain creation failed\n");
        return;
    }
    cheeky::performance_card::Image image{width, height, std::vector<std::uint32_t>(width * height)};
    for (unsigned row = 0; row < outline_size; ++row) {
        const auto start = image.pixels.begin() + row * width;
        if (row < outline_stroke || row >= outline_size - outline_stroke) std::fill_n(start, width, 0xffffffff);
        else {
            std::fill_n(start, outline_stroke, 0xffffffff);
            std::fill_n(start + width - outline_stroke, outline_stroke, 0xffffffff);
        }
    }
    std::fill(image.pixels.begin() + outline_size * width, image.pixels.end(), 0xff000000);
    const auto result = performance_overlay::upload(state, dispatch, overlay.colors, overlay.uploads, image);
    if (result == performance_overlay::Upload::later) return;
    if (result == performance_overlay::Upload::failed) {
        overlay.failed = true;
        log_startup("FOV-CROP color swapchain upload failed\n");
        return;
    }
    std::lock_guard lock(state_mutex);
    overlay.ready = true;
}

struct Frame {
    std::array<XrCompositionLayerQuad, 4> overlays;
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    XrFrameEndInfo frame{};

    const XrFrameEndInfo* apply(XrSession session, const XrFrameEndInfo* source) {
        if (!source || !source->layers || !source->layerCount ||
            source->environmentBlendMode != XR_ENVIRONMENT_BLEND_MODE_OPAQUE) return source;
        Settings active, preview;
        XrSwapchain colors{};
        unsigned limit{};
        cheeky::openxr::ProjectionSelection scene;
        {
            std::lock_guard lock(state_mutex);
            const auto it = sessions.find(session);
            if (it == sessions.end() || !it->second.crop_overlay.ready || !it->second.running ||
                it->second.quad_output || it->second.view_configuration != XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) return source;
            const auto& state = it->second;
            active = state.fov_crop;
            preview = state.crop_overlay.preview;
            colors = state.crop_overlay.colors.swapchain;
            limit = state.max_layers;
            if (source->layerCount >= limit) return source;
            scene = cheeky::openxr::select_projection(source, [session](XrSwapchain chain) {
                const auto found = swapchains.find(chain);
                return found != swapchains.end() && found->second.session == session &&
                    found->second.create_info.width == 4 && found->second.create_info.height == 4;
            });
        }
        if (!scene.projection || !scene.projection->space) return source;
        const unsigned black = enabled(active) && limit - source->layerCount >= 2 ? 2U : 0U;
        // One slow pulse per second, shared by game and synthetic frames.
        const bool flash = preview.preview && source->displayTime % 1'000'000'000 < 330'000'000 &&
            limit - source->layerCount >= black + 2;
        if (!black && !flash) return source;

        std::array<XrFovf, 2> full{};
        for (unsigned eye = 0; eye < full.size(); ++eye) {
            const auto& view = scene.projection->views[eye];
            if (!valid(view.fov)) return source;
            const auto actual = bounds(active, eye);
            full[eye] = full_fov(view.fov, actual);
            if (!valid(full[eye])) return source;
        }
        layers.reserve(source->layerCount + black + (flash ? 2 : 0));
        const auto add_overlay = [&](unsigned eye, bool outline) {
            const auto& view = scene.projection->views[eye];
            const auto fov = outline ? sub_fov(full[eye], bounds(preview, eye)) : full[eye];
            const float left = std::tan(fov.angleLeft), right = std::tan(fov.angleRight);
            const float up = std::tan(fov.angleUp), down = std::tan(fov.angleDown);
            auto& quad = overlays[eye + (outline ? 2 : 0)];
            quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            quad.space = scene.projection->space;
            quad.eyeVisibility = eye == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
            quad.subImage = {colors, outline ? outline_tile : black_tile, 0};
            quad.pose = view.pose;
            // A plane one meter from this eye. Its edges follow the same rays
            // as the view rectangle, including on canted headsets. Keep the app
            // scene as the compositor's only real projection layer.
            const auto center = rotate_menu_vector(quad.pose.orientation, {(left + right) * .5F, (up + down) * .5F, -1.F});
            quad.pose.position.x += center.x;
            quad.pose.position.y += center.y;
            quad.pose.position.z += center.z;
            quad.size = {right - left, up - down};
            if (outline) quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad));
        };
        if (black) for (unsigned eye = 0; eye < 2; ++eye) add_overlay(eye, false);
        for (unsigned index = 0; index < source->layerCount; ++index) {
            layers.push_back(source->layers[index]);
            if (flash && index == scene.layer_index)
                for (unsigned eye = 0; eye < 2; ++eye) add_overlay(eye, true);
        }
        frame = *source;
        frame.layerCount = static_cast<std::uint32_t>(layers.size());
        frame.layers = layers.data();
        return &frame;
    }
};
}

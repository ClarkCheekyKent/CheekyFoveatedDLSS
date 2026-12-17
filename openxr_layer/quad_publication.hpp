#pragma once

#include "quad_capture.hpp"

namespace cheeky::quad_publication {

using quad_capture::ComPtr;
using quad_capture::Input;
using Views = std::array<XrCompositionLayerProjectionView, 4>;
using EyeInputs = std::array<Input, 2>;

inline std::uint64_t color_bytes(DXGI_FORMAT format, unsigned width, unsigned height,
                                 unsigned images, unsigned slices = 1) {
    using fg::color_family;
    unsigned stride{};
    switch (color_family(format)) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: stride = 4; break;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: stride = 8; break;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: stride = 16; break;
    }
    return std::uint64_t(width) * height * images * slices * stride;
}

inline ComPtr<IDXGIAdapter3> adapter_for(ID3D11Device* device) {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIAdapter3> result;
    if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) &&
        SUCCEEDED(dxgi->GetAdapter(&adapter))) adapter.As(&result);
    return result;
}

// Output chains live for the XR session and are shared by FG and native frames.
struct Output11 : quad_capture::Compositor11 {
    explicit Output11(unsigned percent) : wide_percent(percent) {}

    const unsigned wide_percent;
    PFN_xrLocateViews locate{};
    std::array<XrViewConfigurationView, 4> sizes{};
    std::array<XrExtent2Di, 4> source_extents{};
    std::atomic<std::uint64_t> estimated_bytes{};
    void (*log)(const char*, ...){};
    ComPtr<ID3D11DeviceContext1> context1;
    ComPtr<ID3DDeviceContextState> draw_state;

    bool initialize() {
        if (!Compositor11::initialize(false) || FAILED(immediate.As(&context1))) return false;
        ComPtr<ID3D11Device1> device1;
        const auto level = device->GetFeatureLevel();
        return SUCCEEDED(device.As(&device1)) && SUCCEEDED(device1->CreateDeviceContextState(
            0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &draw_state));
    }

    void close() {
        std::lock_guard gate(quad_capture::d3d11_dispatch_mutex);
        if (multithread) {
            fg::D3D11Bridge::ContextGuard guard(multithread.Get());
            for (auto& eye : eyes) if (eye.chain) {
                destroy(eye.chain);
                eye = {};
            }
            immediate->Flush();
        }
        source_extents = {};
        estimated_bytes = 0;
    }

    ~Output11() { close(); }

    XrResult locate_quad(const XrViewLocateInfo& request, XrViewState* state,
                         std::array<XrView, 4>& views) const {
        auto info = request;
        info.viewConfigurationType = quad_capture::configuration;
        for (auto& view : views) view.type = XR_TYPE_VIEW;
        uint32_t count{};
        const auto result = locate(session, &info, state, unsigned(views.size()), &count, views.data());
        return XR_SUCCEEDED(result) && count != views.size() ? XR_ERROR_RUNTIME_FAILURE : result;
    }

    XrResult locate_stereo(const XrViewLocateInfo* info, XrViewState* state,
                           unsigned capacity, unsigned* count, XrView* views) const {
        if (!info || !state || !count || (capacity && !views)) return XR_ERROR_VALIDATION_FAILURE;
        *count = 2;
        if (capacity == 1) return XR_ERROR_SIZE_INSUFFICIENT;
        std::array<XrView, 4> quad{};
        if (capacity >= 2) for (unsigned i = 0; i < 2; ++i) quad[i].next = views[i].next;
        const auto result = locate_quad(*info, state, quad);
        if (XR_SUCCEEDED(result) && capacity >= 2) std::copy_n(quad.begin(), 2, views);
        return result;
    }

    bool ensure_output(unsigned view, const Input& input, const std::array<float, 4>& crop) {
        auto& current = eyes[view];
        const auto source = input.image.imageRect.extent;
        const auto& previous = source_extents[view];
        // Keep the allocation stable as the projection moves. A new source
        // size or format can change how many source pixels the view contains.
        if (current.chain && current.format == input.format &&
            ((previous.width == source.width && previous.height == source.height) || current.acquired)) return true;

        const double scale = view < 2 ? double(wide_percent) / 100.0 : 1.0;
        const auto dimension = [scale](int source_pixels, float span, unsigned limit) {
            const auto pixels = std::lround(double(source_pixels) * std::min(span, 1.f) * scale);
            return std::min(unsigned(std::max(1L, pixels)), limit);
        };
        const unsigned width = dimension(source.width, crop[2], sizes[view].maxImageRectWidth);
        const unsigned height = dimension(source.height, crop[3], sizes[view].maxImageRectHeight);
        if (current.acquired) {
            XrSwapchainImageWaitInfo wait_info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            if (!current.waited && wait(current.chain, &wait_info) != XR_SUCCESS) return false;
            current.waited = true;
            XrSwapchainImageReleaseInfo release_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            if (release(current.chain, &release_info) != XR_SUCCESS) return false;
            current.acquired = current.waited = false;
        }
        if (!current.chain || current.width != width || current.height != height || current.format != input.format) {
            Eye replacement;
            if (!create_output(replacement, input.format, width, height)) return false;
            if (current.chain && XR_FAILED(destroy(current.chain))) {
                destroy(replacement.chain);
                return false;
            }
            current = std::move(replacement);
            if (log) log("QUAD-OUTPUT view=%u allocated=%ux%u images=%zu source=%dx%d scale_percent=%u\n",
                view, width, height, current.images.size(), source.width, source.height, view < 2 ? wide_percent : 100u);
        }
        source_extents[view] = source;
        return true;
    }

    bool write(const EyeInputs& inputs, const XrCompositionLayerProjectionView* stereo,
               XrSpace space, XrTime time, Views& views) {
        std::lock_guard gate(quad_capture::d3d11_dispatch_mutex);
        fg::D3D11Bridge::ContextGuard guard(multithread.Get());
        XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
        info.space = space;
        info.displayTime = time;
        XrViewState state{XR_TYPE_VIEW_STATE};
        std::array<XrView, 4> quad{};
        if (XR_FAILED(locate_quad(info, &state, quad)) ||
            !(state.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) return false;
        std::array<std::array<float, 4>, 4> rects{};
        for (unsigned i = 0; i < views.size(); ++i) {
            const unsigned eye = i % 2;
            if (!valid(inputs[eye])) return false;
            // Both output views describe the source image's pose. The runtime
            // can reproject it, including on a generated frame with a midpoint pose.
            rects[i] = quad_capture::inset_rect(stereo[eye].fov, quad[i].fov);
            const auto& r = rects[i];
            if (!std::all_of(r.begin(), r.end(), [](float v) { return std::isfinite(v); }) ||
                r[0] < -.002f || r[1] < -.002f || r[2] <= 0 || r[3] <= 0 ||
                r[0] + r[2] > 1.002f || r[1] + r[3] > 1.002f) return false;
        }
        for (unsigned i = 0; i < views.size(); ++i)
            if (!ensure_output(i, inputs[i % 2], rects[i])) return false;
        std::uint64_t bytes{};
        for (const auto& e : eyes) bytes += color_bytes(e.format, e.width, e.height, unsigned(e.images.size()));
        estimated_bytes = bytes;

        bool okay = true;
        for (unsigned i = 0; i < views.size(); ++i) {
            auto& e = eyes[i];
            if (!e.acquired) {
                XrSwapchainImageAcquireInfo acquire_info{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                if (acquire(e.chain, &acquire_info, &e.index) != XR_SUCCESS) { okay = false; break; }
                e.acquired = true;
            }
            if (!e.waited) {
                // Retry at the next frame if the compositor is still using this image.
                XrSwapchainImageWaitInfo wait_info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                if (wait(e.chain, &wait_info) != XR_SUCCESS) { okay = false; break; }
                e.waited = true;
            }
            if (e.index >= e.images.size()) { okay = false; break; }
        }
        if (okay) {
            struct DrawState {
                ID3D11DeviceContext1* context;
                ComPtr<ID3DDeviceContextState> previous;
                ~DrawState() { context->SwapDeviceContextState(previous.Get(), nullptr); }
            } state_scope{context1.Get(), {}};
            context1->SwapDeviceContextState(draw_state.Get(), &state_scope.previous);
            const std::array<float, 4> full{0, 0, 1, 1};
            for (unsigned i = 0; i < views.size(); ++i) {
                const auto& e = eyes[i];
                const auto& input = inputs[i % 2];
                if (!record(immediate.Get(), i, input, input, full, e.images[e.index].texture, &rects[i])) {
                    okay = false;
                    break;
                }
                views[i] = stereo[i % 2];
                views[i].next = nullptr;
                views[i].fov = quad[i].fov;
                views[i].subImage = {e.chain, {{0, 0}, {int(e.width), int(e.height)}}, 0};
            }
            recorded_views.clear();
        }
        for (auto& e : eyes) if (e.waited) {
            XrSwapchainImageReleaseInfo release_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            if (release(e.chain, &release_info) == XR_SUCCESS) e.acquired = e.waited = false;
            else okay = false;
        }
        immediate->Flush();
        return okay && SUCCEEDED(device->GetDeviceRemovedReason());
    }
};

} // namespace cheeky::quad_publication

#pragma once

#include "quad_capture.hpp"
#include "fg_transport.hpp"
#include "../shared/quad_publication_settings.hpp"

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

struct Output {
    explicit Output(unsigned percent) : requested_wide_percent(percent) {}
    virtual ~Output() = default;
    virtual void close() = 0;
    XrSession xr_session{};
    std::atomic<unsigned> requested_wide_percent;
    PFN_xrLocateViews locate{};
    std::array<XrViewConfigurationView, 4> sizes{};
    std::atomic<std::uint64_t> estimated_bytes{};
    void (*log)(const char*, ...){};

    XrResult locate_quad(const XrViewLocateInfo& request, XrViewState* state,
                         std::array<XrView, 4>& views) const {
        auto info = request;
        info.viewConfigurationType = quad_capture::configuration;
        for (auto& view : views) view.type = XR_TYPE_VIEW;
        uint32_t count{};
        const auto result = locate(xr_session, &info, state, unsigned(views.size()), &count, views.data());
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

    using Crops = std::array<std::array<float, 4>, 4>;
    bool projections(const XrCompositionLayerProjectionView* stereo, XrSpace space, XrTime time,
                     Views& views, Crops& crops) const {
        XrViewLocateInfo info{XR_TYPE_VIEW_LOCATE_INFO};
        info.space = space;
        info.displayTime = time;
        XrViewState state{XR_TYPE_VIEW_STATE};
        std::array<XrView, 4> quad{};
        if (XR_FAILED(locate_quad(info, &state, quad)) ||
            !(state.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) return false;
        for (unsigned i = 0; i < views.size(); ++i) {
            const auto& eye = stereo[i % 2];
            auto fov = quad[i].fov;
            // The submitted pose and FOV describe the image the game rendered.
            // Some games crop the wide projection more tightly than xrLocateViews.
            fov.angleLeft = std::max(fov.angleLeft, eye.fov.angleLeft);
            fov.angleRight = std::min(fov.angleRight, eye.fov.angleRight);
            fov.angleUp = std::min(fov.angleUp, eye.fov.angleUp);
            fov.angleDown = std::max(fov.angleDown, eye.fov.angleDown);
            if (i >= 2) {
                const auto& wide = views[i % 2].fov;
                fov.angleLeft = std::max(fov.angleLeft, wide.angleLeft);
                fov.angleRight = std::min(fov.angleRight, wide.angleRight);
                fov.angleUp = std::min(fov.angleUp, wide.angleUp);
                fov.angleDown = std::max(fov.angleDown, wide.angleDown);
                if (fov.angleRight <= fov.angleLeft || fov.angleUp <= fov.angleDown)
                    fov = quad_capture::inset_fov(wide);
            }
            const auto r = quad_capture::inset_rect(eye.fov, fov);
            if (!std::all_of(r.begin(), r.end(), [](float v) { return std::isfinite(v); }) ||
                r[0] < -.002f || r[1] < -.002f || r[2] <= 0 || r[3] <= 0 ||
                r[0] + r[2] > 1.002f || r[1] + r[3] > 1.002f) return false;
            crops[i] = r;
            views[i] = eye;
            views[i].next = nullptr;
            views[i].fov = fov;
        }
        return true;
    }

    static unsigned dimension(int source_pixels, float span, unsigned scale, unsigned limit) {
        const auto pixels = std::lround(double(source_pixels) * std::min(span, 1.f) * scale / 100.0);
        return std::min(unsigned(std::max(1L, pixels)), limit);
    }
};

// Output chains live for the XR session and are shared by FG and native frames.
struct Output11 : Output, quad_capture::Compositor11 {
    explicit Output11(unsigned percent) : Output(percent) {}
    unsigned applied_wide_percent{};
    std::array<XrExtent2Di, 4> source_extents{};
    std::array<XrSwapchain, 4> retired_chains{};
    ComPtr<ID3D11Query> retirement_query;
    bool retirement_pending{};
    bool hold_runtime_context{};
    unsigned failed_wide_percent{};
    ULONGLONG retry_resize_at{};
    ComPtr<ID3D11DeviceContext1> context1;
    ComPtr<ID3DDeviceContextState> draw_state;

    bool initialize() {
        if (!Compositor11::initialize(false) || FAILED(immediate.As(&context1))) return false;
        ComPtr<ID3D11Device1> device1;
        const auto level = device->GetFeatureLevel();
        const D3D11_QUERY_DESC query{D3D11_QUERY_EVENT, 0};
        return SUCCEEDED(device->CreateQuery(&query, &retirement_query)) &&
            SUCCEEDED(device.As(&device1)) && SUCCEEDED(device1->CreateDeviceContextState(
            0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &draw_state));
    }

    void collect_retired(bool drain = false) {
        if (!retirement_pending) return;
        HRESULT status;
        do {
            status = immediate->GetData(retirement_query.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (status != S_FALSE || !drain || FAILED(device->GetDeviceRemovedReason())) break;
            Sleep(1);
        } while (true);
        if (status == S_FALSE && SUCCEEDED(device->GetDeviceRemovedReason())) return;
        for (auto& chain : retired_chains) if (chain && XR_SUCCEEDED(destroy(chain))) chain = XR_NULL_HANDLE;
        retirement_pending = std::any_of(retired_chains.begin(), retired_chains.end(), [](auto chain) { return chain != XR_NULL_HANDLE; });
    }

    void close() override {
        std::lock_guard gate(quad_capture::d3d11_dispatch_mutex);
        collect_retired(true);
        if (std::any_of(eyes.begin(), eyes.end(), [](const auto& eye) { return eye.chain != XR_NULL_HANDLE; })) {
            // The presenter has stopped. Include every draw made after the
            // previous resize before destroying the current set.
            {
                fg::D3D11Bridge::ContextGuard guard(multithread.Get());
                immediate->End(retirement_query.Get());
                immediate->Flush();
            }
            while (immediate->GetData(retirement_query.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_FALSE &&
                   SUCCEEDED(device->GetDeviceRemovedReason())) Sleep(1);
            for (auto& eye : eyes) if (eye.chain && XR_SUCCEEDED(destroy(eye.chain))) eye = {};
        }
        source_extents = {};
        estimated_bytes = 0;
    }

    ~Output11() { close(); }

    bool ensure_outputs(const EyeInputs& inputs, const std::array<std::array<float, 4>, 4>& crops) {
        const auto percent = requested_wide_percent.load(std::memory_order_relaxed);
        std::array<XrExtent2Di, 4> sources{};
        std::array<unsigned, 4> widths{}, heights{};
        bool needs_swap{}, can_draw = true, acquired{};
        for (unsigned i = 0; i < eyes.size(); ++i) {
            const auto& input = inputs[i % 2];
            const auto& current = eyes[i];
            const auto source = sources[i] = input.image.imageRect.extent;
            const bool format_matches = current.chain && current.format == input.format;
            can_draw &= current.chain != XR_NULL_HANDLE;
            acquired |= current.acquired;
            const unsigned scale = i < 2 ? percent : 100u;
            // Keep the allocation stable as the projection moves.
            if (format_matches && (i >= 2 || percent == applied_wide_percent) &&
                source_extents[i].width == source.width && source_extents[i].height == source.height) continue;
            const auto width = dimension(source.width, crops[i][2], scale, sizes[i].maxImageRectWidth);
            const auto height = dimension(source.height, crops[i][3], scale, sizes[i].maxImageRectHeight);
            if (!format_matches || current.width != width || current.height != height) {
                widths[i] = width;
                heights[i] = height;
                needs_swap = true;
            }
        }
        if (needs_swap) {
            // Continue using the current set while an old image is acquired
            // or a previous set is still retiring. Keep at most one old set.
            if (acquired || retirement_pending ||
                (can_draw && failed_wide_percent == percent && GetTickCount64() < retry_resize_at)) return can_draw;
            std::array<Eye, 4> replacements{};
            for (unsigned i = 0; i < eyes.size(); ++i) {
                if (!widths[i] || create_output(replacements[i], inputs[i % 2].format, widths[i], heights[i])) continue;
                for (const auto& candidate : replacements) if (candidate.chain) destroy(candidate.chain);
                failed_wide_percent = percent;
                retry_resize_at = GetTickCount64() + 500;
                if (log && can_draw) log("QUAD-OUTPUT resize deferred scale_percent=%u failed_view=%u\n", percent, i);
                return can_draw;
            }
            for (unsigned i = 0; i < eyes.size(); ++i) if (replacements[i].chain) {
                retired_chains[i] = eyes[i].chain;
                retirement_pending |= retired_chains[i] != XR_NULL_HANDLE;
                eyes[i] = std::move(replacements[i]);
                if (log) log("QUAD-OUTPUT view=%u allocated=%ux%u images=%zu source=%dx%d scale_percent=%u\n",
                    i, widths[i], heights[i], eyes[i].images.size(), sources[i].width, sources[i].height, i < 2 ? percent : 100u);
            }
            if (retirement_pending) immediate->End(retirement_query.Get());
        }
        source_extents = sources;
        applied_wide_percent = percent;
        retry_resize_at = 0;
        return true;
    }

    bool write(const EyeInputs& inputs, const XrCompositionLayerProjectionView* stereo,
               XrSpace space, XrTime time, Views& views) {
        std::lock_guard gate(quad_capture::d3d11_dispatch_mutex);
        collect_retired();
        std::optional<fg::D3D11Bridge::ContextGuard> runtime_guard;
        if (hold_runtime_context) runtime_guard.emplace(multithread.Get());
        Crops rects{};
        if (!valid(inputs[0]) || !valid(inputs[1]) || !projections(stereo, space, time, views, rects)) return false;
        if (!ensure_outputs(inputs, rects)) return false;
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
            fg::D3D11Bridge::ContextGuard draw_guard(multithread.Get());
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

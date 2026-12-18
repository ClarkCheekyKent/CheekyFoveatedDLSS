#pragma once

#include "quad_publication.hpp"
#include <utility>

namespace cheeky::quad_publication {

struct Output12 : Output {
    explicit Output12(unsigned percent) : Output(percent) {}
    ~Output12() override { close(); }

    using Images = std::array<fg::Image, 2>;
    using Subimages = std::array<XrSwapchainSubImage, 2>;
    using Formats = std::array<DXGI_FORMAT, 2>;
    static DXGI_FORMAT image_format(const fg::Image& image) {
        if (!image || !image->texture) return DXGI_FORMAT_UNKNOWN;
        return fg::capture_format(image->texture->GetDesc().Format, image->presentation_format);
    }
    struct Eye {
        XrSwapchain chain{};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        unsigned width{}, height{}, index{};
        XrExtent2Di source{};
        std::vector<XrSwapchainImageD3D12KHR> images;
        bool acquired{}, waited{};
    };
    PFN_xrCreateSwapchain create{};
    PFN_xrDestroySwapchain destroy{};
    PFN_xrEnumerateSwapchainImages enumerate{};
    PFN_xrAcquireSwapchainImage acquire{};
    PFN_xrWaitSwapchainImage wait{};
    PFN_xrReleaseSwapchainImage release{};
    std::mutex capture_mutex, presentation_mutex;
    fg::Transport captures, uploads;
    std::array<Eye, 4> eyes{};
    std::array<XrSwapchain, 4> retired{};
    std::uint64_t retired_ticket{};
    unsigned applied_wide_percent{};
    ULONGLONG retry_resize_at{};

    bool initialize(ID3D12Device* device, ID3D12CommandQueue* game_queue, ID3D12CommandQueue* runtime_queue) {
        if (!device || !game_queue || !runtime_queue || !create || !destroy || !enumerate || !acquire || !wait || !release)
            return false;
        return captures.initialize(device, game_queue) && uploads.initialize(device, runtime_queue);
    }

    void close() override {
        std::scoped_lock lock(capture_mutex, presentation_mutex);
        captures.drain();
        uploads.drain();
        for (auto& chain : retired) if (chain && XR_SUCCEEDED(destroy(chain))) chain = XR_NULL_HANDLE;
        for (auto& eye : eyes) if (eye.chain && XR_SUCCEEDED(destroy(eye.chain))) eye = {};
        uploads.fence.Reset();
        estimated_bytes = 0;
    }

    fg::Image capture(ID3D12Resource* source, DXGI_FORMAT declared, bool shared_snapshot = false) {
        const auto desc = source->GetDesc();
        const auto format = fg::capture_format(desc.Format, declared);
        if (desc.SampleDesc.Count != 1 || format == DXGI_FORMAT_UNKNOWN) return {};
        std::lock_guard lock(capture_mutex);
        auto* commands = captures.begin();
        if (!commands) return {};
        auto copy = captures.copy(*commands, source, D3D12_RESOURCE_STATE_RENDER_TARGET, format);
        if (!copy) { commands->list->Close(); return {}; }
        if (shared_snapshot) captures.freeze(*commands, copy);
        std::uint64_t ticket{};
        return captures.execute(*commands, ticket) ? copy : fg::Image{};
    }

    bool allocate(Eye& eye) const {
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
        info.format = eye.format;
        info.width = eye.width;
        info.height = eye.height;
        info.sampleCount = info.faceCount = info.arraySize = info.mipCount = 1;
        if (XR_FAILED(create(xr_session, &info, &eye.chain))) return false;
        uint32_t count{};
        if (XR_FAILED(enumerate(eye.chain, 0, &count, nullptr)) || !count) return false;
        eye.images.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        return XR_SUCCEEDED(enumerate(eye.chain, count, &count,
            reinterpret_cast<XrSwapchainImageBaseHeader*>(eye.images.data()))) && count == eye.images.size();
    }

    bool ensure_outputs(const Subimages& subimages, const std::array<DXGI_FORMAT, 2>& formats, const Crops& crops) {
        const auto percent = requested_wide_percent.load(std::memory_order_relaxed);
        std::array<Eye, 4> replacement{};
        bool resize{}, can_draw = true, busy{};
        for (unsigned i = 0; i < eyes.size(); ++i) {
            auto& candidate = replacement[i];
            const auto& current = eyes[i];
            const auto source = candidate.source = subimages[i % 2].imageRect.extent;
            const auto format = candidate.format = formats[i % 2];
            can_draw &= current.chain != XR_NULL_HANDLE;
            busy |= current.acquired || retired[i] != XR_NULL_HANDLE;
            if (current.chain && format == current.format && (i >= 2 || percent == applied_wide_percent) &&
                current.source.width == source.width && current.source.height == source.height) continue;
            const unsigned scale = i < 2 ? percent : 100u;
            const auto width = dimension(source.width, crops[i][2], scale, sizes[i].maxImageRectWidth);
            const auto height = dimension(source.height, crops[i][3], scale, sizes[i].maxImageRectHeight);
            if (!current.chain || width != current.width || height != current.height || format != current.format) {
                candidate.width = width;
                candidate.height = height;
                resize = true;
            }
        }
        if (resize) {
            if (busy || (can_draw && GetTickCount64() < retry_resize_at)) return can_draw;
            for (unsigned i = 0; i < eyes.size(); ++i) {
                if (!replacement[i].width || allocate(replacement[i])) continue;
                for (auto& candidate : replacement) if (candidate.chain) destroy(candidate.chain);
                retry_resize_at = GetTickCount64() + 500;
                if (log) log("QUAD-OUTPUT DX12 resize deferred scale_percent=%u failed_view=%u\n", percent, i);
                return can_draw;
            }
            retired_ticket = uploads.serial;
            for (unsigned i = 0; i < eyes.size(); ++i) if (replacement[i].chain) {
                retired[i] = eyes[i].chain;
                eyes[i] = std::move(replacement[i]);
                const auto& e = eyes[i];
                if (log) log("QUAD-OUTPUT view=%u allocated=%ux%u images=%zu source=%dx%d scale_percent=%u format=%d\n",
                    i, e.width, e.height, e.images.size(), e.source.width, e.source.height, i < 2 ? percent : 100u, int(e.format));
            }
        }
        std::uint64_t bytes{};
        for (unsigned i = 0; i < eyes.size(); ++i) {
            auto& e = eyes[i];
            e.source = subimages[i % 2].imageRect.extent;
            bytes += color_bytes(e.format, e.width, e.height, unsigned(e.images.size()));
        }
        applied_wide_percent = percent;
        estimated_bytes = bytes;
        retry_resize_at = 0;
        return true;
    }

    bool write(const Images& images, const Subimages& subimages, const XrCompositionLayerProjectionView* stereo,
               XrSpace space, XrTime time, Views& views, const Formats& output_formats = {}) {
        std::lock_guard lock(presentation_mutex);
        if (!uploads.fence) return false;
        if (uploads.completed(retired_ticket))
            for (auto& chain : retired) if (chain && XR_SUCCEEDED(destroy(chain))) chain = XR_NULL_HANDLE;
        Crops crops{};
        if (!projections(stereo, space, time, views, crops)) return false;
        Formats source_formats{}, targets = output_formats;
        for (unsigned eye = 0; eye < images.size(); ++eye) {
            const auto& source = images[eye];
            if (!source || !source->texture || !source->ready_fence) return false;
            const auto desc = source->texture->GetDesc();
            const auto& sub = subimages[eye];
            const auto& r = sub.imageRect;
            const auto width = source->layout.width ? source->layout.width : desc.Width;
            const auto height = source->layout.height ? source->layout.height : desc.Height;
            if (r.offset.x < 0 || r.offset.y < 0 || r.extent.width <= 0 || r.extent.height <= 0 ||
                std::uint64_t(r.offset.x) + r.extent.width > width || std::uint64_t(r.offset.y) + r.extent.height > height ||
                sub.imageArrayIndex >= desc.DepthOrArraySize) return false;
            source_formats[eye] = image_format(source);
            if (source_formats[eye] == DXGI_FORMAT_UNKNOWN) return false;
            if (targets[eye] == DXGI_FORMAT_UNKNOWN) targets[eye] = source_formats[eye];
        }
        if (!ensure_outputs(subimages, targets, crops)) return false;
        auto* commands = uploads.begin();
        if (!commands) return false;
        bool okay = true;
        for (unsigned i = 0; i < eyes.size(); ++i) {
            auto& e = eyes[i];
            if (!e.acquired) {
                XrSwapchainImageAcquireInfo info{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                if (acquire(e.chain, &info, &e.index) != XR_SUCCESS) { okay = false; break; }
                e.acquired = true;
            }
            if (!e.waited) {
                XrSwapchainImageWaitInfo info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                if (wait(e.chain, &info) != XR_SUCCESS) { okay = false; break; }
                e.waited = true;
            }
            if (e.index >= e.images.size() || !record(*commands, i, images[i % 2], subimages[i % 2], source_formats[i % 2], crops[i])) {
                okay = false;
                break;
            }
            views[i].subImage = {e.chain, {{0, 0}, {int(e.width), int(e.height)}}, 0};
        }
        for (const auto& image : images) if (okay && image->ready_fence->GetCompletedValue() < image->ready_value)
            okay = SUCCEEDED(uploads.queue->Wait(image->ready_fence.Get(), image->ready_value));
        if (okay) {
            std::uint64_t ticket{};
            okay = uploads.execute(*commands, ticket);
        } else commands->list->Close();
        // OpenXR orders its image access after the draws on the bound queue.
        // Transport keeps the command context and textures alive until completion.
        for (auto& e : eyes) if (e.waited) {
            XrSwapchainImageReleaseInfo info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            if (release(e.chain, &info) == XR_SUCCESS) e.acquired = e.waited = false;
            else okay = false;
        }
        return okay && SUCCEEDED(uploads.device->GetDeviceRemovedReason());
    }

    bool record(fg::Transport::Context& commands, unsigned view, const fg::Image& source,
                const XrSwapchainSubImage& sub, DXGI_FORMAT format, const std::array<float, 4>& crop) {
        const auto& e = eyes[view];
        const auto desc = source->texture->GetDesc();
        const auto& rect = sub.imageRect;
        const float width = float(source->layout.width ? source->layout.width : desc.Width);
        const float height = float(source->layout.height ? source->layout.height : desc.Height);
        fg::ColorDraw::Constants constants;
        constants.region[0] = (rect.offset.x + crop[0] * rect.extent.width) / width;
        constants.region[1] = (rect.offset.y + crop[1] * rect.extent.height) / height;
        constants.region[2] = crop[2] * rect.extent.width / width;
        constants.region[3] = crop[3] * rect.extent.height / height;
        source->layout.constants(constants.crop, constants.spans, constants.texel);
        if (source->presentation_feather >= 0) constants.texel[2] = source->presentation_feather;
        constants.options[0] = fg::srgb_color(format) && !fg::srgb_color(e.format) ? 1.f : 0.f;
        if (source->fg_border.visible) {
            const auto& b = source->fg_border;
            constants.border[0] = b.x; constants.border[1] = b.y; constants.border[2] = b.w; constants.border[3] = b.h;
            constants.options[1] = 1.f; constants.options[2] = 2.f / width; constants.options[3] = 2.f / height;
        }
        auto* input = source->texture.Get();
        auto* target = e.images[e.index].texture;
        constexpr auto ps = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        const auto readable = source->state & ps ? source->state : ps;
        fg::color_transition(commands.list.Get(), input, source->state, readable);
        const bool good = uploads.draw.record(uploads.device.Get(), commands.list.Get(), commands.bindings, input,
            format, sub.imageArrayIndex, target, e.format, {0, 0, float(e.width), float(e.height), 0, 1}, constants);
        fg::color_transition(commands.list.Get(), input, readable, source->state);
        commands.images.push_back(source);
        commands.borrowed.emplace_back(target);
        return good;
    }
};

} // namespace cheeky::quad_publication

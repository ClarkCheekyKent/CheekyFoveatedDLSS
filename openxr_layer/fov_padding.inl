// A fixed-FOV compositor receives a full-frustum projection. The game and FG
// still work with the small eye textures. Save color while the writer owns the
// XR image, then clear and copy into our own full-size XR image at submission.
struct Padding {
    struct Border {
        RECT retained{};
        std::array<RECT, 4> red{};
        unsigned red_count{};
    };
    struct Output {
        XrSwapchain swapchain{};
        XrExtent2Di size{};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        std::vector<XrSwapchainImageD3D11KHR> images11;
        std::vector<XrSwapchainImageD3D12KHR> images12;
        std::optional<unsigned> pending_image;
    };
    struct Input {
        cheeky::fg::Image image;
        XrSwapchainSubImage sub;
        Placement placement;
        DXGI_FORMAT format;
        std::optional<Border> border;
    };

    XrSession session;
    Dispatch xr;
    cheeky::fg::Transport game, runtime;
    Microsoft::WRL::ComPtr<ID3D11Device> device11;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context11;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> clear11;
    Microsoft::WRL::ComPtr<ID3D11Multithread> multithread;
    std::vector<cheeky::fg::Image> snapshots11;
    std::mutex mutex;
    std::array<Output, 2> output;
    std::array<RECT, 2> logged_retained{};
    std::atomic<unsigned> failures{};
    bool logged{}, logged_depth{};

    Padding(XrSession s, const Dispatch& dispatch) : session(s), xr(dispatch) {}
    Padding(const Padding&) = delete;

    static std::shared_ptr<Padding> create(const SessionState& state, const Dispatch& dispatch) {
        auto pad = std::make_shared<Padding>(state.session, dispatch);
        if (!state.graphics_device) return {};
        if (state.graphics_api == 11) {
            pad->device11 = static_cast<ID3D11Device*>(state.graphics_device);
            pad->device11->GetImmediateContext(&pad->context11);
            if (!pad->context11 || FAILED(pad->context11.As(&pad->multithread)) ||
                FAILED(pad->context11.As(&pad->clear11))) return {};
            pad->multithread->SetMultithreadProtected(TRUE);
        } else {
            auto* device = static_cast<ID3D12Device*>(state.graphics_device);
            auto* queue = static_cast<ID3D12CommandQueue*>(state.graphics_queue);
            if (!queue || !pad->game.initialize(device, queue)) return {};
            if (state.runtime_order && runtime_wait_swapchain_image.load() && runtime_release_swapchain_image.load() &&
                !pad->runtime.initialize(device, state.runtime_order->runtime.Get())) return {};
        }
        return pad;
    }

    ~Padding() {
        game.drain();
        runtime.drain();
        const auto gate = swapchain_gate();
        for (auto& eye : output) if (eye.swapchain) xr.destroy_swapchain(eye.swapchain);
    }

    bool uses_runtime_queue(bool presenter) const { return presenter && bool(runtime.queue); }

    cheeky::fg::Image capture(IUnknown* texture, DXGI_FORMAT format, bool presenter) {
        const auto gate = swapchain_gate();
        std::lock_guard lock(mutex);
        if (device11) {
            auto* image = static_cast<ID3D11Texture2D*>(texture);
            D3D11_TEXTURE2D_DESC desc{};
            image->GetDesc(&desc);
            if (!cheeky::fg::compatible_color(format, desc.Format)) return {};
            const bool resolve = desc.SampleDesc.Count > 1;
            if (resolve) {
                unsigned support{};
                if (!cheeky::fg::writable_color(desc.Format, format) || FAILED(device11->CheckFormatSupport(format, &support)) ||
                    !(support & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE)) return {};
            }
            desc.Format = format;
            desc.SampleDesc = {1, 0};
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.CPUAccessFlags = desc.MiscFlags = desc.BindFlags = 0;
            cheeky::fg::Image copy;
            auto free = snapshots11.end();
            for (auto it = snapshots11.begin(); it != snapshots11.end(); ++it) {
                if (it->use_count() != 1) continue;
                D3D11_TEXTURE2D_DESC existing{};
                (*it)->texture11->GetDesc(&existing);
                if (existing.Width == desc.Width && existing.Height == desc.Height && existing.Format == desc.Format &&
                    existing.ArraySize == desc.ArraySize && existing.MipLevels == desc.MipLevels) {
                    copy = *it;
                    break;
                }
                free = it;
            }
            if (!copy) {
                if (snapshots11.size() >= 16) {
                    if (free == snapshots11.end()) return {};
                    snapshots11.erase(free);
                }
                copy = std::make_shared<cheeky::fg::TransportImage>();
                if (FAILED(device11->CreateTexture2D(&desc, nullptr, &copy->texture11))) return {};
                snapshots11.push_back(copy);
            }
            cheeky::fg::D3D11Bridge::ContextGuard guard(multithread.Get());
            if (resolve) {
                for (unsigned slice = 0; slice < desc.ArraySize; ++slice)
                    context11->ResolveSubresource(copy->texture11.Get(), slice, image, slice, format);
            } else {
                context11->CopyResource(copy->texture11.Get(), image);
            }
            return SUCCEEDED(device11->GetDeviceRemovedReason()) ? copy : cheeky::fg::Image{};
        }
        auto* image = static_cast<ID3D12Resource*>(texture);
        auto desc = image->GetDesc();
        if (!cheeky::fg::compatible_color(format, desc.Format)) return {};
        auto& commands = uses_runtime_queue(presenter) ? runtime : game;
        const bool resolve = desc.SampleDesc.Count > 1;
        if (resolve) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
            if (!cheeky::fg::writable_color(desc.Format, format) ||
                FAILED(commands.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) ||
                !(support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE)) return {};
        }
        auto* context = commands.begin();
        if (!context) return {};
        desc.Format = format;
        if (resolve) desc.Alignment = 0; // Let the device choose single-sample alignment.
        auto copy = resolve ? commands.image(desc) : commands.copy(*context, image, D3D12_RESOURCE_STATE_RENDER_TARGET, format);
        if (!copy) {
            context->list->Close();
            return {};
        }
        if (resolve) {
            using cheeky::fg::color_transition;
            auto* list = context->list.Get();
            auto* target = copy->texture.Get();
            color_transition(list, image, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
            color_transition(list, target, copy->state, D3D12_RESOURCE_STATE_RESOLVE_DEST);
            for (unsigned slice = 0; slice < desc.DepthOrArraySize; ++slice)
                list->ResolveSubresource(target, slice, image, slice, format);
            color_transition(list, target, D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COMMON);
            color_transition(list, image, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            copy->state = D3D12_RESOURCE_STATE_COMMON;
            context->borrowed.emplace_back(image);
            context->images.push_back(copy);
            context->written.push_back(copy);
        }
        std::uint64_t ticket{};
        return commands.execute(*context, ticket) ? copy : cheeky::fg::Image{};
    }

    bool retire(Output& eye) {
        game.drain();
        runtime.drain();
        if (XR_FAILED(xr.destroy_swapchain(eye.swapchain))) return false;
        eye = {};
        return true;
    }

    bool ensure(Output& eye, const Input& input) {
        const auto shape = input.placement.full;
        if (eye.swapchain && eye.size.width == shape.width && eye.size.height == shape.height && eye.format == input.format)
            return true;
        if (eye.swapchain && !retire(eye)) return false;
        XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        create.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        create.format = input.format;
        create.width = shape.width;
        create.height = shape.height;
        create.sampleCount = create.faceCount = create.arraySize = create.mipCount = 1;
        if (XR_FAILED(xr.create_swapchain(session, &create, &eye.swapchain))) return false;
        unsigned count{};
        if (XR_SUCCEEDED(xr.enumerate_swapchain_images(eye.swapchain, 0, &count, nullptr)) && count) {
            XrSwapchainImageBaseHeader* images{};
            if (device11) {
                eye.images11.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
                images = reinterpret_cast<XrSwapchainImageBaseHeader*>(eye.images11.data());
            } else {
                eye.images12.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
                images = reinterpret_cast<XrSwapchainImageBaseHeader*>(eye.images12.data());
            }
            if (XR_SUCCEEDED(xr.enumerate_swapchain_images(eye.swapchain, count, &count, images))) {
                eye.size = shape;
                eye.format = input.format;
                return true;
            }
        }
        xr.destroy_swapchain(eye.swapchain);
        eye = {};
        return false;
    }

    static Border border_for(Bounds bounds, const Placement& full, const Placement& output, bool flash) {
        if (full.fov.angleLeft > full.fov.angleRight) {
            const float left = bounds.left;
            bounds.left = 1 - bounds.right;
            bounds.right = 1 - left;
        }
        if (full.fov.angleUp < full.fov.angleDown) {
            const float top = bounds.top;
            bounds.top = 1 - bounds.bottom;
            bounds.bottom = 1 - top;
        }
        const auto width = long(output.full.width), height = long(output.full.height);
        const auto x = [&](float u) { return std::lround(double(u) * full.full.width) - full.offset.x + output.offset.x; };
        const auto y = [&](float v) { return std::lround(double(v) * full.full.height) - full.offset.y + output.offset.y; };
        const long left = x(bounds.left), right = x(bounds.right), top = y(bounds.top), bottom = y(bounds.bottom);
        const auto clip = [&](RECT rect) -> RECT {
            return {std::clamp(rect.left, 0L, width), std::clamp(rect.top, 0L, height),
                std::clamp(rect.right, 0L, width), std::clamp(rect.bottom, 0L, height)};
        };
        Border border{clip({left, top, right, bottom})};
        if (flash) {
            constexpr long stroke = 5;
            const auto line = [&](RECT r) {
                const auto clipped = clip(r);
                if (clipped.left < clipped.right && clipped.top < clipped.bottom)
                    border.red[border.red_count++] = clipped;
            };
            if (bounds.left > 0 && left >= 0 && left < width)
                line({left ? left - stroke : left, top, left ? left : left + stroke, bottom});
            if (bounds.right < 1 && right > 0 && right <= width)
                line({right == width ? right - stroke : right, top, right == width ? right : right + stroke, bottom});
            if (bounds.top > 0 && top >= 0 && top < height)
                line({left, top ? top - stroke : top, right, top ? top : top + stroke});
            if (bounds.bottom < 1 && bottom > 0 && bottom <= height)
                line({left, bottom == height ? bottom - stroke : bottom, right, bottom == height ? bottom : bottom + stroke});
        }
        return border;
    }

    struct CopyRegion { RECT source; long x, y; };

    static std::optional<CopyRegion> copy_region(const Input& input) {
        const auto& r = input.sub.imageRect;
        const auto& offset = input.placement.offset;
        RECT target{offset.x, offset.y, offset.x + r.extent.width, offset.y + r.extent.height};
        if (input.border) {
            const auto& retain = input.border->retained;
            target = {std::max(target.left, retain.left), std::max(target.top, retain.top),
                std::min(target.right, retain.right), std::min(target.bottom, retain.bottom)};
        }
        if (target.left >= target.right || target.top >= target.bottom) return {};
        return CopyRegion{{target.left - offset.x + r.offset.x, target.top - offset.y + r.offset.y,
            target.right - offset.x + r.offset.x, target.bottom - offset.y + r.offset.y}, target.left, target.top};
    }

    bool copy11(Output& eye, unsigned index, const Input& in) {
        if (index >= eye.images11.size()) return false;
        auto* target = eye.images11[index].texture;
        auto* source = in.image->texture11.Get();
        if (!source || !target) return false;
        D3D11_TEXTURE2D_DESC desc{};
        source->GetDesc(&desc);
        if (!fits(desc.Width, desc.Height, desc.ArraySize, in.sub)) return false;
        D3D11_RENDER_TARGET_VIEW_DESC view{};
        view.Format = in.format;
        view.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
        if (FAILED(device11->CreateRenderTargetView(target, &view, &rtv))) return false;
        const float black[]{0, 0, 0, 1};
        cheeky::fg::D3D11Bridge::ContextGuard guard(multithread.Get());
        context11->ClearRenderTargetView(rtv.Get(), black);
        if (const auto copy = copy_region(in)) {
            const auto& r = copy->source;
            const D3D11_BOX box{unsigned(r.left), unsigned(r.top), 0, unsigned(r.right), unsigned(r.bottom), 1};
            context11->CopySubresourceRegion(target, 0, copy->x, copy->y, 0,
                source, D3D11CalcSubresource(0, in.sub.imageArrayIndex, desc.MipLevels), &box);
        }
        if (in.border && in.border->red_count) {
            const float red[]{1, 0, 0, 1};
            clear11->ClearView(rtv.Get(), red, in.border->red.data(), in.border->red_count);
        }
        return SUCCEEDED(device11->GetDeviceRemovedReason());
    }

    static bool fits(std::uint64_t width, unsigned height, unsigned slices, const XrSwapchainSubImage& sub) {
        const auto& r = sub.imageRect;
        return r.offset.x >= 0 && r.offset.y >= 0 && r.extent.width > 0 && r.extent.height > 0 &&
            std::uint64_t(r.offset.x) + r.extent.width <= width &&
            std::uint64_t(r.offset.y) + r.extent.height <= height && sub.imageArrayIndex < slices;
    }

    bool copy12(Output& eye, unsigned index, const Input& in, cheeky::fg::Transport& commands) {
        if (index >= eye.images12.size()) return false;
        auto* target = eye.images12[index].texture;
        auto* source = in.image->texture.Get();
        if (!source || !target) return false;
        const auto desc = source->GetDesc();
        if (!fits(desc.Width, desc.Height, desc.DepthOrArraySize, in.sub)) return false;
        if (in.image->ready_fence.Get() != commands.fence.Get() && in.image->ready_fence &&
            FAILED(commands.queue->Wait(in.image->ready_fence.Get(), in.image->ready_value))) return false;
        auto* context = commands.begin();
        if (!context) return false;
        auto& heap = context->bindings.rtv;
        if (!heap) {
            D3D12_DESCRIPTOR_HEAP_DESC create{};
            create.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            create.NumDescriptors = 1;
            if (FAILED(commands.device->CreateDescriptorHeap(&create, IID_PPV_ARGS(&heap)))) {
                context->list->Close();
                return false;
            }
        }
        const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_RENDER_TARGET_VIEW_DESC view{};
        view.Format = in.format;
        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        commands.device->CreateRenderTargetView(target, &view, rtv);
        auto* list = context->list.Get();
        const float black[]{0, 0, 0, 1};
        list->ClearRenderTargetView(rtv, black, 0, nullptr);
        using cheeky::fg::color_transition;
        color_transition(list, target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
        color_transition(list, source, in.image->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION from{}, to{};
        from.pResource = source;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.SubresourceIndex = in.sub.imageArrayIndex * desc.MipLevels;
        to.pResource = target;
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        if (const auto copy = copy_region(in)) {
            const auto& r = copy->source;
            const D3D12_BOX box{unsigned(r.left), unsigned(r.top), 0, unsigned(r.right), unsigned(r.bottom), 1};
            list->CopyTextureRegion(&to, copy->x, copy->y, 0, &from, &box);
        }
        color_transition(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, in.image->state);
        color_transition(list, target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (in.border && in.border->red_count) {
            const float red[]{1, 0, 0, 1};
            list->ClearRenderTargetView(rtv, red, in.border->red_count, in.border->red.data());
        }
        context->images.push_back(in.image);
        context->borrowed.emplace_back(target);
        std::uint64_t ticket{};
        return commands.execute(*context, ticket);
    }

    bool write(const std::array<Input, 2>& inputs, std::array<XrCompositionLayerProjectionView, 2>& views, bool presenter, bool padded) {
        const auto gate = swapchain_gate();
        std::lock_guard lock(mutex);
        const bool own_queue = uses_runtime_queue(presenter);
        const auto wait = own_queue ? runtime_wait_swapchain_image.load() : xr.wait_swapchain_image;
        const auto release = own_queue ? runtime_release_swapchain_image.load() : xr.release_swapchain_image;
        for (unsigned i = 0; i < 2; ++i) {
            auto& eye = output[i];
            const auto& input = inputs[i];
            if (!ensure(eye, input)) return false;
            if (!eye.pending_image) {
                unsigned index{};
                const XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                if (XR_FAILED(xr.acquire_swapchain_image(eye.swapchain, &acquire, &index))) return false;
                eye.pending_image = index;
            }
            XrSwapchainImageWaitInfo wait_info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            // Native D3D11 FG can hold the immediate context while submitting.
            // If the runtime still needs that context, retry on the next frame.
            wait_info.timeout = device11 ? 0 : XR_INFINITE_DURATION;
            const auto waited = wait(eye.swapchain, &wait_info);
            if (waited == XR_TIMEOUT_EXPIRED) return false;
            if (XR_FAILED(waited)) {
                retire(eye);
                return false;
            }
            const auto index = *eye.pending_image;
            const bool copied = device11 ? copy11(eye, index, input) : copy12(eye, index, input, own_queue ? runtime : game);
            const XrSwapchainImageReleaseInfo release_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            if (XR_FAILED(release(eye.swapchain, &release_info))) {
                retire(eye);
                return false;
            }
            eye.pending_image.reset();
            if (!copied) return false;
            views[i].fov = input.placement.fov;
            views[i].subImage = {eye.swapchain, {{0, 0}, eye.size}, 0};
            // A cropped depth image cannot describe the padded color image.
            if (padded && views[i].next && !logged_depth) {
                logged_depth = true;
                log_startup("FOV-CROP fixed stereo: omitting unpadded depth from the padded projection\n");
            }
            if (padded) views[i].next = nullptr;
        }
        if (!logged) {
            logged = true;
            log_startup("FOV-CROP final stereo %dx%d -> %dx%d offsets=%d,%d/%d,%d\n",
                inputs[0].sub.imageRect.extent.width, inputs[0].sub.imageRect.extent.height,
                output[0].size.width, output[0].size.height, inputs[0].placement.offset.x, inputs[0].placement.offset.y,
                inputs[1].placement.offset.x, inputs[1].placement.offset.y);
        }
        if (inputs[0].border && inputs[1].border) {
            const auto left = inputs[0].border->retained;
            const auto right = inputs[1].border->retained;
            if (!EqualRect(&left, &logged_retained[0]) || !EqualRect(&right, &logged_retained[1])) {
                logged_retained = {left, right};
                log_startup("FOV-CROP final retained left=%ld,%ld,%ld,%ld right=%ld,%ld,%ld,%ld\n",
                    left.left, left.top, left.right, left.bottom, right.left, right.top, right.right, right.bottom);
            }
        }
        return true;
    }
};

struct PaddedFrame {
    std::shared_ptr<Padding> padding;
    XrFrameEndInfo frame{};
    XrCompositionLayerProjection projection{};
    std::array<XrCompositionLayerProjectionView, 2> views{};
    std::vector<const XrCompositionLayerBaseHeader*> layers;

    const XrFrameEndInfo* apply(XrSession session, const XrFrameEndInfo* source, std::uint32_t application_layers) {
        if (!source || !source->layers || !application_layers || source->environmentBlendMode != XR_ENVIRONMENT_BLEND_MODE_OPAQUE)
            return source;
        XrSpace view_space{};
        std::array<Padding::Input, 2> inputs{};
        const XrCompositionLayerProjection* scene{};
        bool presenter{};
        bool fixed{};
        Settings preview;
        {
            std::lock_guard lock(state_mutex);
            const auto owner = sessions.find(session);
            if (owner == sessions.end() || !compatible(owner->second) || !owner->second.crop_padding || !needs_pixels(owner->second))
                return source;
            padding = owner->second.crop_padding;
            view_space = owner->second.view_space;
            fixed = owner->second.crop_fixed;
            preview = owner->second.crop_overlay.preview;
            const auto selected = cheeky::openxr::select_projection(source, [session](XrSwapchain chain) {
                const auto tracked = swapchains.find(chain);
                return tracked != swapchains.end() && tracked->second.session == session &&
                    tracked->second.create_info.width == 4 && tracked->second.create_info.height == 4;
            });
            if (!selected.projection || selected.ambiguous) return source;
            scene = selected.projection;
            for (unsigned eye = 0; eye < views.size(); ++eye) {
                const auto& sub = scene->views[eye].subImage;
                const auto tracked = swapchains.find(sub.swapchain);
                if (tracked == swapchains.end() || tracked->second.session != session) continue;
                tracked->second.crop_capture = true;
                presenter |= tracked->second.crop_presenter;
                inputs[eye].image = tracked->second.crop_copy;
                inputs[eye].sub = sub;
                inputs[eye].format = static_cast<DXGI_FORMAT>(tracked->second.create_info.format);
            }
        }
        std::array<XrView, 2> optics{};
        const bool flash = preview.preview && source->displayTime % 1'000'000'000 < 330'000'000;
        bool ready = inputs[0].image && inputs[1].image && locate_optics(session, view_space, padding->xr, source->displayTime, optics, false);
        if (ready) for (unsigned eye = 0; eye < views.size(); ++eye) {
            views[eye] = scene->views[eye];
            const auto* extension = static_cast<const XrBaseInStructure*>(views[eye].next);
            const auto region = placement(optics[eye].fov, views[eye].fov, inputs[eye].sub.imageRect.extent);
            if (!region || (fixed && extension && (extension->type != XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR || extension->next))) {
                ready = false;
                break;
            }
            inputs[eye].placement = fixed ? *region : Placement{views[eye].fov, inputs[eye].sub.imageRect.extent, {0, 0}};
            if (preview.preview)
                inputs[eye].border = Padding::border_for(bounds(preview, eye), *region, inputs[eye].placement, flash);
        }
        if (ready) ready = padding->write(inputs, views, presenter, fixed);
        if (!ready) {
            if (padding->failures++ < 4)
                log_startup("FOV-CROP final eye copy unavailable. Submitting the original projection.\n");
            return source;
        }
        projection = *scene;
        projection.views = views.data();
        layers.reserve(source->layerCount);
        for (unsigned i = 0; i < source->layerCount; ++i) {
            if (source->layers[i] != reinterpret_cast<const XrCompositionLayerBaseHeader*>(scene))
                layers.push_back(source->layers[i]);
            else layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection));
        }
        frame = *source;
        frame.layerCount = unsigned(layers.size());
        frame.layers = layers.data();
        return &frame;
    }
};

// Included with the layer session and swapchain state in scope.
std::filesystem::path quad_publication_profile() {
    const auto executable = cheeky::layer_host::module_path(nullptr);
    const auto folder = cheeky::layer_host::config_directory(executable);
    return folder.empty() ? folder : folder / L"CheekyFoveatedDLSS.ini";
}

bool quad_publication_requested() noexcept {
    try {
        const auto path = quad_publication_profile();
        if (path.empty()) return cheeky::quad_publication::enabled_by_default;
        wchar_t value[8]{};
        const auto* fallback = cheeky::quad_publication::enabled_by_default ? L"1" : L"0";
        GetPrivateProfileStringW(L"CheekyFoveatedDLSS", L"QuadPublication", fallback, value, unsigned(std::size(value)), path.c_str());
        return std::wcscmp(value, L"1") == 0 || _wcsicmp(value, L"true") == 0;
    } catch (...) { return false; }
}

unsigned quad_publication_wide_percent() noexcept {
    constexpr unsigned default_percent = 50;
    try {
        const auto path = quad_publication_profile();
        if (path.empty()) return default_percent;
        const auto percent = GetPrivateProfileIntW(L"CheekyFoveatedDLSS", L"FgPeripheralPercent", default_percent, path.c_str());
        return percent == 25 || percent == 50 || percent == 75 ? percent : 100u;
    } catch (...) { return default_percent; }
}

bool runtime_offers_quad_output(XrInstance instance, const Dispatch& d, XrSystemId system) {
    if (!d.locate_views || !d.enumerate_view_configurations || !d.enumerate_view_configuration_views) return false;
    uint32_t count{};
    if (XR_FAILED(d.enumerate_view_configurations(instance, system, 0, &count, nullptr)) || !count) return false;
    std::vector<XrViewConfigurationType> configurations(count);
    if (XR_FAILED(d.enumerate_view_configurations(instance, system, count, &count, configurations.data())) ||
        count > configurations.size()) return false;
    return std::find(configurations.begin(), configurations.begin() + count, cheeky::quad_capture::configuration) !=
        configurations.begin() + count;
}

bool prepare_quad_output_layout(XrInstance instance, const Dispatch& d, const SessionState& state,
                                cheeky::quad_publication::Output& output) {
    if (!d.locate_views || !d.enumerate_view_configuration_views) return false;
    for (auto& view : output.sizes) view.type = XR_TYPE_VIEW_CONFIGURATION_VIEW;
    uint32_t count{};
    if (XR_FAILED(d.enumerate_view_configuration_views(instance, state.system_id, cheeky::quad_capture::configuration,
        unsigned(output.sizes.size()), &count, output.sizes.data())) || count != output.sizes.size()) return false;
    for (unsigned i = 0; i < output.sizes.size(); ++i) {
        const auto& view = output.sizes[i];
        if (!view.maxImageRectWidth || !view.maxImageRectHeight) return false;
        log_startup("QUAD-OUTPUT view=%u recommended=%ux%u maximum=%ux%u\n", i,
            view.recommendedImageRectWidth, view.recommendedImageRectHeight, view.maxImageRectWidth, view.maxImageRectHeight);
    }
    output.xr_session = state.session;
    output.locate = d.locate_views;
    output.log = log_startup;
    return true;
}

std::shared_ptr<cheeky::quad_publication::Output11> prepare_quad_output11(
    XrInstance instance, const Dispatch& d, const SessionState& state, unsigned wide_percent) {
    using namespace cheeky::quad_publication;
    auto output = std::make_shared<Output11>(wide_percent);
    if (!prepare_quad_output_layout(instance, d, state, *output)) return {};
    output->session = state.session;
    output->device = static_cast<ID3D11Device*>(state.graphics_device);
    if (const auto owner = instances.find(instance); owner != instances.end())
        output->hold_runtime_context = runtime_needs_context11(owner->second.runtime_name);
    output->create = d.create_swapchain; output->destroy = d.destroy_swapchain;
    output->enumerate_images = d.enumerate_swapchain_images;
    output->acquire = d.acquire_swapchain_image; output->wait = d.wait_swapchain_image; output->release = d.release_swapchain_image;
    return output->initialize() ? output : nullptr;
}

std::shared_ptr<cheeky::quad_publication::Output12> prepare_quad_output12(
    XrInstance instance, const Dispatch& d, const SessionState& state, unsigned wide_percent) {
    auto output = std::make_shared<cheeky::quad_publication::Output12>(wide_percent);
    if (!prepare_quad_output_layout(instance, d, state, *output)) return {};
    output->create = d.create_swapchain;
    output->destroy = d.destroy_swapchain;
    output->enumerate = d.enumerate_swapchain_images;
    output->acquire = d.acquire_swapchain_image;
    output->wait = d.wait_swapchain_image;
    output->release = d.release_swapchain_image;
    auto* game_queue = static_cast<ID3D12CommandQueue*>(state.graphics_queue);
    auto* runtime_queue = state.runtime_order ? state.runtime_order->runtime.Get() : game_queue;
    if (state.runtime_order) {
        output->wait = runtime_wait_swapchain_image.load();
        output->release = runtime_release_swapchain_image.load();
    }
    if (!output->initialize(static_cast<ID3D12Device*>(state.graphics_device), game_queue, runtime_queue)) return {};
    log_startup("QUAD-OUTPUT DX12 queue=%s\n", state.runtime_order ? "dedicated-runtime" : "shared-game");
    return output;
}

Microsoft::WRL::ComPtr<IDXGIAdapter3> quad_output_adapter12(ID3D12Device* device) {
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
    if (device && SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter));
    return adapter;
}
cheeky::fg::Image copy_for_quad_output11(ID3D11Texture2D* source, DXGI_FORMAT format, cheeky::fg::Image previous) {
    using namespace cheeky::quad_publication;
    D3D11_TEXTURE2D_DESC desc{};
    source->GetDesc(&desc);
    const auto typed = cheeky::fg::capture_format(desc.Format, format);
    if (typed == DXGI_FORMAT_UNKNOWN || desc.SampleDesc.Count != 1) return {};
    ComPtr<ID3D11Device> device;
    source->GetDevice(&device);
    desc.Format = typed;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = desc.MiscFlags = 0;
    D3D11_TEXTURE2D_DESC old{};
    if (previous) previous->texture11->GetDesc(&old);
    // The previously released frame may still be borrowed by the presenter.
    if (!previous || previous.use_count() != 1 || old.Format != desc.Format || old.Width != desc.Width ||
        old.Height != desc.Height || old.ArraySize != desc.ArraySize || old.MipLevels != desc.MipLevels) {
        previous = std::make_shared<cheeky::fg::TransportImage>();
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &previous->texture11))) return {};
    }
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Multithread> multithread;
    device->GetImmediateContext(&context);
    if (FAILED(context.As(&multithread))) return {};
    std::lock_guard gate(cheeky::quad_capture::d3d11_dispatch_mutex);
    cheeky::fg::D3D11Bridge::ContextGuard guard(multithread.Get());
    context->CopyResource(previous->texture11.Get(), source);
    return previous;
}

extern "C" __declspec(dllexport) uint32_t __cdecl CheekyQuad_GetPublicationV1(CheekyQuadPublicationV1* output) noexcept {
    if (!output || output->version != 1 || output->size != sizeof(*output)) return 0;
    std::lock_guard lock(state_mutex);
    const SessionState* current{};
    for (const auto& [handle, owner] : sessions)
        if (owner.running && owner.quad_output && owner.quad_published.version &&
            (!current || owner.generation > current->generation)) current = &owner;
    if (!current) return 0;
    *output = current->quad_published;
    return 1;
}

void report_publication(XrSession session, const XrCompositionLayerProjection& submitted) {
    using namespace cheeky::quad_publication;
    ComPtr<IDXGIAdapter3> adapter;
    unsigned sample{}, mode{};
    std::uint64_t game_color{}, output_color{}, generated{};
    {
        std::lock_guard lock(state_mutex);
        const auto found = sessions.find(session);
        if (found == sessions.end()) return;
        auto& owner = found->second;
        if (owner.running && owner.quad_output && submitted.viewCount == 4 && submitted.views) {
            CheekyQuadPublicationV1 publication{1, sizeof(CheekyQuadPublicationV1)};
            for (unsigned i = 0; i < 4; ++i) {
                const auto& extent = submitted.views[i].subImage.imageRect.extent;
                if (extent.width <= 0 || extent.height <= 0) return;
                publication.width[i] = unsigned(extent.width);
                publication.height[i] = unsigned(extent.height);
            }
            owner.quad_published = publication;
        }
        if (!owner.vram_adapter) return;
        const auto fg = std::dynamic_pointer_cast<cheeky::fg::BufferedPresenter>(owner.fg);
        const bool nr_only = fg && fg->native_nr_only;
        const bool fg_enabled = owner.fg_requested && owner.fg && !nr_only && !(fg && fg->native_quad_buffered);
        mode = (owner.quad_output ? 2u : 0u) | (nr_only ? 4u : 0u) | (fg_enabled ? 1u : 0u);
        if (owner.vram_mode != mode) { owner.vram_mode = mode; owner.vram_frames = 0; }
        sample = ++owner.vram_frames;
        if (sample != 1 && sample != 120 && sample % 300 != 0) return;
        adapter = owner.vram_adapter;
        if (owner.quad_output) output_color = owner.quad_output->estimated_bytes.load();
        if (fg) {
            if (!owner.quad_output) output_color = fg->scene_color_bytes11.load();
            std::lock_guard fg_lock(fg->mx);
            generated = fg->generated_count;
        }
        for (const auto& [handle, chain] : swapchains) if (chain.session == session &&
            (chain.create_info.usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT)) {
            const auto& d = chain.create_info;
            game_color += color_bytes(static_cast<DXGI_FORMAT>(d.format), d.width, d.height,
                unsigned(chain.calibration_images.size()), d.arraySize) * d.sampleCount;
        }
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
    const auto result = adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory);
    log_startup("QUAD-VRAM publication=%s fg=%s sample=%u submitted_views=%u generated_total=%llu game_color_base_bytes=%llu "
        "private_output_color_base_bytes=%llu local_usage_bytes=%llu local_budget_bytes=%llu query=0x%08x nr_only=%u\n",
        mode & 2 ? "quad" : "stereo", mode & 1 ? "on" : "off", sample, submitted.viewCount,
        generated, game_color, output_color, memory.CurrentUsage, memory.Budget, unsigned(result), unsigned(bool(mode & 4)));
}

XrResult end_frame_with_publication(XrSession session, const XrFrameEndInfo* info, PFN_xrEndFrame next,
    std::uint32_t application_layers) {
    using namespace cheeky::quad_publication;
    if (!info || (info->layerCount && !info->layers)) return next(session, info);
    std::shared_ptr<Output> output;
    bool log_vram{};
    {
        std::lock_guard lock(state_mutex);
        if (const auto found = sessions.find(session); found != sessions.end()) {
            output = found->second.quad_output;
            log_vram = bool(found->second.vram_adapter);
        }
    }
    headset_crop::PaddedFrame padded;
    headset_crop::Frame crop;
    const auto crop_submission = [&](const XrFrameEndInfo* frame) {
        const auto* prepared = padded.apply(session, frame, application_layers);
        return crop.apply(session, prepared, application_layers);
    };
    if (!output && !log_vram) return next(session, crop_submission(info));
    const auto output11 = std::dynamic_pointer_cast<Output11>(output);
    const auto output12 = std::dynamic_pointer_cast<Output12>(output);
    auto frame = *info;
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    // Keep view array addresses stable for the duration of xrEndFrame.
    struct Projection {
        XrCompositionLayerProjection layer;
        Views views;
    };
    std::vector<Projection> replacements;
    const XrCompositionLayerProjection* stereo_scene{};
    if (output) {
        layers.reserve(info->layerCount);
        replacements.reserve(1);
        std::lock_guard lock(state_mutex);
        stereo_scene = cheeky::openxr::select_projection(info, [session](XrSwapchain chain) {
            const auto tracked = swapchains.find(chain);
            return tracked != swapchains.end() && tracked->second.session == session &&
                tracked->second.create_info.width == 4 && tracked->second.create_info.height == 4;
        }).projection;
    }
    const XrCompositionLayerProjection* submitted{};
    for (unsigned i = 0; i < info->layerCount; ++i) {
        const auto* layer = info->layers[i];
        if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            const auto& projection = *reinterpret_cast<const XrCompositionLayerProjection*>(layer);
            if (output && projection.viewCount != 4) {
                if (&projection != stereo_scene) continue;
                EyeInputs inputs{};
                std::array<cheeky::fg::Image, 2> copies;
                Output12::Subimages subimages{};
                {
                    std::lock_guard lock(state_mutex);
                    for (unsigned eye = 0; eye < 2; ++eye) {
                        const auto& sub = projection.views[eye].subImage;
                        const auto found = swapchains.find(sub.swapchain);
                        if (found == swapchains.end() || found->second.session != session) break;
                        copies[eye] = found->second.publication_copy;
                        inputs[eye].image = subimages[eye] = sub;
                        inputs[eye].format = static_cast<DXGI_FORMAT>(found->second.create_info.format);
                        if (copies[eye]) inputs[eye].texture11 = copies[eye]->texture11.Get();
                    }
                }
                // One stereo scene can use the shared quad output chains in a frame.
                if (copies[0] && copies[1]) {
                    auto& out = replacements.emplace_back();
                    const bool wrote = output11 ?
                        output11->write(inputs, projection.views, projection.space, info->displayTime, out.views) :
                        output12 && output12->write(copies, subimages, projection.views, projection.space, info->displayTime, out.views);
                    if (wrote) {
                        out.layer = projection;
                        out.layer.views = out.views.data();
                        out.layer.viewCount = unsigned(out.views.size());
                        layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&out.layer));
                        submitted = &out.layer;
                        continue;
                    }
                }
                static std::atomic<unsigned> drops{};
                const auto dropped = ++drops;
                if (dropped <= 8 || dropped % 300 == 0)
                    log_startup("QUAD-OUTPUT skipped stereo projection layer=%u captured_left=%u captured_right=%u count=%u\n",
                        i, unsigned(bool(copies[0])), unsigned(bool(copies[1])), dropped);
                continue;
            }
            submitted = &projection;
        }
        if (output) layers.push_back(layer);
    }
    if (output) { frame.layerCount = unsigned(layers.size()); frame.layers = layers.data(); }
    XrResult result{};
    if (output11) {
        std::lock_guard gate(cheeky::quad_capture::d3d11_dispatch_mutex);
        std::optional<cheeky::fg::D3D11Bridge::ContextGuard> guard;
        if (output11->hold_runtime_context) guard.emplace(output11->multithread.Get());
        result = next(session, &frame);
    } else result = next(session, output ? &frame : crop_submission(info));
    if (XR_SUCCEEDED(result) && submitted && submitted->viewCount) report_publication(session, *submitted);
    return result;
}

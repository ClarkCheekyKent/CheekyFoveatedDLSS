// The performance overlay in the headset: times the game's frames, has a worker
// draw the card twice a second, and submits it as one quad. Included after the
// menu's swapchain helpers. With the overlay off, only a settings check runs.
namespace performance_overlay {
constexpr ULONGLONG options_every = 250, redraw_every = 500;
struct Shared {
    std::mutex mutex;
    std::vector<float> frames; // Up to 600 recent frame times, oldest first.
    cheeky::performance_card::Image image;
    std::uint64_t serial{};    // Of the image; 0: none yet.
    PerformanceOverlayMode image_mode{};
    bool bgra{}, srgb{true};   // What the session's swapchain takes.
    std::atomic<std::uint32_t> mode{};
    std::atomic<std::int64_t> period_ns{};
    std::atomic<bool> working{};
};
// Never destroyed: the worker may outlive the layer's other statics.
Shared& shared() { static auto* const state = new Shared; return *state; }

DWORD WINAPI work(void* module) {
    auto& s = shared();
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    try {
        cheeky::performance_card::Painter painter(static_cast<HMODULE>(module));
        while (s.mode.load()) {
            const auto mode = static_cast<PerformanceOverlayMode>(s.mode.load());
            std::vector<float> frames;
            bool bgra{}, srgb{};
            { std::lock_guard lock(s.mutex); frames = s.frames; bgra = s.bgra; srgb = s.srgb; }
            auto numbers = cheeky::performance_card::summarize(frames, s.period_ns.load() / 1e6);
            CheekyFgCadence cadence;
            if (CheekyFG_GetCadenceV1(&cadence) && cadence.valid) numbers.headset_fps = cadence.unique_fps;
            if (const auto runtime = GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll"))
                if (const auto load = reinterpret_cast<CheekyPerformanceOverlayLoadFn>(GetProcAddress(runtime, "CheekyPerformanceOverlay_GetLoadV1"))) load(&numbers.load);
            if (const auto runtime = GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll"))
                if (const auto run = reinterpret_cast<CheekyNrRunStateFn>(GetProcAddress(runtime, "CheekyNR_GetRunStateV1"))) numbers.dlss5 = static_cast<Dlss5RunState>(run());
            cheeky::performance_card::Image image;
            if (!painter.paint(numbers, mode, image)) break;
            cheeky::performance_card::to_swapchain(image, bgra, srgb);
            {
                std::lock_guard lock(s.mutex);
                s.image = std::move(image); s.image_mode = mode; ++s.serial;
            }
            for (ULONGLONG waited{}; waited < redraw_every && s.mode.load() == static_cast<std::uint32_t>(mode); waited += 50) Sleep(50);
        }
    } catch (...) {}
    if (com) CoUninitialize();
    s.working = false;
    FreeLibraryAndExitThread(static_cast<HMODULE>(module), 0);
}
void start_worker() {
    auto& s = shared();
    if (s.working.exchange(true)) return;
    HMODULE self{};
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&work), &self)) {
        if (const auto thread = CreateThread(nullptr, 0, &work, self, 0, nullptr)) {
            SetThreadPriority(thread, THREAD_PRIORITY_BELOW_NORMAL);
            CloseHandle(thread);
            return;
        }
        FreeLibrary(self);
    }
    s.working = false;
}

// A swapchain of the card's size, with one upload buffer per image on D3D12.
bool create_chain(SessionState& state, const Dispatch& d, SessionState::Menu& chain, std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& uploads, UINT width, UINT height) {
    if (chain.swapchain) return true;
    std::uint32_t count{};
    if (!d.enumerate_swapchain_formats || !d.create_swapchain || !d.enumerate_swapchain_images ||
        XR_FAILED(d.enumerate_swapchain_formats(state.session, 0, &count, nullptr)) || !count || count > 1024) return false;
    std::vector<std::int64_t> formats(count);
    if (XR_FAILED(d.enumerate_swapchain_formats(state.session, count, &count, formats.data()))) return false;
    std::int64_t format{};
    for (const auto wanted : {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM})
        if (!format && std::find(formats.begin(), formats.end(), static_cast<std::int64_t>(wanted)) != formats.end()) format = wanted;
    if (!format) return false;
    XrSwapchainCreateInfo create{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    create.usageFlags = cheeky::xr_menu::swapchain_usage; create.format = format; create.width = width; create.height = height;
    create.sampleCount = create.faceCount = create.arraySize = create.mipCount = 1;
    if (XR_FAILED(d.create_swapchain(state.session, &create, &chain.swapchain))) { chain.swapchain = XR_NULL_HANDLE; return false; }
    chain.width = width; chain.height = height; chain.format = chain.target_format = static_cast<std::uint32_t>(format);
    const auto images = [&](auto& list, XrStructureType type) {
        std::uint32_t total{};
        if (XR_FAILED(d.enumerate_swapchain_images(chain.swapchain, 0, &total, nullptr)) || !total || total > 16) return false;
        list.resize(total);
        for (auto& image : list) image.type = type;
        return XR_SUCCEEDED(d.enumerate_swapchain_images(chain.swapchain, total, &total, reinterpret_cast<XrSwapchainImageBaseHeader*>(list.data())));
    };
    if (state.graphics_api == 11) { if (images(chain.images11, XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR)) return true; destroy_menu(chain, d); return false; }
    auto* const device = static_cast<ID3D12Device*>(state.graphics_device);
    const auto prepare = [&] {
        if (!device || !images(chain.images12, XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR)) return false;
        chain.allocators.resize(chain.images12.size()); chain.fence_values.resize(chain.images12.size()); uploads.assign(chain.images12.size(), {});
        for (auto& allocator : chain.allocators) if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))) return false;
        D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buffer{}; buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; buffer.Width = std::uint64_t((width * 4 + 255) & ~255U) * height;
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1; buffer.SampleDesc.Count = 1; buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        for (auto& upload : uploads) if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)))) return false;
        return SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, chain.allocators[0].Get(), nullptr, IID_PPV_ARGS(&chain.command_list))) &&
            SUCCEEDED(chain.command_list->Close()) && SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&chain.fence)));
    };
    if (prepare()) return true;
    destroy_menu(chain, d);
    return false;
}

enum class Upload { done, later, failed };
// Into the chain that is not being shown; they trade places once it is released.
Upload upload(SessionState& state, const Dispatch& d, SessionState::Menu& chain, const std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>>& uploads,
    const cheeky::performance_card::Image& image) {
    const auto available = poll_menu_image(chain, d);
    if (available == XR_TIMEOUT_EXPIRED) return Upload::later;
    if (available != XR_SUCCESS) return Upload::failed;
    const auto index = chain.acquired_index;
    const UINT row = image.width * 4;
    bool copied{};
    if (state.graphics_api == 11 && index < chain.images11.size() && state.graphics_device) {
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
        static_cast<ID3D11Device*>(state.graphics_device)->GetImmediateContext(&context);
        context->UpdateSubresource(chain.images11[index].texture, 0, nullptr, image.pixels.data(), row, 0);
        copied = true;
    } else if (state.graphics_api == 12 && index < chain.images12.size() && state.graphics_queue) {
        // The image can be free again before our last copy into it has finished.
        if (chain.fence->GetCompletedValue() < chain.fence_values[index]) return Upload::later;
        const UINT pitch = (row + 255) & ~255U;
        void* memory{};
        const D3D12_RANGE none{0, 0};
        auto* const list = chain.command_list.Get();
        if (SUCCEEDED(uploads[index]->Map(0, &none, &memory)) && SUCCEEDED(chain.allocators[index]->Reset()) && SUCCEEDED(list->Reset(chain.allocators[index].Get(), nullptr))) {
            for (UINT y = 0; y < image.height; ++y) std::memcpy(static_cast<BYTE*>(memory) + std::size_t(pitch) * y, image.pixels.data() + std::size_t(image.width) * y, row);
            uploads[index]->Unmap(0, nullptr);
            auto* const texture = chain.images12[index].texture;
            D3D12_TEXTURE_COPY_LOCATION source{}, target{};
            source.pResource = uploads[index].Get(); source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            source.PlacedFootprint.Footprint = {static_cast<DXGI_FORMAT>(chain.target_format), image.width, image.height, 1, pitch};
            target.pResource = texture; target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cheeky::fg::color_transition(list, texture, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyTextureRegion(&target, 0, 0, 0, &source, nullptr);
            cheeky::fg::color_transition(list, texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (SUCCEEDED(list->Close())) {
                auto* const queue = static_cast<ID3D12CommandQueue*>(state.graphics_queue);
                ID3D12CommandList* lists[]{list};
                queue->ExecuteCommandLists(1, lists);
                copied = SUCCEEDED(queue->Signal(chain.fence.Get(), chain.fence_value + 1));
                if (copied) chain.fence_values[index] = ++chain.fence_value;
            }
        }
    }
    return XR_SUCCEEDED(release_menu_image(chain, d)) && copied ? Upload::done : Upload::failed;
}

// Straight ahead is where the headset was last recentered, so turning the card
// on from the desktop with the headset on the desk still puts it in place.
XrCompositionLayerQuad place(const SessionState& state, const SessionState::Menu& chain, const CheekyPerformanceOverlayOptionsV1& options) {
    constexpr float distance = 1.5F, radians = 3.14159265F / 180;
    const auto limit = [](float v, float low, float high, float fallback) { return std::isfinite(v) ? std::clamp(v, low, high) : fallback; };
    // The compact card keeps the full one's letter size.
    const float degrees = limit(options.degrees, performance_overlay_min_size, performance_overlay_max_size, 22) *
        chain.width / cheeky::performance_card::card_size(PerformanceOverlayMode::full).cx;
    const float yaw = -limit(options.side, -performance_overlay_max_side, performance_overlay_max_side, 0) * radians,
        pitch = limit(options.height, -performance_overlay_max_height, performance_overlay_max_height, 0) * radians;
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quad.space = state.calibration_local_space;
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.subImage = {chain.swapchain, {{0, 0}, {static_cast<std::int32_t>(chain.width), static_cast<std::int32_t>(chain.height)}}, 0};
    const float sy = std::sin(yaw / 2), cy = std::cos(yaw / 2), sp = std::sin(pitch / 2), cp = std::cos(pitch / 2);
    quad.pose.orientation = {cy * sp, sy * cp, -sy * sp, cy * cp}; // Turned, then tilted towards the eyes.
    quad.pose.position = rotate_menu_vector(quad.pose.orientation, {0, 0, -distance});
    quad.size.width = 2 * distance * std::tan(degrees * radians / 2);
    quad.size.height = quad.size.width * chain.height / chain.width;
    return quad;
}

void publish(XrSession session, const XrCompositionLayerQuad* quad, std::uint32_t max_layers = 0) {
    std::lock_guard lock(published_menu_mutex);
    const auto found = published_menus.find(session);
    if (found == published_menus.end()) return;
    found->second.card_visible = quad != nullptr;
    if (quad) { found->second.card_layer = *quad; found->second.card_max_layers = max_layers; }
}
void hide(SessionState& state, const Dispatch& d) {
    publish(state.session, nullptr);
    auto& card = state.performance_card;
    destroy_menu(card.next, d); destroy_menu(card.shown, d);
    card.next_uploads.clear(); card.shown_uploads.clear();
    card.serial = 0;
}

// Once per game frame, with the menu lock held. True with `quad` ready to submit.
bool update(SessionState& state, const Dispatch& d, XrCompositionLayerQuad& quad) {
    auto& s = shared();
    auto& card = state.performance_card;
    const auto now = GetTickCount64();
    if (now >= card.next_options) {
        card.next_options = now + options_every;
        CheekyPerformanceOverlayOptionsV1 options;
        const auto runtime = GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll");
        const auto query = runtime ? reinterpret_cast<CheekyPerformanceOverlayOptionsFn>(GetProcAddress(runtime, "CheekyPerformanceOverlay_GetOptionsV1")) : nullptr;
        if (!query || !query(&options) || options.mode > static_cast<std::uint32_t>(PerformanceOverlayMode::full)) options = {};
        if (!options.mode) card.failed = false; // Turning it on again tries again.
        card.options = options;
    }
    LARGE_INTEGER counter{}, frequency{};
    QueryPerformanceCounter(&counter); QueryPerformanceFrequency(&frequency);
    const double ms = card.last_frame ? (counter.QuadPart - card.last_frame) * 1000.0 / frequency.QuadPart : 0;
    card.last_frame = counter.QuadPart;
    const auto mode = static_cast<PerformanceOverlayMode>(card.options.mode);
    const bool usable = mode != PerformanceOverlayMode::off && !card.failed && state.running && state.calibration_local_space &&
        (state.graphics_api == 11 || state.graphics_api == 12);
    s.mode = usable ? card.options.mode : 0;
    if (!usable) {
        if (card.serial || card.next.swapchain) {
            hide(state, d);
            std::lock_guard lock(s.mutex);
            s.frames.clear(); s.serial = 0;
        }
        return false;
    }
    cheeky::performance_card::Image image;
    {
        std::lock_guard lock(s.mutex);
        if (ms > 0 && ms < 1000) { // Not a loading pause.
            if (s.frames.size() >= 600) s.frames.erase(s.frames.begin(), s.frames.begin() + 100);
            s.frames.push_back(static_cast<float>(ms));
        }
        if (s.serial && s.serial != card.serial && s.image_mode == mode) image = s.image;
    }
    start_worker();
    const auto size = cheeky::performance_card::card_size(mode);
    if (card.next.swapchain && card.next.width != static_cast<UINT>(size.cx)) { hide(state, d); return false; }
    if (!create_chain(state, d, card.next, card.next_uploads, size.cx, size.cy) || !create_chain(state, d, card.shown, card.shown_uploads, size.cx, size.cy)) {
        report_menu_diagnostic("Performance overlay: the runtime has no swapchain for it");
        hide(state, d); card.failed = true;
        return false;
    }
    const bool bgra = card.next.format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || card.next.format == DXGI_FORMAT_B8G8R8A8_UNORM,
        srgb = card.next.format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || card.next.format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (!card.serial) {
        // The first picture may have been drawn for another format: take the next.
        std::lock_guard lock(s.mutex);
        if (s.bgra != bgra || s.srgb != srgb) { s.bgra = bgra; s.srgb = srgb; s.serial = 0; return false; }
    }
    if (!image.pixels.empty()) {
        const auto result = upload(state, d, card.next, card.next_uploads, image);
        if (result == Upload::failed) {
            report_menu_diagnostic("Performance overlay: could not update its image");
            hide(state, d); card.failed = true;
            return false;
        }
        if (result == Upload::done) {
            std::swap(card.next, card.shown); std::swap(card.next_uploads, card.shown_uploads);
            std::lock_guard lock(s.mutex);
            card.serial = std::max<std::uint64_t>(s.serial, 1);
        }
    }
    if (!card.serial) return false;
    quad = place(state, card.shown, card.options);
    return true;
}

// Adds the card under everything the layer itself adds later. A presenter
// submits the headset's frames itself, so it gets the card published instead.
struct Frame {
    XrFrameEndInfo info{};
    XrCompositionLayerQuad quad{};
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    const XrFrameEndInfo* apply(const XrFrameEndInfo* source, SessionState& state, const Dispatch& d, bool presenter) {
        const bool shown = update(state, d, quad);
        publish(state.session, shown && presenter ? &quad : nullptr, state.max_layers);
        if (!source || !shown || presenter || (source->layerCount && !source->layers) || source->layerCount + 1 > state.max_layers) return source;
        if (source->layerCount) layers.assign(source->layers, source->layers + source->layerCount);
        layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad));
        info = *source; info.layerCount = static_cast<std::uint32_t>(layers.size()); info.layers = layers.data();
        return &info;
    }
};
}

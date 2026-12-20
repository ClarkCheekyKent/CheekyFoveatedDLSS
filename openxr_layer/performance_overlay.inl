// The performance overlay in the headset: times the game's frames, has a worker
// draw the card twice a second, and submits it as one quad. Included after the
// menu's swapchain helpers. With the overlay off, only a settings check runs,
// unless a companion shows the numbers on the desktop.
namespace performance_overlay {
constexpr ULONGLONG options_every = 250, redraw_every = 500;
struct Shared {
    std::mutex mutex;
    std::vector<float> frames; // Up to 600 recent frame times, oldest first.
    cheeky::performance_card::ViewResolutions views;
    cheeky::performance_card::Image image;
    std::uint64_t serial{};    // Of the image; 0: none yet.
    PerformanceOverlayMode image_mode{};
    bool bgra{}, srgb{true};   // What the session's swapchain takes.
    std::atomic<std::uint32_t> mode{};
    std::atomic<std::int64_t> period_ns{};
    std::atomic<bool> working{}, quad_views{}, watched{};
    std::uint64_t frame_count{}; // Game frames since the overlay came on.
    // CPU cycles of the threads that call xrWaitFrame, xrBeginFrame and
    // xrEndFrame, since the last picture.
    struct ThreadCost { DWORD id{}; ULONG64 last{}, cycles{}; unsigned frames{}; };
    std::array<ThreadCost, 3> threads{};
};
// Never destroyed: the worker may outlive the layer's other statics.
Shared& shared() { static auto* const state = new Shared; return *state; }

cheeky::performance_card::ViewResolutions submitted_resolutions(const XrFrameEndInfo* frame) {
    if (!frame || !frame->layers) return {};
    for (std::uint32_t i = 0; i < frame->layerCount; ++i) {
        const auto* layer = frame->layers[i];
        if (!layer || layer->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        const auto& projection = *reinterpret_cast<const XrCompositionLayerProjection*>(layer);
        if (!projection.views || (projection.viewCount != 2 && projection.viewCount != 4)) continue;
        cheeky::performance_card::ViewResolutions views{};
        for (std::uint32_t eye = 0; eye < projection.viewCount; ++eye) {
            const auto size = projection.views[eye].subImage.imageRect.extent;
            if (size.width <= 0 || size.height <= 0) break;
            views[eye] = {size.width, size.height};
        }
        if (views[projection.viewCount - 1].width) return views;
    }
    return {};
}

// At the start of each of the game's frame calls, on the game's own thread: what
// that thread has worked since its last such call, without any waiting.
void frame_call(std::size_t call) noexcept {
    auto& s = shared();
    if (s.mode.load(std::memory_order_relaxed) < static_cast<std::uint32_t>(PerformanceOverlayMode::detailed) && !s.watched.load(std::memory_order_relaxed)) return;
    ULONG64 now{};
    if (!QueryThreadCycleTime(GetCurrentThread(), &now)) return;
    std::lock_guard lock(s.mutex);
    auto& cost = s.threads[call];
    const auto id = GetCurrentThreadId();
    if (cost.id == id && now >= cost.last) { cost.cycles += now - cost.last; ++cost.frames; }
    cost.id = id; cost.last = now;
}
// The busiest of those threads per frame, in ms.
double cpu_time(const std::array<Shared::ThreadCost, 3>& threads, double cycles_per_ms) noexcept {
    double most{};
    for (const auto& t : threads) if (t.frames && cycles_per_ms > 0) most = std::max(most, t.cycles / double(t.frames) / cycles_per_ms);
    return most;
}

// What is left for the game's own rendering, in ms per game frame. An estimate:
// the time its GPU engines worked, without the parts measured apart. Optical
// flow has an engine of its own. Parts on a second queue come with copies that
// nobody times, so the game's main engine alone is the upper limit.
double render_time(const CheekyPerformanceOverlayLoadV1& load, double frame_ms, const std::vector<cheeky::performance_card::Pass>& parts) noexcept {
    if (!load.gpu_valid || load.gpu_game_3d <= 0) return 0;
    double all = (load.gpu_game_3d + load.gpu_game_graphics) * frame_ms / 100;
    for (const auto& part : parts) all -= part.total - part.flow;
    return std::clamp(all, 0., load.gpu_game_3d * frame_ms / 100);
}

// The parts in use and their GPU time per game frame. `calls` and `frames`:
// DLSS-SR calls and game frames since the last picture.
std::vector<cheeky::performance_card::Pass> passes(const CheekyPerformanceOverlayLoadV1& load, double calls, double frames, bool quad,
    bool frame_gen, const CheekyFgPerformance& fg, const CheekyFgBatchTimingsV2& batch, bool dlss5, double layer_nr_ms, bool layer_nr_foveated) {
    std::vector<cheeky::performance_card::Pass> out;
    // Once per eye, once for both, or once per eye and zoom level.
    const double per_frame = frames > 0 ? std::round(2 * calls / frames) / 2 : 0;
    if (per_frame > 0) {
        cheeky::performance_card::Pass pass{L"DLSS-SR"};
        const bool wide = quad && per_frame >= 4; // Half of the calls are for the wide picture.
        const double focus_calls = wide ? per_frame / 2 : per_frame;
        pass.focus = load.sr_focus_ms * focus_calls;
        pass.periphery = (load.sr_periphery_ms > 0 ? load.sr_periphery_ms : wide ? load.sr_periphery_view_ms : 0) * focus_calls;
        pass.total = pass.focus > 0 ? pass.focus + pass.periphery : 0;
        pass.split = pass.periphery > 0; pass.focus_only = !pass.split && load.sr_foveated;
        out.push_back(pass);
    }
    if (frame_gen) {
        cheeky::performance_card::Pass pass{L"FRAME GEN"};
        const double generated = std::max(1U, batch.generated_count);
        if (fg.gpu_valid) {
            pass.total = fg.total_ms * generated + (batch.valid ? batch.optical_ms : 0);
            pass.flow = batch.valid ? batch.optical_ms : 0;
            pass.focus = fg.center_ms * generated; pass.periphery = fg.periphery_ms * generated;
            // The native D3D11 path draws both in one go.
            pass.split = fg.foveated_eyes && pass.focus > 0 && pass.periphery > 0;
        }
        out.push_back(pass);
    }
    if (dlss5) {
        cheeky::performance_card::Pass pass{L"DLSS 5"};
        const bool in_layer = layer_nr_ms > 0;
        pass.total = pass.focus = in_layer ? layer_nr_ms : load.nr_ms * per_frame;
        pass.focus_only = in_layer ? layer_nr_foveated : load.nr_foveated != 0;
        out.push_back(pass);
    }
    return out;
}

DWORD WINAPI work(void* module) {
    auto& s = shared();
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    try {
        cheeky::performance_card::Painter painter(static_cast<HMODULE>(module));
        std::uint64_t last_calls{}, last_count{};
        unsigned pictures{};
        std::uint64_t last_tsc = __rdtsc();
        LARGE_INTEGER last_time{}, frequency{};
        QueryPerformanceCounter(&last_time); QueryPerformanceFrequency(&frequency);
        while (s.mode.load() || s.watched.load()) {
            const auto mode = static_cast<PerformanceOverlayMode>(s.mode.load());
            const bool watched = s.watched.load(), everything = watched || mode == PerformanceOverlayMode::full;
            std::vector<float> frames;
            cheeky::performance_card::ViewResolutions views;
            bool bgra{}, srgb{};
            std::uint64_t count{};
            std::array<Shared::ThreadCost, 3> threads;
            {
                std::lock_guard lock(s.mutex);
                frames = s.frames; views = s.views; bgra = s.bgra; srgb = s.srgb; count = s.frame_count; threads = s.threads;
                for (auto& t : s.threads) { t.cycles = 0; t.frames = 0; }
            }
            auto numbers = cheeky::performance_card::summarize(frames, s.period_ns.load() / 1e6);
            CheekyFgCadence cadence;
            const bool generating = CheekyFG_GetCadenceV1(&cadence) && cadence.valid;
            if (generating) numbers.headset_fps = cadence.unique_fps;
            if (const auto runtime = GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll")) {
                if (const auto load = reinterpret_cast<CheekyPerformanceOverlayLoadFn>(GetProcAddress(runtime, "CheekyPerformanceOverlay_GetLoadV1"))) load(&numbers.load);
                if (const auto run = reinterpret_cast<CheekyNrRunStateFn>(GetProcAddress(runtime, "CheekyNR_GetRunStateV1"))) numbers.dlss5 = static_cast<Dlss5RunState>(run());
                CheekyFgControl control;
                const auto wanted = reinterpret_cast<CheekyFgControlFn>(GetProcAddress(runtime, "CheekyFG_GetControl"));
                using cheeky::performance_card::RunState;
                if (wanted && wanted(&control) && control.enabled) numbers.frame_gen = generating && cadence.generated_fps > 1 ? RunState::running : RunState::waiting;
                if (numbers.frame_gen == RunState::running)
                    if (const auto fallback = reinterpret_cast<CheekyFgOptiflowFallbackFn>(GetProcAddress(runtime, "CheekyFG_UsingOptiflowFallbackV1")))
                        numbers.fg_optiflow_fallback = fallback();
            }
            const auto tsc = __rdtsc();
            LARGE_INTEGER time{};
            QueryPerformanceCounter(&time);
            const double passed = (time.QuadPart - last_time.QuadPart) * 1000.0 / frequency.QuadPart;
            numbers.cpu_ms = cpu_time(threads, passed > 0 ? (tsc - last_tsc) / passed : 0);
            last_tsc = tsc; last_time = time;
            using Universal = cheeky::fg::UniversalNr12;
            Universal::measure = everything;
            if (everything) {
                CheekyFgPerformance fg; CheekyFgBatchTimingsV2 batch;
                CheekyFG_GetPerformance(&fg); CheekyFG_GetBatchTimingsV2(&batch);
                const bool fresh = GetTickCount64() - Universal::measured_at.load() < 2000;
                numbers.passes = passes(numbers.load, last_calls && numbers.load.sr_calls > last_calls ? double(numbers.load.sr_calls - last_calls) : 0,
                    double(count - last_count), s.quad_views, numbers.frame_gen == cheeky::performance_card::RunState::running, fg, batch,
                    numbers.dlss5 == Dlss5RunState::running, fresh ? Universal::measured_ms.load() : 0, Universal::measured_foveated);
                cheeky::performance_card::Pass render{L"GAME RENDER"};
                render.total = render_time(numbers.load, numbers.frame_ms, numbers.passes);
                numbers.passes.insert(numbers.passes.begin(), render);
            }
            last_calls = numbers.load.sr_calls; last_count = count;
            if (++pictures % 20 == 5) {
                char costs[200]{}; int at{};
                for (const auto& p : numbers.passes) at += std::max(0, _snprintf_s(costs + at, sizeof(costs) - at, _TRUNCATE, "; %ls %.2f ms, focus %.2f, periphery %.2f", p.name.c_str(), p.total, p.focus, p.periphery));
                log_startup("Performance overlay: game=%.1f fps headset=%.1f target=%.1f ms gpu=%.0f%% %.1f ms cpu=%.0f%% %.1f ms top_core=%.0f%% vram=%.1f of %.1f GB game=%.1f GB dlss5=%u frame_gen=%u%s\n",
                    numbers.game_fps, numbers.headset_fps, numbers.budget_ms, numbers.load.gpu_busy, cheeky::performance_card::gpu_time(numbers), numbers.load.cpu_total, numbers.cpu_ms,
                    numbers.load.cpu_busiest_core, numbers.load.vram_total_used / 1073741824.0, numbers.load.vram_capacity / 1073741824.0, numbers.load.vram_used / 1073741824.0,
                    unsigned(numbers.dlss5), unsigned(numbers.frame_gen), costs);
            }
            if (const auto runtime = watched ? GetModuleHandleW(L"CheekyFoveatedDLSSRuntime.dll") : nullptr)
                if (const auto hand_over = reinterpret_cast<CheekyPerformancePublishFn>(GetProcAddress(runtime, "CheekyPerformance_PublishV1"))) {
                    const auto json = cheeky::performance_card::to_json(numbers);
                    hand_over(json.data(), json.size());
                }
            if (mode != PerformanceOverlayMode::off) {
                cheeky::performance_card::Image image;
                if (!painter.paint(numbers, mode, image, views)) break;
                cheeky::performance_card::to_swapchain(image, bgra, srgb);
                std::lock_guard lock(s.mutex);
                s.image = std::move(image); s.image_mode = mode; ++s.serial;
            }
            for (ULONGLONG waited{}; waited < redraw_every && s.mode.load() == static_cast<std::uint32_t>(mode) && s.watched.load() == watched; waited += 50) Sleep(50);
        }
    } catch (...) {}
    cheeky::fg::UniversalNr12::measure = false;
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

// The card keeps its place in the view: it moves with the head.
XrCompositionLayerQuad place(const SessionState& state, const SessionState::Menu& chain, const CheekyPerformanceOverlayOptionsV1& options) {
    constexpr float distance = 1.5F, radians = 3.14159265F / 180;
    const auto limit = [](float v, float low, float high, float fallback) { return std::isfinite(v) ? std::clamp(v, low, high) : fallback; };
    // The compact card keeps the full one's letter size.
    const float degrees = limit(options.degrees, performance_overlay_min_size, performance_overlay_max_size, 22) *
        chain.width / cheeky::performance_card::card_size(PerformanceOverlayMode::detailed).cx;
    const float yaw = -limit(options.side, -performance_overlay_max_side, performance_overlay_max_side, 0) * radians,
        pitch = limit(options.height, -performance_overlay_max_height, performance_overlay_max_height, 0) * radians;
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quad.space = state.view_space;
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
bool update(SessionState& state, const Dispatch& d, XrCompositionLayerQuad& quad, const XrFrameEndInfo* source) {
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
    const bool usable = mode != PerformanceOverlayMode::off && !card.failed && state.running && state.view_space &&
        (state.graphics_api == 11 || state.graphics_api == 12);
    const bool watched = card.options.watched && state.running;
    s.mode = usable ? card.options.mode : 0;
    s.watched = watched;
    s.quad_views = bool(state.quad_capture);
    if (!usable && (card.serial || card.next.swapchain)) {
        hide(state, d);
        std::lock_guard lock(s.mutex);
        s.serial = 0;
    }
    if (!usable && !watched) {
        if (card.counting) { std::lock_guard lock(s.mutex); s.frames.clear(); }
        card.counting = false;
        return false;
    }
    card.counting = true;
    cheeky::performance_card::Image image;
    {
        std::lock_guard lock(s.mutex);
        if (usable) s.views = submitted_resolutions(source);
        if (ms > 0 && ms < 1000) { // Not a loading pause.
            if (s.frames.size() >= 600) s.frames.erase(s.frames.begin(), s.frames.begin() + 100);
            s.frames.push_back(static_cast<float>(ms));
        }
        ++s.frame_count;
        if (s.serial && s.serial != card.serial && s.image_mode == mode) image = s.image;
    }
    start_worker();
    if (!usable) return false;
    const auto size = cheeky::performance_card::card_size(mode);
    if (card.next.swapchain && (card.next.width != static_cast<UINT>(size.cx) || card.next.height != static_cast<UINT>(size.cy))) { hide(state, d); return false; }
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
        const bool shown = update(state, d, quad, source);
        publish(state.session, shown && presenter ? &quad : nullptr, state.max_layers);
        if (!source || !shown || presenter || (source->layerCount && !source->layers) || source->layerCount + 1 > state.max_layers) return source;
        if (source->layerCount) layers.assign(source->layers, source->layers + source->layerCount);
        layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad));
        info = *source; info.layerCount = static_cast<std::uint32_t>(layers.size()); info.layers = layers.data();
        return &info;
    }
};
}

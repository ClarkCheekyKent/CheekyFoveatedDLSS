#pragma once
// The performance overlay without a headset: its numbers, its pictures, and the
// whole way from the worker through a fake runtime's swapchain to the layer.
namespace performance_overlay_test {
using Microsoft::WRL::ComPtr;
void numbers() {
    using namespace cheeky::performance_card;
    auto n = summarize(std::vector<float>(300, 10.F), 11.1);
    check(std::abs(n.game_fps - 100) < .5 && std::abs(n.low_fps - 100) < .5 && n.missed == 0 && n.frames.size() == shown_frames, "Steady frames");
    std::vector<float> frames(98, 10.F); frames.push_back(50.F); frames.push_back(50.F);
    n = summarize(frames, 11.1);
    check(std::abs(n.low_fps - 20) < .5 && std::abs(n.missed - 2) < .01, "Slow frames show in the 1% low and as late");
    check(summarize({}, 11.1).game_fps == 0 && summarize({10.F}, 0).missed < 0, "Missing data is not invented");
    Image image{1, 2, {0x80404040, 0xFF102030}};
    to_swapchain(image, false, true);
    // Half-covered mid grey: 50% of its light, which is brighter than half its value.
    check(image.pixels[0] >> 24 == 0x80 && (image.pixels[0] & 255) > 0x50 && (image.pixels[0] & 255) < 0x68 && image.pixels[1] == 0xFF302010, "Premultiplied in linear light, red first");
}

void fallback_label() {
    using namespace cheeky::performance_card;
    const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    {
        Painter painter(nullptr);
        auto n = summarize({22.2F}, 22.2);
        n.frame_gen = RunState::running;
        n.headset_fps = 90;
        n.dlss5 = Dlss5RunState::waiting;
        for (const auto mode : {PerformanceOverlayMode::compact, PerformanceOverlayMode::detailed, PerformanceOverlayMode::full}) {
            Image normal, fallback;
            n.fg_optiflow_fallback = false;
            check(painter.paint(n, mode, normal, {}), "Overlay with the saved method");
            n.fg_optiflow_fallback = true;
            check(painter.paint(n, mode, fallback, {}) && normal.width == fallback.width && normal.height == fallback.height &&
                normal.pixels != fallback.pixels, "Show the Optiflow fallback in every overlay size");
        }
    }
    if (com) CoUninitialize();
}

struct Fake {
    ComPtr<ID3D12Device> device12; ComPtr<ID3D12CommandQueue> queue; ComPtr<ID3D11Device> device11;
    std::unordered_map<std::uint64_t, std::vector<ComPtr<IUnknown>>> chains;
    std::unordered_map<std::uint64_t, unsigned> next;
    std::unordered_map<std::uint64_t, std::int64_t> formats;
    unsigned destroyed{}; bool ready{true};
};
Fake* fake{};
std::uint64_t id(XrSwapchain chain) { return reinterpret_cast<std::uint64_t>(chain); }
Dispatch runtime() {
    Dispatch d;
    d.enumerate_swapchain_formats = [](XrSession, std::uint32_t room, std::uint32_t* count, std::int64_t* out) -> XrResult {
        *count = 2; if (room) { out[0] = DXGI_FORMAT_B8G8R8A8_UNORM; out[1] = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; } return XR_SUCCESS; };
    d.create_swapchain = [](XrSession, const XrSwapchainCreateInfo* info, XrSwapchain* out) -> XrResult {
        const auto chain = 9900 + fake->chains.size() + fake->destroyed;
        auto& images = fake->chains[chain];
        for (int i = 0; i < 2; ++i) {
            if (fake->device12) {
                D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC desc{}; desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; desc.Width = info->width; desc.Height = info->height; desc.DepthOrArraySize = desc.MipLevels = 1;
                desc.SampleDesc.Count = 1; desc.Format = static_cast<DXGI_FORMAT>(info->format); desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                ComPtr<ID3D12Resource> texture;
                check(SUCCEEDED(fake->device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&texture))), "Overlay test image");
                images.push_back(texture);
            } else {
                D3D11_TEXTURE2D_DESC desc{}; desc.Width = info->width; desc.Height = info->height; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
                desc.Format = static_cast<DXGI_FORMAT>(info->format); desc.BindFlags = D3D11_BIND_RENDER_TARGET;
                ComPtr<ID3D11Texture2D> texture;
                check(SUCCEEDED(fake->device11->CreateTexture2D(&desc, nullptr, &texture)), "Overlay test image");
                images.push_back(texture);
            }
        }
        fake->formats[chain] = info->format; *out = reinterpret_cast<XrSwapchain>(chain); return XR_SUCCESS; };
    d.destroy_swapchain = [](XrSwapchain chain) -> XrResult { check(fake->chains.erase(id(chain)) == 1, "Overlay destroys each swapchain once"); ++fake->destroyed; return XR_SUCCESS; };
    d.enumerate_swapchain_images = [](XrSwapchain chain, std::uint32_t room, std::uint32_t* count, XrSwapchainImageBaseHeader* out) -> XrResult {
        *count = 2;
        for (std::uint32_t i = 0; i < room; ++i) {
            if (fake->device12) reinterpret_cast<XrSwapchainImageD3D12KHR*>(out)[i].texture = static_cast<ID3D12Resource*>(fake->chains.at(id(chain))[i].Get());
            else reinterpret_cast<XrSwapchainImageD3D11KHR*>(out)[i].texture = static_cast<ID3D11Texture2D*>(fake->chains.at(id(chain))[i].Get());
        }
        return XR_SUCCESS; };
    d.acquire_swapchain_image = [](XrSwapchain chain, const XrSwapchainImageAcquireInfo*, std::uint32_t* index) -> XrResult { *index = fake->next[id(chain)]++ % 2; return XR_SUCCESS; };
    d.wait_swapchain_image = [](XrSwapchain, const XrSwapchainImageWaitInfo* info) -> XrResult { check(info->timeout == 0, "Overlay never waits for an image"); return fake->ready ? XR_SUCCESS : XR_TIMEOUT_EXPIRED; };
    d.release_swapchain_image = [](XrSwapchain, const XrSwapchainImageReleaseInfo*) -> XrResult { check(fake->ready, "Overlay releases only a waited image"); return XR_SUCCESS; };
    return d;
}
// The shown image's pixel in the middle of the navy card, from the GPU.
std::uint32_t shown_pixel(const SessionState::Menu& chain, UINT x, UINT y) {
    auto& images = fake->chains.at(id(chain.swapchain));
    const auto index = (fake->next.at(id(chain.swapchain)) - 1) % 2;
    std::uint32_t pixel{};
    if (fake->device11) {
        auto* texture = static_cast<ID3D11Texture2D*>(images[index].Get());
        D3D11_TEXTURE2D_DESC desc{}; texture->GetDesc(&desc); desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> copy; ComPtr<ID3D11DeviceContext> context; D3D11_MAPPED_SUBRESOURCE mapped{};
        fake->device11->GetImmediateContext(&context);
        check(SUCCEEDED(fake->device11->CreateTexture2D(&desc, nullptr, &copy)), "Overlay readback"); context->CopyResource(copy.Get(), texture);
        check(SUCCEEDED(context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "Overlay readback");
        std::memcpy(&pixel, static_cast<BYTE*>(mapped.pData) + std::size_t(mapped.RowPitch) * y + x * 4, 4);
        context->Unmap(copy.Get(), 0);
        return pixel;
    }
    auto* texture = static_cast<ID3D12Resource*>(images[index].Get());
    const auto desc = texture->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{}; UINT64 size{};
    fake->device12->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &size);
    D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{}; buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; buffer.Width = size; buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1; buffer.SampleDesc.Count = 1; buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> copy; ComPtr<ID3D12CommandAllocator> allocator; ComPtr<ID3D12GraphicsCommandList> list; ComPtr<ID3D12Fence> fence;
    check(SUCCEEDED(fake->device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&copy))) &&
        SUCCEEDED(fake->device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
        SUCCEEDED(fake->device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) &&
        SUCCEEDED(fake->device12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "Overlay readback");
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = texture; from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = copy.Get(); to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; to.PlacedFootprint = footprint;
    cheeky::fg::color_transition(list.Get(), texture, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    cheeky::fg::color_transition(list.Get(), texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    check(SUCCEEDED(list->Close()), "Overlay readback");
    ID3D12CommandList* lists[]{list.Get()}; fake->queue->ExecuteCommandLists(1, lists); fake->queue->Signal(fence.Get(), 1);
    while (fence->GetCompletedValue() < 1) Sleep(1);
    BYTE* mapped{}; check(SUCCEEDED(copy->Map(0, nullptr, reinterpret_cast<void**>(&mapped))), "Overlay readback");
    std::memcpy(&pixel, mapped + std::size_t(footprint.Footprint.RowPitch) * y + x * 4, 4);
    copy->Unmap(0, nullptr);
    return pixel;
}

void headset(unsigned api) {
    Fake graphics; fake = &graphics;
    ComPtr<ID3D12InfoQueue> messages;
    if (api == 12) {
        ComPtr<ID3D12Debug> debug; if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
        ComPtr<IDXGIFactory4> factory; ComPtr<IDXGIAdapter> warp;
        check(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) &&
            SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&graphics.device12))), "Overlay D3D12 device");
        D3D12_COMMAND_QUEUE_DESC queue{}; check(SUCCEEDED(graphics.device12->CreateCommandQueue(&queue, IID_PPV_ARGS(&graphics.queue))), "Overlay queue");
        graphics.device12.As(&messages);
    } else check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &graphics.device11, nullptr, nullptr)), "Overlay D3D11 device");
    const auto d = runtime();
    const auto session = h<XrSession>(9800 + api);
    register_presenter_end_frame(session, count_presenter_layers);
    SessionState state; state.session = session; state.running = true; state.max_layers = 16; state.graphics_api = api;
    state.graphics_device = api == 12 ? static_cast<void*>(graphics.device12.Get()) : graphics.device11.Get(); state.graphics_queue = graphics.queue.Get();
    state.view_space = h<XrSpace>(9801);
    state.performance_card.next_options = ~0ULL; // No runtime here: the test sets the options.
    auto& options = state.performance_card.options;
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    const auto frame = [&](bool presenter) { performance_overlay::Frame f; return f.apply(&end, state, d, presenter)->layerCount; };
    check(frame(false) == 0 && graphics.chains.empty() && !performance_overlay::shared().working, "The overlay is off by default and creates nothing");
    const auto show = [&](PerformanceOverlayMode mode, bool presenter) {
        options.mode = static_cast<std::uint32_t>(mode);
        for (int i = 0; i < 600; ++i) {
            const auto layers = frame(presenter);
            if (state.performance_card.serial && state.performance_card.shown.height == static_cast<UINT>(cheeky::performance_card::card_size(mode).cy)) return layers;
            Sleep(10);
        }
        check(false, "The overlay appeared"); return 0U;
    };
    check(show(PerformanceOverlayMode::compact, false) == 1, "The card rides on the game's frame");
    const auto pixel = shown_pixel(state.performance_card.shown, 12, 80);
    check(pixel >> 24 > 230 && (pixel & 255) > ((pixel >> 16) & 255), "The navy card reached the image in the runtime's format");
    graphics.ready = false; const auto kept = state.performance_card.serial; Sleep(700);
    check(frame(false) == 1 && state.performance_card.serial == kept, "The last card stays while no image is free"); graphics.ready = true;
    state.max_layers = 0; check(frame(false) == 0, "No layer beyond the runtime's limit"); state.max_layers = 16;
    check(show(PerformanceOverlayMode::detailed, true) == 0, "A presenter's game frame carries no card");
    presenter_end_frame_with_menu(session, &end);
    check(presenter_menu_layers == 1, "The presenter's frames carry the card");
    check(show(PerformanceOverlayMode::full, false) == 1 && state.performance_card.shown.width == 960, "Full and Detailed differ in height alone, and still trade places");
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    options.height = -20; options.side = 10; check(performance_overlay::update(state, d, quad, &end), "Placement");
    check(quad.pose.position.x > .1F && quad.pose.position.y < -.3F && quad.pose.position.z < -1 && quad.space == state.view_space, "Low and to the right, as set");
    const auto to_eyes = rotate_menu_vector(quad.pose.orientation, {0, 0, 1});
    check(std::abs(to_eyes.x * 1.5F + quad.pose.position.x) < .001F && std::abs(to_eyes.y * 1.5F + quad.pose.position.y) < .001F, "The card faces the eyes");
    options.mode = 0; check(frame(true) == 0 && graphics.chains.empty() && graphics.destroyed >= 4, "Off destroys its swapchains");
    presenter_end_frame_with_menu(session, &end); check(presenter_menu_layers == 0, "Off removes the presenter's card");
    for (int i = 0; performance_overlay::shared().working && i < 300; ++i) Sleep(10);
    check(!performance_overlay::shared().working, "Off ends the worker");
    if (messages) {
        unsigned errors{};
        for (UINT64 i = 0; i < messages->GetNumStoredMessages(); ++i) {
            SIZE_T size{}; messages->GetMessage(i, nullptr, &size); std::vector<BYTE> room(size); auto* message = reinterpret_cast<D3D12_MESSAGE*>(room.data());
            if (SUCCEEDED(messages->GetMessage(i, message, &size)) && message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) { ++errors; std::cerr << message->pDescription << '\n'; }
        }
        check(!errors, "D3D12 debug layer errors");
    }
    { std::lock_guard lock(published_menu_mutex); published_menus.erase(session); }
    fake = nullptr;
    std::cout << "PASS performance overlay on D3D" << api << (messages ? " with the debug layer" : "") << '\n';
}

void pictures(const std::filesystem::path& folder, const wchar_t* layer) {
    using namespace cheeky::performance_card;
    static_cast<void>(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    const auto module = LoadLibraryExW(layer, nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    check(module != nullptr, "The layer's fonts");
    Painter painter(module);
    std::vector<float> frames;
    for (int i = 0; i < 400; ++i) frames.push_back(21.6F + 1.2F * std::sin(i * .31F) + (i % 7) * .12F + (i % 61 == 40 ? 13.F : i % 37 == 20 ? 3.1F : 0.F));
    auto n = summarize(frames, 22.2);
    n.headset_fps = 90; n.load.cpu_valid = n.load.gpu_valid = 1; n.load.cpu_total = 34; n.load.cpu_busiest_core = 81; n.load.gpu_busy = 88;
    n.load.vram_used = 5ULL * 1073741824 + 300000000; n.load.vram_budget = 10ULL * 1073741824;
    n.load.vram_total_used = 9ULL * 1073741824 + 700000000; n.load.vram_capacity = 12522094592ULL; n.cpu_ms = 7.8;
    n.load.gpu_3d = 41; n.load.gpu_graphics = 58; n.load.gpu_compute = 16; n.load.gpu_flow = 8; n.load.gpu_copy = 1;
    n.frame_gen = RunState::running;
    n.passes = {{L"GAME RENDER", 10.2}, {L"DLSS-SR", 3.4, 2.3, 1.1, 0, true}, {L"FRAME GEN", 2.6, 1.2, .8, .4, true}, {L"DLSS 5", 8.7, 8.7, 0, 0, false, true}};
    auto none = summarize({}, 0); none.passes = {{L"GAME RENDER"}};
    n.dlss5 = Dlss5RunState::running; none.dlss5 = Dlss5RunState::waiting; none.frame_gen = RunState::waiting;
    ComPtr<IWICImagingFactory> wic; check(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))), "WIC");
    const auto save = [&](const wchar_t* name, const Numbers& values, PerformanceOverlayMode mode, const ViewResolutions& views = {}) {
        Image image; check(painter.paint(values, mode, image, views), "Overlay picture");
        ComPtr<IWICStream> stream; ComPtr<IWICBitmapEncoder> encoder; ComPtr<IWICBitmapFrameEncode> out; ComPtr<IWICBitmap> bitmap; ComPtr<IWICFormatConverter> straight;
        check(SUCCEEDED(wic->CreateBitmapFromMemory(image.width, image.height, GUID_WICPixelFormat32bppPBGRA, image.width * 4, static_cast<UINT>(image.pixels.size() * 4), reinterpret_cast<BYTE*>(image.pixels.data()), &bitmap)) &&
            SUCCEEDED(wic->CreateFormatConverter(&straight)) && SUCCEEDED(straight->Initialize(bitmap.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename((folder / name).c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) && SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
            SUCCEEDED(encoder->CreateNewFrame(&out, nullptr)) && SUCCEEDED(out->Initialize(nullptr)) && SUCCEEDED(out->WriteSource(straight.Get(), nullptr)) &&
            SUCCEEDED(out->Commit()) && SUCCEEDED(encoder->Commit()), "Overlay picture file");
    };
    const ViewResolutions stereo{{{2560, 2800}, {2560, 2800}}};
    const ViewResolutions quad{{{1680, 1800}, {1728, 1800}, {2400, 2240}, {2400, 2240}}};
    save(L"full.png", n, PerformanceOverlayMode::full, quad); save(L"full-empty.png", none, PerformanceOverlayMode::full);
    save(L"compact.png", n, PerformanceOverlayMode::compact, quad); save(L"detailed.png", n, PerformanceOverlayMode::detailed, stereo); save(L"detailed-empty.png", none, PerformanceOverlayMode::detailed);
    n.fg_optiflow_fallback = true;
    save(L"compact-fallback.png", n, PerformanceOverlayMode::compact, quad);
    n.dlss5 = Dlss5RunState::waiting;
    save(L"detailed-fallback.png", n, PerformanceOverlayMode::detailed, stereo);
    n.headset_fps = 0; n.budget_ms = 11.1; n = [&] { auto m = summarize(frames, 11.1); m.load = n.load; return m; }(); n.load.gpu_busy = 99;
    save(L"behind.png", n, PerformanceOverlayMode::detailed);
}
void costs() {
    CheekyPerformanceOverlayLoadV1 load; CheekyFgPerformance fg; CheekyFgBatchTimingsV2 batch;
    check(performance_overlay::passes(load, 0, 45, false, false, fg, batch, false, 0, false).empty(), "Nothing in use, nothing shown");
    load.sr_focus_ms = 1.5; load.sr_periphery_ms = .5; load.sr_foveated = 1;
    fg.gpu_valid = 1; fg.foveated_eyes = 2; fg.total_ms = 2; fg.center_ms = 1; fg.periphery_ms = .5; batch.valid = 1; batch.generated_count = 2; batch.optical_ms = .6;
    const auto all = performance_overlay::passes(load, 91, 45, false, true, fg, batch, true, 8, true);
    const auto near_to = [](double a, double b) { return std::abs(a - b) < 1e-9; };
    check(all.size() == 3 && near_to(all[0].total, 4) && near_to(all[0].focus, 3) && all[0].split, "DLSS-SR counts both eyes");
    check(near_to(all[1].total, 4.6) && near_to(all[1].focus, 2) && near_to(all[1].periphery, 1) && all[1].split, "Frame generation counts every generated frame and the flow once");
    check(near_to(all[2].total, 8) && all[2].focus_only && !all[2].split, "Universal DLSS 5 is measured for both eyes at once");
    // 20 ms frames, rendering and DLSS 5 on engines of their own, then everything on one.
    using performance_overlay::render_time;
    check(near_to(all[1].flow, .6) && render_time(load, 20, all) == 0, "No render time without the game's GPU load");
    load.gpu_valid = 1; load.gpu_game_3d = 40; load.gpu_game_graphics = 70;
    check(near_to(render_time(load, 20, {}), 8), "Rendering takes no longer than the game's main engine");
    check(near_to(render_time(load, 20, all), 22 - 4 - 4 - 8), "The measured parts are taken out, the flow is not");
    load.gpu_game_3d = 90; load.gpu_game_graphics = 0;
    check(near_to(render_time(load, 20, all), 2) && render_time(load, 10, all) == 0, "One engine for everything, and never below zero");
    load.sr_periphery_ms = 0; load.sr_periphery_view_ms = .7;
    const auto quad = performance_overlay::passes(load, 180, 45, true, false, fg, batch, false, 0, false);
    check(near_to(quad[0].focus, 3) && near_to(quad[0].periphery, 1.4), "Quad views: two calls for the focus, two for the wide picture");
    check(runtime_needs_context11("Pimax OpenXR") && !runtime_needs_context11("SteamVR/OpenXR") && !runtime_needs_context11("VirtualDesktopXR (Bundled)"), "Only Pimax gets the game's D3D11 context held");
    // The CPU time of a thread that works for a while and waits for a while.
    performance_overlay::shared().mode = static_cast<std::uint32_t>(PerformanceOverlayMode::detailed);
    performance_overlay::shared().threads = {};
    LARGE_INTEGER a{}, b{}, f{}; QueryPerformanceCounter(&a); QueryPerformanceFrequency(&f); const auto tsc = __rdtsc();
    for (int i = 0; i < 11; ++i) {
        performance_overlay::frame_call(0); if (i == 10) break;
        const auto until = [&](double ms) { LARGE_INTEGER s{}, t{}; QueryPerformanceCounter(&s); do QueryPerformanceCounter(&t); while ((t.QuadPart - s.QuadPart) * 1000.0 / f.QuadPart < ms); };
        until(5); Sleep(15);
    }
    QueryPerformanceCounter(&b);
    const auto cpu = performance_overlay::cpu_time(performance_overlay::shared().threads, (__rdtsc() - tsc) / ((b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart));
    performance_overlay::shared().mode = 0;
    check(cpu > 3.5 && cpu < 7, "CPU time counts work, not waiting");
    std::cout << "PASS performance overlay costs, cpu_ms=" << cpu << " for 5 ms of work\n";
}
void resolutions() {
    using performance_overlay::submitted_resolutions;
    using cheeky::performance_card::ViewExtent;
    XrCompositionLayerProjectionView views[4]{};
    views[0].subImage.imageRect = {{200, 100}, {1700, 1800}};
    views[1].subImage.imageRect = {{2000, 100}, {1720, 1800}};
    views[2].subImage.imageRect.extent = {2400, 2240};
    views[3].subImage.imageRect.extent = {2400, 2250};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.viewCount = 4; projection.views = views;
    XrCompositionLayerQuad overlay{XR_TYPE_COMPOSITION_LAYER_QUAD};
    const XrCompositionLayerBaseHeader* layers[]{reinterpret_cast<const XrCompositionLayerBaseHeader*>(&overlay),
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection)};
    XrFrameEndInfo frame{XR_TYPE_FRAME_END_INFO}; frame.layerCount = 2; frame.layers = layers;
    const auto quad = submitted_resolutions(&frame);
    check(quad[0] == ViewExtent{1700, 1800} && quad[1] == ViewExtent{1720, 1800} &&
        quad[2] == ViewExtent{2400, 2240} && quad[3] == ViewExtent{2400, 2250}, "Quad resolution uses each submitted rectangle's extent");
    projection.viewCount = 2;
    const auto stereo = submitted_resolutions(&frame);
    check(stereo[0] == quad[0] && stereo[1] == quad[1] && !stereo[2].width, "Stereo only has one pair of views");
    frame.layerCount = 1;
    check(!submitted_resolutions(&frame)[0].width, "A frame with only a quad layer has no scene resolution");
}
void run() { numbers(); fallback_label(); costs(); resolutions(); headset(11); headset(12); }
}

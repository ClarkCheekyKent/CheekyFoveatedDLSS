// Shadow eye identity GPU passes on WARP: D3D11 and D3D12 depth disparity,
// D3D12 thumbnail match against submitted eye images and the motion vector
// vote pipeline. Views are unassigned here, so a decisive signal counts as
// "unassigned" and an undecided one as "abstain". The D3D12 passes also run
// under hooks that call back into the module the way the graphics observer
// does, and against a removed device. With the D3D12 debug layer installed
// (Windows optional feature "Graphics Tools") every D3D12 test also runs
// under GPU-based validation and fails on any error it reports.
#include "eye_identity_gpu.hpp"
#include "gaze_foveation.hpp"

#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace cheeky::foveated_dlss;

namespace {
int failures{};
void check(bool condition, const char* message) {
    if (condition) return;
    ++failures;
    std::cerr << "FAIL: " << message << '\n';
}

// Reads one counter of one signal from the shadow summary.
std::uint64_t counter(const char* signal, const char* field) {
    const auto summary = eye_identity_shadow_summary();
    std::size_t start = 0;
    while (start < summary.size()) {
        auto end = summary.find('\n', start);
        if (end == std::string::npos) end = summary.size();
        const auto line = summary.substr(start, end - start);
        if (line.rfind(std::string(signal) + " ", 0) == 0) {
            const auto key = std::string(" ") + field + "=";
            const auto at = line.find(key);
            return at == std::string::npos ? ~0ULL : std::strtoull(line.c_str() + at + key.size(), nullptr, 10);
        }
        start = end + 1;
    }
    return ~0ULL;
}

constexpr unsigned width = 640U, height = 360U;
float hash(unsigned x, unsigned y, unsigned seed) {
    unsigned h = x * 374761393U + y * 668265263U + seed * 2246822519U;
    h = (h ^ (h >> 13U)) * 1274126177U;
    return static_cast<float>((h ^ (h >> 16U)) & 0xFFFFU) / 65535.F;
}
// Conventional depth: textured far background at zero disparity and a nearer
// textured box, shifted by `shift` pixels (negative = left in this image).
std::vector<float> depth_image(int shift) {
    std::vector<float> z(static_cast<std::size_t>(width) * height);
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) {
            const int ox = static_cast<int>(x) - (160 + shift);
            const bool box = ox >= 0 && ox < 320 && y >= 60U && y < 300U;
            z[y * width + x] = box ? 0.2F + 0.08F * hash(static_cast<unsigned>(ox) / 5U, y / 5U, 7U)
                                   : 0.9F + 0.08F * hash(x / 5U, y / 5U, 3U);
        }
    return z;
}
std::vector<std::uint32_t> color_image(unsigned seed) {
    std::vector<std::uint32_t> c(static_cast<std::size_t>(width) * height);
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) {
            const auto v = static_cast<std::uint32_t>(25.F + 200.F * hash(x / 8U, y / 8U, seed));
            c[y * width + x] = v | (v << 8U) | (v << 16U) | 0xFF000000U;
        }
    return c;
}

void d3d11_depth_disparity() {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
            nullptr, &context))) {
        check(false, "D3D11 WARP device");
        return;
    }
    const auto texture = [&](const std::vector<float>& data) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = width; d.Height = height; d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1U;
        d.Format = DXGI_FORMAT_R32_TYPELESS;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA init{data.data(), width * 4U, 0U};
        ComPtr<ID3D11Texture2D> t;
        check(SUCCEEDED(device->CreateTexture2D(&d, &init, &t)), "D3D11 depth texture");
        return t;
    };
    const auto left = texture(depth_image(0)), right = texture(depth_image(-15));
    const auto run = [&](ID3D11Texture2D* a, ID3D11Texture2D* b) {
        eye_identity_gpu11_evaluation(context.Get(), 0xE1D0001U, a, 0U, 0U, width, height, false);
        eye_identity_gpu11_evaluation(context.Get(), 0xE1D0002U, b, 0U, 0U, width, height, false);
        context->Flush();
    };
    const auto before = counter("depth_disparity", "unassigned");
    const auto before_abstain = counter("depth_disparity", "abstain");
    const auto before_shared = counter("depth_disparity", "shared_camera");
    run(left.Get(), right.Get());
    for (unsigned i = 0; i < 100U && counter("depth_disparity", "unassigned") == before &&
         counter("depth_disparity", "abstain") == before_abstain; ++i) {
        Sleep(10);
        eye_identity_gpu11_evaluation(context.Get(), 0xE1D0001U, nullptr, 0U, 0U, 0U, 0U, false);
    }
    check(counter("depth_disparity", "unassigned") == before + 1U, "D3D11 depth disparity decides a stereo pair");
    // The next cycle starts after the sampling period; identical depth is one camera.
    Sleep(1100);
    run(left.Get(), left.Get());
    for (unsigned i = 0; i < 100U && counter("depth_disparity", "shared_camera") == before_shared; ++i) {
        Sleep(10);
        eye_identity_gpu11_evaluation(context.Get(), 0xE1D0001U, nullptr, 0U, 0U, 0U, 0U, false);
    }
    check(counter("depth_disparity", "shared_camera") == before_shared + 1U, "D3D11 identical depth is a shared camera");
    check(device->GetDeviceRemovedReason() == S_OK, "D3D11 device survives the eye identity passes");
    const auto& cost = eye_identity_gpu_costs[1];
    check(cost.cycles.load() >= 2U && cost.results.load() >= 2U && cost.record_calls.load() >= 4U &&
        cost.decode_calls.load() >= 2U && cost.private_bytes.load() > 0U, "D3D11 cost counters follow each cycle");
    check(cost.gpu_samples.load() >= 1U && cost.gpu_ns.load() > 0U, "D3D11 GPU time is measured");
}

struct D3D12Rig {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    UINT64 value{};
    std::vector<ComPtr<ID3D12Resource>> uploads;

    bool create() {
        static const bool debug = [] {
            ComPtr<ID3D12Debug1> layer;
            if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)))) return false;
            layer->EnableDebugLayer();
            layer->SetEnableGPUBasedValidation(TRUE);
            return true;
        }();
        static_cast<void>(debug);
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> warp;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
            FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
            return false;
        D3D12_COMMAND_QUEUE_DESC q{};
        q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        return SUCCEEDED(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue))) &&
            SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
            SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                IID_PPV_ARGS(&list))) &&
            SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }
    void submit() {
        list->Close();
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1U, lists);
    }
    void wait() {
        queue->Signal(fence.Get(), ++value);
        const auto event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(value, event);
        WaitForSingleObject(event, 10000U);
        CloseHandle(event);
    }
    void reset() {
        allocator->Reset();
        list->Reset(allocator.Get(), nullptr);
    }
    // Errors the debug layer stored; 0 without the debug layer.
    UINT64 debug_errors() const {
        ComPtr<ID3D12InfoQueue> info;
        if (FAILED(device.As(&info))) return 0U;
        UINT64 errors{};
        for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
            SIZE_T size{};
            if (FAILED(info->GetMessage(i, nullptr, &size)) || !size) continue;
            std::vector<std::uint8_t> bytes(size);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            if (FAILED(info->GetMessage(i, message, &size))) continue;
            if (message->Severity > D3D12_MESSAGE_SEVERITY_ERROR) continue;
            ++errors;
            std::cout << "D3D12 debug layer: " << message->pDescription << '\n';
        }
        return errors;
    }
    // Texture with initial data copied in, left in `state`.
    ComPtr<ID3D12Resource> texture(DXGI_FORMAT format, unsigned w, unsigned h, const void* data, unsigned pixel,
        D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w; d.Height = h; d.DepthOrArraySize = d.MipLevels = 1U; d.SampleDesc.Count = 1U;
        d.Format = format; d.Flags = flags;
        ComPtr<ID3D12Resource> t;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(&t)))) return {};
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT64 total{};
        device->GetCopyableFootprints(&d, 0U, 1U, 0U, &footprint, nullptr, nullptr, &total);
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC b{};
        b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        b.Width = total; b.Height = b.DepthOrArraySize = b.MipLevels = 1U; b.SampleDesc.Count = 1U;
        b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> upload;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr, IID_PPV_ARGS(&upload)))) return {};
        std::uint8_t* mapped{};
        upload->Map(0U, nullptr, reinterpret_cast<void**>(&mapped));
        for (unsigned y = 0; y < h; ++y)
            std::memcpy(mapped + footprint.Offset + static_cast<std::size_t>(y) * footprint.Footprint.RowPitch,
                static_cast<const std::uint8_t*>(data) + static_cast<std::size_t>(y) * w * pixel, static_cast<std::size_t>(w) * pixel);
        upload->Unmap(0U, nullptr);
        D3D12_TEXTURE_COPY_LOCATION dst{t.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint = footprint;
        list->CopyTextureRegion(&dst, 0U, 0U, 0U, &src, nullptr);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {t.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, state};
        list->ResourceBarrier(1U, &barrier);
        uploads.push_back(upload);
        return t;
    }
};

// Stand-ins for the graphics observer's Reset and ExecuteCommandLists hooks.
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
ResetFn real_reset{};
ExecuteFn real_execute{};
void** reset_slot{};
void** execute_slot{};
unsigned observed_resets{};
HRESULT STDMETHODCALLTYPE observed_reset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator,
    ID3D12PipelineState* state) {
    const auto hr = real_reset(list, allocator, state);
    ++observed_resets;
    eye_identity_gpu12_list_reset(list);
    return hr;
}
void STDMETHODCALLTYPE observed_execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists) {
    real_execute(queue, count, lists);
    for (UINT i = 0; i < count; ++i) eye_identity_gpu12_submitted(queue, lists[i]);
    eye_identity_gpu12_collect();
}
void* swap_slot(void** slot, void* value) {
    DWORD old{};
    VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    void* previous = *slot;
    *slot = value;
    VirtualProtect(slot, sizeof(void*), old, &old);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    return previous;
}
// Vtable slots: ID3D12GraphicsCommandList::Reset is 10, as is
// ID3D12CommandQueue::ExecuteCommandLists.
void hook_observer(ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue) {
    reset_slot = *reinterpret_cast<void***>(list) + 10;
    execute_slot = *reinterpret_cast<void***>(queue) + 10;
    real_reset = reinterpret_cast<ResetFn>(swap_slot(reset_slot, reinterpret_cast<void*>(&observed_reset)));
    real_execute = reinterpret_cast<ExecuteFn>(swap_slot(execute_slot, reinterpret_cast<void*>(&observed_execute)));
}
void unhook_observer() {
    swap_slot(reset_slot, reinterpret_cast<void*>(real_reset));
    swap_slot(execute_slot, reinterpret_cast<void*>(real_execute));
}

bool wait_for_d3d12_eye_identity(ID3D12Device* device) {
    const auto deadline = GetTickCount64() + 10000;
    do {
        if (eye_identity_gpu12_prepare_for_tests(device)) return true;
        Sleep(2);
    } while (GetTickCount64() < deadline);
    check(false, "D3D12 eye-identity GPU setup finishes");
    return false;
}

void d3d12_signals() {
    D3D12Rig rig;
    if (!rig.create()) {
        check(false, "D3D12 WARP device");
        return;
    }
    const auto z_left = depth_image(0), z_right = depth_image(-15);
    const auto c_left = color_image(11U), c_right = color_image(23U);
    // Side-by-side submitted image: left eye image in the left half.
    std::vector<std::uint32_t> both(static_cast<std::size_t>(width) * 2U * height);
    for (unsigned y = 0; y < height; ++y) {
        std::memcpy(&both[static_cast<std::size_t>(y) * width * 2U], &c_left[static_cast<std::size_t>(y) * width], width * 4U);
        std::memcpy(&both[static_cast<std::size_t>(y) * width * 2U + width], &c_right[static_cast<std::size_t>(y) * width],
            width * 4U);
    }
    const std::vector<float> motion(static_cast<std::size_t>(width) * height * 2U, 0.F);
    const auto srv_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto depth_a = rig.texture(DXGI_FORMAT_R32_TYPELESS, width, height, z_left.data(), 4U, D3D12_RESOURCE_FLAG_NONE, srv_state);
    const auto depth_b = rig.texture(DXGI_FORMAT_R32_TYPELESS, width, height, z_right.data(), 4U, D3D12_RESOURCE_FLAG_NONE, srv_state);
    const auto mv = rig.texture(DXGI_FORMAT_R32G32_FLOAT, width, height, motion.data(), 8U, D3D12_RESOURCE_FLAG_NONE, srv_state);
    const auto out_a = rig.texture(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, c_left.data(), 4U,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const auto out_b = rig.texture(DXGI_FORMAT_R8G8B8A8_UNORM, width, height, c_right.data(), 4U,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    const auto eyes = rig.texture(DXGI_FORMAT_R8G8B8A8_UNORM, width * 2U, height, both.data(), 4U, D3D12_RESOURCE_FLAG_NONE,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    check(depth_a && depth_b && mv && out_a && out_b && eyes, "D3D12 test textures");
    if (!depth_a || !depth_b || !mv || !out_a || !out_b || !eyes) return;
    rig.submit();
    rig.wait();
    rig.reset();

    // The renderer initializes the private passes asynchronously. The scripted
    // pair below supplies only two frames, so wait before sending either eye.
    if (!wait_for_d3d12_eye_identity(rig.device.Get())) return;

    const auto evaluation = [&](DlssViewId view, ID3D12Resource* depth, ID3D12Resource* output) {
        EyeIdentityGpuEvaluation12 e{};
        e.list = rig.list.Get();
        e.view = view;
        e.depth = depth;
        e.render_width = width; e.render_height = height;
        e.motion = mv.Get();
        e.mv_width = width; e.mv_height = height;
        e.mv_scale_x = e.mv_scale_y = 1.F;
        e.output = output;
        e.output_width = width; e.output_height = height;
        eye_identity_gpu12_evaluation(e);
    };
    const auto disparity = counter("depth_disparity", "unassigned");
    const auto thumbnails = counter("thumbnail_match", "unassigned");
    const auto votes = counter("motion_vector_vote", "abstain");
    constexpr DlssViewId view_a = 0xE1D1001U, view_b = 0xE1D1002U;
    // Frame 1, then the submitted eye images, then frame 2.
    evaluation(view_a, depth_a.Get(), out_a.Get());
    evaluation(view_b, depth_b.Get(), out_b.Get());
    eye_identity_gpu12_submission(eyes.Get(), rig.queue.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, 0U, 0U,
        0.F, 0.F, 0.5F, 1.F);
    eye_identity_gpu12_submission(eyes.Get(), rig.queue.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, 1U, 0U,
        0.5F, 0.F, 1.F, 1.F);
    evaluation(view_a, depth_a.Get(), out_a.Get());
    evaluation(view_b, depth_b.Get(), out_b.Get());
    rig.submit();
    eye_identity_gpu12_submitted(rig.queue.Get(), rig.list.Get());
    eye_identity_gpu12_collect(); // Signals the recorded work's fence.
    rig.wait();
    Sleep(450); // Results are final once nothing is pending after 400 ms.
    eye_identity_gpu12_collect();
    check(counter("depth_disparity", "unassigned") == disparity + 1U, "D3D12 depth disparity decides a stereo pair");
    check(counter("thumbnail_match", "unassigned") == thumbnails + 1U,
        "D3D12 thumbnails match the submitted eye images");
    check(counter("motion_vector_vote", "abstain") == votes + 2U, "D3D12 equal motion vectors abstain for both views");
    check(rig.device->GetDeviceRemovedReason() == S_OK, "D3D12 device survives the eye identity passes");
    const auto& cost = eye_identity_gpu_costs[0];
    check(cost.cycles.load() == 1U && cost.results.load() == 1U && cost.record_calls.load() == 6U &&
        cost.decode_calls.load() == 1U && cost.private_bytes.load() > 0U, "D3D12 cost counters follow the cycle");
    check(cost.gpu_samples.load() == 1U && cost.gpu_ns.load() > 0U, "D3D12 GPU time covers every recorded pass");
    const auto summary = eye_identity_shadow_summary();
    check(summary.find("gpu_cost d3d12 cycles=1") != std::string::npos &&
        summary.find("gpu_cost d3d11 cycles=") != std::string::npos, "GPU costs appear in the shadow summary");
    check(rig.debug_errors() == 0U, "D3D12 debug layer reports no errors for the eye identity passes");

    // The graphics observer hooks Reset and ExecuteCommandLists and calls back
    // into the module, also for the module's own capture list, recorded while
    // it holds its lock. That once ended the game through std::terminate.
    hook_observer(rig.list.Get(), rig.queue.Get());
    Sleep(800); // The next cycle may start 750 ms after the last one.
    rig.reset();
    const auto thumbnails_again = counter("thumbnail_match", "unassigned");
    evaluation(view_a, depth_a.Get(), out_a.Get());
    evaluation(view_b, depth_b.Get(), out_b.Get());
    const auto resets_before = observed_resets;
    eye_identity_gpu12_submission(eyes.Get(), rig.queue.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, 0U, 0U,
        0.F, 0.F, 0.5F, 1.F);
    eye_identity_gpu12_submission(eyes.Get(), rig.queue.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, 1U, 0U,
        0.5F, 0.F, 1.F, 1.F);
    check(observed_resets >= resets_before + 2U, "the hooks see the module's own capture lists");
    evaluation(view_a, depth_a.Get(), out_a.Get());
    evaluation(view_b, depth_b.Get(), out_b.Get());
    rig.submit();
    rig.wait();
    Sleep(450);
    eye_identity_gpu12_collect();
    unhook_observer();
    check(!eye_identity_gpu12_disabled(), "re-entry from the observer hooks is ignored, not an error");
    check(counter("thumbnail_match", "unassigned") == thumbnails_again + 1U,
        "D3D12 thumbnails still match under the observer hooks");
    check(rig.device->GetDeviceRemovedReason() == S_OK && rig.debug_errors() == 0U,
        "D3D12 device survives the passes under the observer hooks");
}

// A removed device turns the D3D12 passes off for good, without throwing.
void d3d12_device_removed() {
    D3D12Rig rig;
    ComPtr<ID3D12Device5> device5;
    if (!rig.create() || FAILED(rig.device.As(&device5))) {
        check(false, "D3D12 WARP device for the removal test");
        return;
    }
    const std::vector<float> z(static_cast<std::size_t>(width) * height, 0.5F);
    const auto depth = rig.texture(DXGI_FORMAT_R32_TYPELESS, width, height, z.data(), 4U, D3D12_RESOURCE_FLAG_NONE,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    rig.submit();
    rig.wait();
    rig.reset();
    Sleep(800);
    if (!wait_for_d3d12_eye_identity(rig.device.Get())) return;
    device5->RemoveDevice();
    EyeIdentityGpuEvaluation12 e{};
    e.list = rig.list.Get();
    e.view = 0xE1D1003U;
    e.depth = depth.Get();
    e.render_width = width; e.render_height = height;
    e.output_width = width; e.output_height = height;
    eye_identity_gpu12_evaluation(e);
    eye_identity_gpu12_collect();
    check(eye_identity_gpu12_disabled(), "a removed device turns the D3D12 passes off");
    eye_identity_gpu12_evaluation(e); // Returns at once once off.
    eye_identity_gpu12_reset_for_tests();
}
} // namespace

int run_eye_identity_gpu_tests() {
    d3d11_depth_disparity();
    d3d12_signals();
    d3d12_device_removed();
    std::cout << eye_identity_gpu_cost_summary() << '\n'; // WARP costs, for reference only
    if (!failures) std::cout << "Shadow eye identity GPU tests passed\n";
    return failures ? 1 : 0;
}

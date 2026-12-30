#include "overlay.hpp"
#include "menu.hpp"
#include "overlay_input.hpp"
#include "overlay_diagnostics.hpp"
#include "version.h"
#include "openvr_menu.hpp"
#include "menu_backend.hpp"
#include "menu_cursor_draw.hpp"
#include "../shared/openxr_menu_bridge.hpp"
#include "../shared/openxr_menu_shared11.hpp"
void report_openxr_menu_diagnostic(const char* message) noexcept {
    const auto host = GetModuleHandleW(L"CheekyFoveatedDLSSHost.dll");
    const auto report = host ? reinterpret_cast<CheekyOpenXRMenuDiagnosticFn>(
        GetProcAddress(host, "CheekyOpenXRMenuLogDiagnostic")) : nullptr;
    if (report) report(message);
}
#include <Windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <backends/imgui_impl_dx11.h>
#include <backends/imgui_impl_dx12.h>
#include <backends/imgui_impl_win32.h>
#include "../third_party/openvr/include/openvr.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <limits>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
thread_local int cheeky_overlay_color_mode{};
#ifdef CHEEKY_OVERLAY_TEST_DESKTOP
extern bool cheeky_overlay_test_foreground(HWND);
#endif

namespace cheeky::standalone {
namespace {
using Microsoft::WRL::ComPtr;
constexpr UINT descriptor_count = 64;
constexpr float headset_distance = 1.5f;
constexpr float headset_circumference = 6.28318530718f * 3.0f; // Gentle 3 m curve radius.
constexpr float headset_max_curvature = 1.0f / 3.0f; // At most 120 degrees of curvature.
constexpr GUID overlay_metadata_guid{0x9dbb7074, 0x42a8, 0x4bca, {0xb4, 0x4e, 0x3e, 0xc2, 0x55, 0xd5, 0x7a, 0x18}};
struct ChainMetadata { std::uint64_t identity{}; DXGI_COLOR_SPACE_TYPE color_space{}; };
std::atomic<std::uint64_t> chain_sequence{};
std::atomic<const char*> status{"Waiting for a supported foreground swap chain"};

ChainMetadata chain_metadata(IDXGISwapChain* swapchain, DXGI_FORMAT format) {
    ChainMetadata result; UINT size = sizeof(result);
    if (SUCCEEDED(swapchain->GetPrivateData(overlay_metadata_guid, &size, &result)) && size == sizeof(result) && result.identity) return result;
    result.identity = ++chain_sequence;
    result.color_space = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    swapchain->SetPrivateData(overlay_metadata_guid, sizeof(result), &result);
    return result;
}

int shader_color_mode(DXGI_COLOR_SPACE_TYPE space, DXGI_FORMAT format) {
    return space == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? 2 :
        space == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 ? 1 :
        format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? 3 : 0;
}

void set_status(const char* text) {
    if (status.exchange(text) != text) {
        OutputDebugStringA("[Cheeky overlay] ");
        OutputDebugStringA(text);
        OutputDebugStringA("\n");
    }
}

struct Frame {
    ComPtr<ID3D12CommandAllocator> allocator;
    std::uint64_t fence_value{};
};
struct Renderer {
    Menu menu;
    IDXGISwapChain* swapchain{}; // Identity only; never prevents game destruction.
    HWND window{};
    InputState* input{};
    ImGuiContext* context{};
    bool win32_ready{}, gpu_ready{}, dx12{}, poisoned{};
    bool menu_was_open{};
    DXGI_FORMAT format{};
    DXGI_COLOR_SPACE_TYPE color_space{};
    std::uint64_t chain_identity{};
    UINT width{}, height{};
    UINT framebuffer_width{}, framebuffer_height{};
    ULONGLONG last_present{};
    ULONGLONG input_log_tick{};
    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D11DeviceContext> context11;
    ComPtr<ID3D11DeviceContext1> context11_state;
    ComPtr<ID3DDeviceContextState> isolated11;
    ComPtr<ID3D11Multithread> headset_protection11;
    const void* headset_session11{};
    ComPtr<ID3D12Device> device12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12DescriptorHeap> rtv_heap, srv_heap;
    ComPtr<ID3D12GraphicsCommandList> command_list;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D11Texture2D> headset_texture11;
    ComPtr<ID3D11RenderTargetView> headset_rtv11;
    cheeky::xr_menu::SharedTexture11 xr_shared11;
    ComPtr<ID3D12Resource> headset_texture12;
    MenuHeadsetDrawData headset_draw_data;
    ImDrawData* headset_draw{};
    vr::IVROverlay* vr_overlay{};
    bool xr_menu_owner{};
    vr::IVRSystem* vr_system{};
    vr::VROverlayHandle_t vr_handle{vr::k_ulOverlayHandleInvalid};
    std::uint32_t vr_token{};
    ULONGLONG next_vr_probe{};
    unsigned vr_buttons{};
    bool xr_pointer_active{}, xr_pointer_down{};
    float xr_pointer_x{}, xr_pointer_y{};
    ImVec2 vr_pointer{};
    bool vr_pointer_valid{};
    float vr_mouse_height{};
    vr::HmdMatrix34_t vr_canvas_origin{};
    float vr_meters_per_pixel{};
    bool vr_canvas_anchored{};
    bool vr_geometry_configured{};
    ImVec2 vr_geometry_display{}, vr_geometry_scale{};
    std::vector<ComPtr<ID3D12Resource>> buffers;
    std::vector<Frame> frames;
    std::array<bool, descriptor_count> descriptors{};
    UINT srv_stride{}, rtv_stride{};
    std::uint64_t serial{}, fence_value{};
    HANDLE fence_event{};
};
struct State {
    std::mutex mutex;
    std::unique_ptr<Renderer> renderer;
    ULONGLONG xr_last_request{};
    std::mutex xr_inputs_mutex; // Never held across rendering or GPU submission.
    MenuPointerQueue xr_inputs;
    std::atomic<ULONGLONG> live_cursor_tick{}, desktop_activity{};
    std::atomic<HWND> cursor_window{};
    std::atomic<bool> cursor_open{}, cursor_controllers{true}, cursor_raw{};
    std::atomic<float> cursor_u{}, cursor_v{};
    void clear_xr_inputs() { std::lock_guard lock(xr_inputs_mutex); xr_inputs = {}; }
    void push_xr_input(MenuPointer event) { std::lock_guard lock(xr_inputs_mutex); xr_inputs.push(event); }
    bool pop_xr_input(MenuPointer& event) {
        std::lock_guard lock(xr_inputs_mutex);
        if (!xr_inputs.count) return false;
        event = xr_inputs.pop(); return true;
    }
    unsigned xr_input_count() { std::lock_guard lock(xr_inputs_mutex); return xr_inputs.count; }
};
State& state() { static auto* value = new State; return *value; }

struct ContextScope {
    ImGuiContext* previous{ImGui::GetCurrentContext()};
    explicit ContextScope(ImGuiContext* context) { ImGui::SetCurrentContext(context); }
    ~ContextScope() { ImGui::SetCurrentContext(previous); }
};

struct D3D11ContextLock {
    ID3D11Multithread* protection;
    explicit D3D11ContextLock(ID3D11Multithread* value) : protection(value) {
        if (protection) protection->Enter();
    }
    ~D3D11ContextLock() { if (protection) protection->Leave(); }
};

bool drain(Renderer& r) {
    if (!r.queue || !r.fence) return true;
    if (FAILED(r.device12->GetDeviceRemovedReason())) return true;
    // Signaling now also fences any texture upload performed by the backend.
    const auto value = ++r.fence_value;
    if (FAILED(r.queue->Signal(r.fence.Get(), value))) return false;
    if (r.fence->GetCompletedValue() >= value) return true;
    if (!r.fence_event || FAILED(r.fence->SetEventOnCompletion(value, r.fence_event))) return false;
    if (WaitForSingleObject(r.fence_event, 2000) != WAIT_OBJECT_0) {
        set_status("GPU timeout: overlay resources retained until a safe retry");
        return false;
    }
    return true;
}

bool destroy_renderer(std::unique_ptr<Renderer>& renderer) {
    if (!renderer) return true;
    auto& r = *renderer;
    if (r.input) { r.input->enabled = false; r.input->open = false; restore_cursor(*r.input, true); }
    if (!drain(r)) return false;
    if (r.vr_overlay && r.vr_handle != vr::k_ulOverlayHandleInvalid &&
        r.vr_token && GetModuleHandleW(L"openvr_api.dll")) {
        auto token = reinterpret_cast<std::uint32_t (*)()>(GetProcAddress(GetModuleHandleW(L"openvr_api.dll"), "VR_GetInitToken"));
        if (token && token() == r.vr_token) r.vr_overlay->DestroyOverlay(r.vr_handle);
    }
    const auto old = ImGui::GetCurrentContext();
    if (r.context) {
        ImGui::SetCurrentContext(r.context);
        if (r.gpu_ready) {
            if (r.dx12) ImGui_ImplDX12_Shutdown(); else ImGui_ImplDX11_Shutdown();
        }
        if (r.win32_ready) ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext(r.context);
        ImGui::SetCurrentContext(old == r.context ? nullptr : old);
    }
    if (r.fence_event) CloseHandle(r.fence_event);
    renderer.reset();
    return true;
}

bool supported_surface(DXGI_COLOR_SPACE_TYPE space, DXGI_FORMAT format) {
    if (space != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 && space != DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 &&
        space != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
        set_status("Overlay unavailable for this presentation color space");
        return false;
    }
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R16G16B16A16_FLOAT: return true;
    default: set_status("Overlay unavailable for this swap-chain format"); return false;
    }
}

bool initialize_context11(Renderer& r) {
    r.device11->GetImmediateContext(&r.context11);
    ComPtr<ID3D11Device1> device1;
    if (FAILED(r.device11.As(&device1)) || FAILED(r.context11.As(&r.context11_state))) {
        set_status("Overlay needs D3D11.1 context-state isolation"); return false;
    }
    const auto feature = (std::min)(r.device11->GetFeatureLevel(), D3D_FEATURE_LEVEL_11_1);
    const UINT flags = r.device11->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED : 0;
    if (FAILED(device1->CreateDeviceContextState(flags, &feature, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr, &r.isolated11))) {
        set_status("Unable to isolate the overlay from the D3D11 game pipeline"); return false;
    }
    return true;
}

bool initialize_menu_backend(Renderer& r) {
    ContextScope scope(nullptr);
    r.context = ImGui::CreateContext();
    ImGui::SetCurrentContext(r.context);
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr; io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
    ImGui::StyleColorsDark();
    r.win32_ready = ImGui_ImplWin32_Init(r.window);
    if (!r.win32_ready) return false;
    if (r.dx12) {
        ImGui_ImplDX12_InitInfo info;
        info.Device = r.device12.Get(); info.CommandQueue = r.queue.Get();
        info.NumFramesInFlight = static_cast<int>(r.frames.size()); info.RTVFormat = r.format;
        info.SrvDescriptorHeap = r.srv_heap.Get(); info.UserData = &r;
        info.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
            auto& renderer = *static_cast<Renderer*>(info->UserData);
            for (UINT index = 0; index < descriptor_count; ++index) if (!renderer.descriptors[index]) {
                renderer.descriptors[index] = true;
                *cpu = renderer.srv_heap->GetCPUDescriptorHandleForHeapStart(); cpu->ptr += SIZE_T(index) * renderer.srv_stride;
                *gpu = renderer.srv_heap->GetGPUDescriptorHandleForHeapStart(); gpu->ptr += UINT64(index) * renderer.srv_stride;
                return;
            }
            // Only the built-in font is used; a fixed 64-descriptor pool leaves
            // ample room for atlas growth without sharing the game's heap.
            *cpu = {}; *gpu = {}; renderer.poisoned = true;
        };
        info.SrvDescriptorFreeFn = [](ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) {
            auto& renderer = *static_cast<Renderer*>(info->UserData);
            const auto base = renderer.srv_heap->GetCPUDescriptorHandleForHeapStart().ptr;
            if (cpu.ptr >= base && renderer.srv_stride) {
                const auto index = (cpu.ptr - base) / renderer.srv_stride;
                if (index < descriptor_count) renderer.descriptors[index] = false;
            }
        };
        r.gpu_ready = ImGui_ImplDX12_Init(&info);
    } else r.gpu_ready = ImGui_ImplDX11_Init(r.device11.Get(), r.context11.Get());
    if (!r.gpu_ready) return false;
    // Backend NewFrame asserts if first-time device-object creation fails.
    // Create explicitly here so allocation/compiler failures remain contained.
    if (!(r.dx12 ? ImGui_ImplDX12_CreateDeviceObjects() : ImGui_ImplDX11_CreateDeviceObjects())) {
        set_status("Unable to create overlay GPU shaders/resources"); return false;
    }
    r.input = attach_input(r.window);
    if (!r.input) { set_status("Unable to install the menu input handler"); return false; }
    static std::atomic_flag initialized{};
    if (!initialized.test_and_set(std::memory_order_relaxed))
        log_overlay_diagnostic("STARTUP milestone=overlay_initialized");
    set_status(r.headset_session11 ? "OpenXR headset menu ready (D3D11)" : "Menu ready (SDR, scRGB and HDR10)");
    return true;
}

bool initialize(Renderer& r, IDXGISwapChain* swapchain, ID3D12CommandQueue* queue, const DXGI_SWAP_CHAIN_DESC& desc, ChainMetadata metadata) {
    // Every early failure must replace the startup message. Otherwise resource
    // failures look indistinguishable from a window that never gained focus.
    set_status("Overlay initialization failed while creating graphics resources");
    r.swapchain = swapchain; r.window = desc.OutputWindow;
    r.color_space = metadata.color_space; r.chain_identity = metadata.identity;
    cheeky_overlay_color_mode = shader_color_mode(r.color_space, desc.BufferDesc.Format);
    r.width = desc.BufferDesc.Width; r.height = desc.BufferDesc.Height; r.format = desc.BufferDesc.Format;
    if (FAILED(swapchain->GetDevice(IID_PPV_ARGS(&r.device11)))) {
        r.dx12 = true;
        if (!queue || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
            FAILED(swapchain->GetDevice(IID_PPV_ARGS(&r.device12)))) {
            set_status("D3D12 overlay waiting for the swap chain's direct command queue"); return false;
        }
        ComPtr<ID3D12Device> queue_device;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(&queue_device))) || queue_device.Get() != r.device12.Get()) {
            set_status("D3D12 overlay rejected a queue from another device"); return false;
        }
        ComPtr<IDXGISwapChain3> swapchain3;
        if (FAILED(swapchain->QueryInterface(IID_PPV_ARGS(&swapchain3))) || !desc.BufferCount || desc.BufferCount > 16) return false;
        r.queue = queue;
        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; heap.NumDescriptors = desc.BufferCount + 1;
        if (FAILED(r.device12->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&r.rtv_heap)))) return false;
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; heap.NumDescriptors = descriptor_count; heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(r.device12->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&r.srv_heap)))) return false;
        r.rtv_stride = r.device12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        r.srv_stride = r.device12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        r.frames.resize(desc.BufferCount); r.buffers.resize(desc.BufferCount);
        auto handle = r.rtv_heap->GetCPUDescriptorHandleForHeapStart();
        for (UINT index = 0; index < desc.BufferCount; ++index) {
            if (FAILED(swapchain->GetBuffer(index, IID_PPV_ARGS(&r.buffers[index]))) ||
                FAILED(r.device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&r.frames[index].allocator)))) return false;
            r.device12->CreateRenderTargetView(r.buffers[index].Get(), nullptr, handle);
            handle.ptr += r.rtv_stride;
        }
        const auto backbuffer = r.buffers.front()->GetDesc();
        r.framebuffer_width = static_cast<UINT>(backbuffer.Width); r.framebuffer_height = backbuffer.Height;
        if (FAILED(r.device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.frames.front().allocator.Get(), nullptr, IID_PPV_ARGS(&r.command_list))) ||
            FAILED(r.command_list->Close()) || FAILED(r.device12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&r.fence)))) return false;
        r.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!r.fence_event) return false;
    } else {
        ComPtr<ID3D11Texture2D> backbuffer;
        if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) return false;
        D3D11_TEXTURE2D_DESC backbuffer_desc{}; backbuffer->GetDesc(&backbuffer_desc);
        r.framebuffer_width = backbuffer_desc.Width; r.framebuffer_height = backbuffer_desc.Height;
        if (!initialize_context11(r)) return false;
    }
    return initialize_menu_backend(r);
}

bool prepare_headset_texture(Renderer& r) {
    if (r.dx12 && !r.headset_texture12) {
        D3D12_RESOURCE_DESC texture{};
        texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texture.Width = r.framebuffer_width;
        texture.Height = r.framebuffer_height;
        texture.DepthOrArraySize = 1;
        texture.MipLevels = 1;
        texture.Format = r.format;
        texture.SampleDesc.Count = 1;
        texture.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        if (FAILED(r.device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r.headset_texture12)))) return false;
        auto target = r.rtv_heap->GetCPUDescriptorHandleForHeapStart();
        target.ptr += SIZE_T(r.buffers.size()) * r.rtv_stride;
        r.device12->CreateRenderTargetView(r.headset_texture12.Get(), nullptr, target);
    } else if (!r.dx12 && !r.headset_texture11) {
        D3D11_TEXTURE2D_DESC texture{};
        texture.Width = r.framebuffer_width;
        texture.Height = r.framebuffer_height;
        texture.MipLevels = texture.ArraySize = 1;
        texture.Format = r.format;
        texture.SampleDesc.Count = 1;
        texture.Usage = D3D11_USAGE_DEFAULT;
        texture.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> target;
        if (FAILED(r.device11->CreateTexture2D(&texture, nullptr, &target)) ||
            FAILED(r.device11->CreateRenderTargetView(target.Get(), nullptr, &r.headset_rtv11))) return false;
        r.headset_texture11 = std::move(target);
    }
    return true;
}

// Join the game's existing OpenVR session. Never initialize a second session:
// native games and bridge mods own the lifetime of openvr_api.dll.
void hide_headset(Renderer& r);
bool prepare_headset(Renderer& r) {
    const auto now = GetTickCount64();
    const auto module = GetModuleHandleW(L"openvr_api.dll");
    const bool openxr = GetModuleHandleW(L"CheekyOpenXRLayer.dll") != nullptr;
    if (openxr_menu_owns(r.xr_menu_owner, openxr, now, state().xr_last_request)) {
        if (!r.xr_menu_owner) {
            hide_headset(r);
            r.xr_menu_owner = true;
            set_status("Headset menu backend: OpenXR exclusively (OpenVR publishing disabled)");
        }
        return prepare_headset_texture(r);
    }
    if (!module && !openxr) return false;
    if (!module) return prepare_headset_texture(r);
    const auto token_fn = reinterpret_cast<std::uint32_t (*)()>(GetProcAddress(module, "VR_GetInitToken"));
    if (!token_fn || !token_fn()) return openxr && prepare_headset_texture(r);
    if (r.vr_overlay && r.vr_system && r.vr_token == token_fn() && r.vr_handle != vr::k_ulOverlayHandleInvalid &&
        (r.dx12 ? bool(r.headset_texture12) : bool(r.headset_texture11))) return true;
    if (now < r.next_vr_probe) return openxr && prepare_headset_texture(r);
    r.next_vr_probe = now + 1000;
    const auto valid_fn = reinterpret_cast<bool (*)(const char*)>(GetProcAddress(module, "VR_IsInterfaceVersionValid"));
    const auto get_fn = reinterpret_cast<void* (*)(const char*, vr::EVRInitError*)>(GetProcAddress(module, "VR_GetGenericInterface"));
    if (!valid_fn || !get_fn) return openxr && prepare_headset_texture(r);
    const auto token = token_fn();
    if (r.vr_token != token) {
        r.vr_overlay = nullptr;
        r.vr_system = nullptr;
        r.vr_canvas_anchored = false;
        r.vr_geometry_configured = false;
        r.vr_handle = vr::k_ulOverlayHandleInvalid;
        r.vr_token = token;
    }
    if (!r.vr_overlay) {
        if (!valid_fn(vr::IVROverlay_Version)) return openxr && prepare_headset_texture(r);
        vr::EVRInitError error{};
        r.vr_overlay = static_cast<vr::IVROverlay*>(get_fn(vr::IVROverlay_Version, &error));
        if (!r.vr_overlay || error != vr::VRInitError_None) { r.vr_overlay = nullptr; return openxr && prepare_headset_texture(r); }
    }
    if (!r.vr_system) {
        if (!valid_fn(vr::IVRSystem_Version)) return openxr && prepare_headset_texture(r);
        vr::EVRInitError error{};
        r.vr_system = static_cast<vr::IVRSystem*>(get_fn(vr::IVRSystem_Version, &error));
        if (!r.vr_system || error != vr::VRInitError_None) { r.vr_system = nullptr; return openxr && prepare_headset_texture(r); }
    }
    if (r.vr_handle == vr::k_ulOverlayHandleInvalid) {
        const auto key = cheeky::openvr_menu_key(GetCurrentProcessId());
        if (r.vr_overlay->CreateOverlay(key.c_str(), "Cheeky Foveated DLSS", &r.vr_handle) != vr::VROverlayError_None) {
            r.vr_handle = vr::k_ulOverlayHandleInvalid;
            return openxr && prepare_headset_texture(r);
        }
        const vr::VRTextureBounds_t bounds{0, 0, 1, 1};
        r.vr_overlay->SetOverlayTextureBounds(r.vr_handle, &bounds);
        r.vr_overlay->SetOverlayInputMethod(r.vr_handle, vr::VROverlayInputMethod_Mouse);
        r.vr_overlay->SetOverlayFlag(r.vr_handle, vr::VROverlayFlags_MakeOverlaysInteractiveIfVisible, true);
        r.vr_overlay->SetOverlayFlag(r.vr_handle, vr::VROverlayFlags_SendVRDiscreteScrollEvents, true);
        r.vr_overlay->SetOverlayFlag(r.vr_handle, vr::VROverlayFlags_EnableClickStabilization, true);
        r.vr_overlay->SetOverlayFlag(r.vr_handle, vr::VROverlayFlags_IsPremultiplied, true);
    }
    return prepare_headset_texture(r);
}

void release_headset_input(Renderer& r) {
    for (unsigned button = 0; button < 3; ++button)
        if (r.vr_buttons & (1U << button)) ImGui::GetIO().AddMouseButtonEvent(button, false);
    r.vr_buttons = 0;
    r.vr_pointer_valid = false;
}

void poll_headset_input(Renderer& r, bool ready, int desktop_events_begin) {
    if (!ready || r.xr_menu_owner || !r.vr_overlay) { release_headset_input(r); return; }
    if (!r.input->headset_pointer) {
        // Desktop-only menu input. Drain SteamVR's queue so re-enabling does not replay stale clicks.
        vr::VREvent_t event{};
        while (r.vr_overlay->PollNextOverlayEvent(r.vr_handle, &event, sizeof(event))) {}
        release_headset_input(r); return;
    }
    auto& io = ImGui::GetIO();
    // A click can already be queued even if SteamVR's current hover query no
    // longer targets us. Decide pointer ownership from the whole event batch.
    std::array<vr::VREvent_t, 128> batch{};
    unsigned event_count{};
    bool controller_input = r.vr_buttons || r.vr_overlay->IsHoverTargetOverlay(r.vr_handle);
    while (event_count < batch.size() && r.vr_overlay->PollNextOverlayEvent(r.vr_handle, &batch[event_count], sizeof(vr::VREvent_t))) {
        const auto type = batch[event_count++].eventType;
        controller_input |= type == vr::VREvent_MouseMove || type == vr::VREvent_MouseButtonDown ||
            type == vr::VREvent_MouseButtonUp || type == vr::VREvent_ScrollDiscrete;
    }
    if (controller_input) {
        // Win32's queued/fallback cursor and the laser must not both move the
        // same drag. Keep earlier pending VR events (ImGui may trickle them),
        // and discard only desktop pointer events queued during this frame.
        discard_desktop_pointer_events(desktop_events_begin);
    }
    // Poll only this overlay's queue, leaving the game's event queue untouched.
    for (unsigned count = 0; count < event_count; ++count) {
        const auto& event = batch[count];
        switch (event.eventType) {
        case vr::VREvent_MouseMove:
            if (std::isfinite(event.data.mouse.x) && std::isfinite(event.data.mouse.y) && r.vr_mouse_height > 0) {
                // The fixed canvas maps directly to desktop client coordinates.
                // OpenVR's texture origin is bottom-left; ImGui's is top-left.
                r.vr_pointer = ImVec2(event.data.mouse.x, r.vr_mouse_height - event.data.mouse.y);
                r.vr_pointer_valid = true;
                io.AddMousePosEvent(r.vr_pointer.x, r.vr_pointer.y);
            }
            break;
        case vr::VREvent_MouseButtonDown:
        case vr::VREvent_MouseButtonUp: {
            const bool down = event.eventType == vr::VREvent_MouseButtonDown;
            const unsigned masks[]{vr::VRMouseButton_Left, vr::VRMouseButton_Right, vr::VRMouseButton_Middle};
            for (unsigned button = 0; button < 3; ++button) if (event.data.mouse.button & masks[button]) {
                if (down) r.vr_buttons |= 1U << button;
                else r.vr_buttons &= ~(1U << button);
                if (r.vr_pointer_valid) io.AddMousePosEvent(r.vr_pointer.x, r.vr_pointer.y);
                io.AddMouseButtonEvent(button, down);
            }
            break;
        }
        case vr::VREvent_ScrollDiscrete:
            if (std::isfinite(event.data.scroll.xdelta) && std::isfinite(event.data.scroll.ydelta))
                io.AddMouseWheelEvent(event.data.scroll.xdelta, event.data.scroll.ydelta);
            break;
        case vr::VREvent_FocusLeave:
        case vr::VREvent_OverlayHidden:
            release_headset_input(r);
            break;
        default: break;
        }
    }
    // Win32 can enqueue the stationary desktop cursor each frame. Keep the
    // VR cursor steady while pointing at the panel; pointing away restores mouse.
    if (r.vr_pointer_valid && (r.vr_buttons || r.vr_overlay->IsHoverTargetOverlay(r.vr_handle)))
        io.AddMousePosEvent(r.vr_pointer.x, r.vr_pointer.y);
}

void publish_headset(Renderer& r) {
    if (r.xr_menu_owner) return;
    if (!r.vr_overlay || !r.vr_system || r.vr_handle == vr::k_ulOverlayHandleInvalid) return;
    const auto display = ImGui::GetIO().DisplaySize;
    if (display.x <= 0 || display.y <= 0) return;
    if (!r.vr_canvas_anchored) {
        vr::TrackedDevicePose_t head{};
        r.vr_system->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0, &head, 1);
        if (!head.bPoseIsValid || !head.bDeviceIsConnected) return;
        // Place the desktop canvas once, independently of the menu position or
        // size. Its center is 1.5 m ahead, with a gentle curve toward the sides.
        // Pixel coordinates still match the desktop canvas.
        // Hiding/reopening the menu preserves this room-fixed placement.
        r.vr_canvas_origin = head.mDeviceToAbsoluteTracking;
        // Preserve the usual menu size until an ultrawide canvas would exceed
        // the wrap limit, then scale the canvas down enough to avoid overlap.
        r.vr_meters_per_pixel = (std::min)(cheeky_menu_meters_per_pixel,
            headset_circumference * headset_max_curvature / display.x);
        const float x = -display.x * 0.5f * r.vr_meters_per_pixel;
        const float y = display.y * 0.5f * r.vr_meters_per_pixel;
        for (unsigned row = 0; row < 3; ++row)
            r.vr_canvas_origin.m[row][3] += head.mDeviceToAbsoluteTracking.m[row][0] * x +
                head.mDeviceToAbsoluteTracking.m[row][1] * y - head.mDeviceToAbsoluteTracking.m[row][2] * headset_distance;
        r.vr_canvas_anchored = true;
        r.vr_geometry_configured = false;
    }
    const auto scale = ImGui::GetIO().DisplayFramebufferScale;
    if (!r.vr_geometry_configured || display.x != r.vr_geometry_display.x || display.y != r.vr_geometry_display.y ||
        scale.x != r.vr_geometry_scale.x || scale.y != r.vr_geometry_scale.y) {
        auto position = r.vr_canvas_origin;
        for (unsigned row = 0; row < 3; ++row)
            position.m[row][3] += position.m[row][0] * display.x * 0.5f * r.vr_meters_per_pixel -
                position.m[row][1] * display.y * 0.5f * r.vr_meters_per_pixel;
        r.vr_overlay->SetOverlayTransformAbsolute(r.vr_handle, vr::TrackingUniverseStanding, &position);
        const float canvas_width = display.x * r.vr_meters_per_pixel;
        r.vr_overlay->SetOverlayWidthInMeters(r.vr_handle, canvas_width);
        // OpenVR curvature is the fraction of a complete cylinder. The runtime
        // handles laser intersections with the curved surface in the same UI pixels.
        const float curvature = (std::min)(canvas_width / headset_circumference, headset_max_curvature);
        if (r.vr_overlay->SetOverlayCurvature(r.vr_handle, curvature) != vr::VROverlayError_None) {
            r.vr_overlay->SetOverlayCurvature(r.vr_handle, 0);
            set_status("SteamVR curvature unavailable; using the flat menu surface");
        }
        // VR mirror textures can differ in aspect from the desktop client area.
        if (scale.x > 0 && scale.y > 0) r.vr_overlay->SetOverlayTexelAspect(r.vr_handle, scale.y / scale.x);
        const vr::HmdVector2_t mouse_scale{{display.x, display.y}};
        r.vr_overlay->SetOverlayMouseScale(r.vr_handle, &mouse_scale);
        r.vr_mouse_height = display.y;
        // Geometry remains unchanged during normal frames/clicks/drags. Only the
        // texture needs publishing every frame; repeated curvature setters are unnecessary.
        r.vr_geometry_display = display;
        r.vr_geometry_scale = scale;
        r.vr_geometry_configured = true;
    }
    vr::D3D12TextureData_t texture12{r.headset_texture12.Get(), r.queue.Get(), 0};
    vr::Texture_t texture{r.dx12 ? static_cast<void*>(&texture12) : static_cast<void*>(r.headset_texture11.Get()),
        r.dx12 ? vr::TextureType_DirectX12 : vr::TextureType_DirectX, vr::ColorSpace_Auto};
    if (r.vr_overlay->SetOverlayTexture(r.vr_handle, &texture) == vr::VROverlayError_None)
        r.vr_overlay->ShowOverlay(r.vr_handle);
}

void hide_headset(Renderer& r) {
    const auto module = GetModuleHandleW(L"openvr_api.dll");
    const auto token = module ? reinterpret_cast<std::uint32_t (*)()>(GetProcAddress(module, "VR_GetInitToken")) : nullptr;
    if (token && token() == r.vr_token && r.vr_overlay && r.vr_handle != vr::k_ulOverlayHandleInvalid)
        r.vr_overlay->HideOverlay(r.vr_handle);
}

void render11(Renderer& r) {
    ComPtr<ID3D11Texture2D> buffer;
    ComPtr<ID3D11RenderTargetView> target;
    if (r.swapchain && (FAILED(r.swapchain->GetBuffer(0, IID_PPV_ARGS(&buffer))) ||
        FAILED(r.device11->CreateRenderTargetView(buffer.Get(), nullptr, &target)))) return;
    if (!target && !r.headset_rtv11) return;
    D3D11ContextLock lock(r.headset_protection11.Get());
    // The stock backend clears HS/DS/CS without restoring them, and binding
    // our RTV can unbind a game's overlapping SRVs before its backup begins.
    // A separate context state preserves the complete game pipeline, including
    // predication, stream output, UAVs, and all shader stages/resource slots.
    struct RestoreContext {
        ID3D11DeviceContext1* context;
        ComPtr<ID3DDeviceContextState> previous;
        ~RestoreContext() {
            context->ClearState(); // Do not retain the backbuffer across resize.
            context->SwapDeviceContextState(previous.Get(), nullptr);
        }
    } restore{r.context11_state.Get(), {}};
    r.context11_state->SwapDeviceContextState(r.isolated11.Get(), &restore.previous);
    if (target) {
        auto* view = target.Get();
        r.context11->OMSetRenderTargets(1, &view, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    }
    if (r.headset_rtv11) {
        const float clear[]{0, 0, 0, 0};
        r.context11->ClearRenderTargetView(r.headset_rtv11.Get(), clear);
        auto* view = r.headset_rtv11.Get();
        r.context11->OMSetRenderTargets(1, &view, nullptr);
        ImGui_ImplDX11_RenderDrawData(r.headset_draw ? r.headset_draw : ImGui::GetDrawData());
        r.context11->OMSetRenderTargets(0, nullptr, nullptr);
        // Mirror-owned textures may need to cross devices for OpenXR.
        if (r.swapchain && FAILED(r.xr_shared11.publish(r.context11.Get(), r.headset_texture11.Get())))
            set_status("OpenXR menu: shared D3D11 publish failed");
    }
}

void render12(Renderer& r) {
    auto& frame = r.frames[r.serial % r.frames.size()];
    if (r.fence->GetCompletedValue() < frame.fence_value) return;
    ComPtr<IDXGISwapChain3> swapchain3;
    if (FAILED(r.swapchain->QueryInterface(IID_PPV_ARGS(&swapchain3)))) return;
    const auto index = swapchain3->GetCurrentBackBufferIndex();
    if (index >= r.buffers.size()) return;
    if (FAILED(frame.allocator->Reset()) || FAILED(r.command_list->Reset(frame.allocator.Get(), nullptr))) { r.poisoned = true; return; }
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = r.buffers[index].Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    r.command_list->ResourceBarrier(1, &barrier);
    auto target = r.rtv_heap->GetCPUDescriptorHandleForHeapStart(); target.ptr += SIZE_T(index) * r.rtv_stride;
    r.command_list->OMSetRenderTargets(1, &target, FALSE, nullptr);
    auto* heap = r.srv_heap.Get(); r.command_list->SetDescriptorHeaps(1, &heap);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), r.command_list.Get());
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    r.command_list->ResourceBarrier(1, &barrier);
    if (r.headset_texture12) {
        D3D12_RESOURCE_BARRIER headset{};
        headset.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        headset.Transition.pResource = r.headset_texture12.Get();
        headset.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        headset.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        headset.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        r.command_list->ResourceBarrier(1, &headset);
        auto headset_target = r.rtv_heap->GetCPUDescriptorHandleForHeapStart();
        headset_target.ptr += SIZE_T(r.buffers.size()) * r.rtv_stride;
        const float clear[]{0, 0, 0, 0};
        r.command_list->ClearRenderTargetView(headset_target, clear, 0, nullptr);
        r.command_list->OMSetRenderTargets(1, &headset_target, FALSE, nullptr);
        ImGui_ImplDX12_RenderDrawData(r.headset_draw ? r.headset_draw : ImGui::GetDrawData(), r.command_list.Get());
        std::swap(headset.Transition.StateBefore, headset.Transition.StateAfter);
        r.command_list->ResourceBarrier(1, &headset);
    }
    if (FAILED(r.command_list->Close())) { r.poisoned = true; return; }
    ID3D12CommandList* list = r.command_list.Get();
    r.queue->ExecuteCommandLists(1, &list);
    frame.fence_value = ++r.fence_value;
    if (FAILED(r.queue->Signal(r.fence.Get(), frame.fence_value))) r.poisoned = true;
    ++r.serial;
}

void draw_overlay(Renderer& r, State& global, const OverlayRuntime& runtime, ULONGLONG now) {
    r.last_present = now;
    if (r.poisoned) { set_status("Overlay GPU submission failed; waiting for swap-chain reset"); return; }
    // ImGui's texture retirement uses NewFrame counts. Do not age its
    // textures during skipped GPU submissions or its backend ring can
    // retire an atlas still referenced by a queued frame.
    if (r.dx12 && r.fence->GetCompletedValue() < r.frames[r.serial % r.frames.size()].fence_value) return;
    r.input->enabled = true;
    poll_overlay_hotkey(*r.input);
    const bool menu_open = r.input->open.load();
    global.cursor_open = menu_open; global.cursor_window = r.input->window;
    global.cursor_controllers = r.input->headset_pointer.load();
    global.cursor_raw = r.input->raw_pointer_mode.load();
    global.desktop_activity = r.input->desktop_pointer_tick.load();
    if (menu_open != r.menu_was_open) {
        r.menu_was_open = menu_open;
        set_status(menu_open ? "Menu opened" : "Menu closed");
    }
    cheeky_overlay_color_mode = shader_color_mode(r.color_space, r.format);
    ContextScope scope(r.context);
    const int desktop_events_begin = ImGui::GetCurrentContext()->InputEventsQueue.Size;
    process_overlay_input(*r.input, r.vr_buttons | unsigned(r.xr_pointer_down));
    if (!r.input->open) { release_headset_input(r); r.xr_pointer_down = false; r.xr_pointer_active = false; global.clear_xr_inputs(); hide_headset(r); ImGui::GetIO().ClearInputKeys(); ImGui::GetIO().ClearInputMouse(); return; }
    release_cursor(*r.input);
    ImGui::GetIO().MouseDrawCursor = true;
    if (r.dx12) ImGui_ImplDX12_NewFrame(); else ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    apply_desktop_pointer(*r.input, desktop_events_begin);
    if (ImGui::GetIO().DisplaySize.x > 0 && ImGui::GetIO().DisplaySize.y > 0) {
        global.cursor_u = r.input->raw_x / ImGui::GetIO().DisplaySize.x;
        global.cursor_v = r.input->raw_y / ImGui::GetIO().DisplaySize.y;
    }
    set_overlay_framebuffer_scale(r.framebuffer_width, r.framebuffer_height);
    const bool headset_ready = prepare_headset(r);
    poll_headset_input(r, headset_ready, desktop_events_begin);
    if (!r.input->headset_pointer) {
        // Desktop-only menu input: drop OpenXR controller/hand pointer samples.
        global.clear_xr_inputs();
        if (r.xr_pointer_down) ImGui::GetIO().AddMouseButtonEvent(0, false);
        r.xr_pointer_down = r.xr_pointer_active = false;
    }
    MenuPointer pointer;
    if (global.pop_xr_input(pointer)) {
        const bool active = headset_ready && controller_pointer_owns(pointer.active,
            r.xr_pointer_down, pointer.down && !r.xr_pointer_down,
            GetTickCount64(), r.input->desktop_pointer_tick.load(), r.input->desktop_button_down.load());
        if (active) {
            discard_desktop_pointer_events(desktop_events_begin);
            r.xr_pointer_x = pointer.x;
            r.xr_pointer_y = pointer.y;
            ImGui::GetIO().AddFocusEvent(true); // XR focus is independent of desktop focus.
            ImGui::GetIO().AddMousePosEvent(r.xr_pointer_x, r.xr_pointer_y);
        }
        if (r.xr_pointer_down != (active && pointer.down)) {
            r.xr_pointer_down = active && pointer.down;
            ImGui::GetIO().AddMouseButtonEvent(0, r.xr_pointer_down);
        }
        r.xr_pointer_active = active;
    }
    if (r.xr_pointer_active && r.xr_pointer_down)
        ImGui::GetIO().AddMousePosEvent(r.xr_pointer_x, r.xr_pointer_y);
    ImGui::NewFrame();
    bool open=r.input->open.load();
    r.menu.draw(runtime, *r.input, r.headset_session11 ? "OpenXR D3D11" : r.dx12 ? "D3D12" : "D3D11", open);
    // Only the close button writes the atomic; concurrent menu-key input is preserved.
    if(!open){r.input->open=false;restore_cursor(*r.input,true);}
    const auto cursor_tick = global.live_cursor_tick.load();
    const bool separate_cursor = r.xr_menu_owner && cursor_tick && GetTickCount64() - cursor_tick < 250;
    if (separate_cursor) {
        ImGui::GetIO().MouseDrawCursor = false;
        draw_desktop_menu_cursor();
    }
    ImGui::Render();
    r.headset_draw = r.headset_draw_data.prepare(ImGui::GetDrawData(), separate_cursor);
    if (now - r.input_log_tick >= 1000) {
        r.input_log_tick = now;
        const auto& io = ImGui::GetIO();
        char diagnostic[320]{};
        std::snprintf(diagnostic, sizeof(diagnostic),
            "Menu input v5: foreground=%d xr=%d down=%d mouse=%.0f,%.0f display=%.0f,%.0f hovered=%u active=%u queued=%u raw=%d",
            foreground(r.input->window), r.xr_pointer_active, io.MouseDown[0], io.MousePos.x, io.MousePos.y,
            io.DisplaySize.x, io.DisplaySize.y, ImGui::GetCurrentContext()->HoveredId,
            ImGui::GetCurrentContext()->ActiveId, global.xr_input_count(), r.input->raw_pointer_mode.load());
        report_openxr_menu_diagnostic(diagnostic);
    }
    if (r.dx12) render12(r); else render11(r);
    if (GetModuleHandleW(L"CheekyOpenXRLayer.dll") && !r.vr_overlay &&
        GetTickCount64() - global.xr_last_request > 3000)
        set_status("OpenXR layer loaded; no headset-menu frame requests");
    if (headset_ready && !r.poisoned && open) publish_headset(r);
    if (!open) { release_headset_input(r); hide_headset(r); }
}
}

#ifdef CHEEKY_OVERLAY_TEST_DESKTOP
ImGuiContext* overlay_test_context() noexcept {
    auto& global = state();
    std::lock_guard lock(global.mutex);
    return global.renderer ? global.renderer->context : nullptr;
}

bool overlay_test_menu_control(const char* id, float& x, float& y) {
    auto& global = state();
    std::lock_guard lock(global.mutex);
    return global.renderer && global.renderer->menu.find(id, x, y);
}
#endif

void overlay_present(IDXGISwapChain* swapchain, ID3D12CommandQueue* queue, const OverlayRuntime& runtime) noexcept {
    try {
        if (!swapchain || !runtime.attachment || !runtime.snapshot || !runtime.command) return;
        auto& global = state();
        std::unique_lock lock(global.mutex, std::try_to_lock);
        if (!lock.owns_lock()) return;
        DXGI_SWAP_CHAIN_DESC desc{};
        // Do not let an auxiliary chain overwrite the selected menu's status.
        const bool diagnose = !global.renderer || global.renderer->swapchain == swapchain;
        const auto reject = [diagnose](const char* reason) { if (diagnose) set_status(reason); };
        if (FAILED(swapchain->GetDesc(&desc))) {
            reject("Overlay waiting: cannot read swap-chain description"); return;
        }
        if (!IsWindow(desc.OutputWindow)) {
            reject("Overlay waiting: swap chain has no valid desktop window"); return;
        }
        if (!IsWindowVisible(desc.OutputWindow)) {
            reject("Overlay waiting: swap-chain desktop window is hidden"); return;
        }
        // Focus selects the desktop surface, but an established menu stays
        // visible (including its headset texture) while another app is active.
        if (!foreground(desc.OutputWindow) && (!global.renderer || global.renderer->swapchain != swapchain)) {
            reject("Overlay waiting: focus the game's swap-chain desktop window, then press the menu key (F8 by default)"); return;
        }
        if (desc.BufferDesc.Width < 160 || desc.BufferDesc.Height < 100) {
            reject("Overlay waiting: swap-chain dimensions are smaller than 160x100"); return;
        }
        const auto metadata = chain_metadata(swapchain, desc.BufferDesc.Format);
        const auto color_space = metadata.color_space;
        if (!supported_surface(color_space, desc.BufferDesc.Format)) {
            if (global.renderer && global.renderer->input) {
                global.renderer->input->enabled = false;
                restore_cursor(*global.renderer->input, true);
            }
            return;
        }
        const auto now = GetTickCount64();
        if (global.renderer && global.renderer->swapchain != swapchain) {
            // Keep one menu on the main presentation surface. Secondary/movie
            // swap chains do not steal input while the selected one is active.
            if (now - global.renderer->last_present < 1000) return;
            if (!destroy_renderer(global.renderer)) return;
        }
        if (global.renderer && (global.renderer->window != desc.OutputWindow || global.renderer->format != desc.BufferDesc.Format ||
            global.renderer->width != desc.BufferDesc.Width || global.renderer->height != desc.BufferDesc.Height || global.renderer->color_space != color_space || global.renderer->chain_identity != metadata.identity ||
            (global.renderer->dx12 && global.renderer->queue.Get() != queue))) {
            if (!destroy_renderer(global.renderer)) return;
        }
        if (!global.renderer) {
            global.renderer = std::make_unique<Renderer>();
            if (!initialize(*global.renderer, swapchain, queue, desc, metadata)) { destroy_renderer(global.renderer); return; }
        }
        draw_overlay(*global.renderer, global, runtime, now);
    } catch (...) { set_status("Overlay exception contained; rendering skipped"); }
}

void overlay_openxr_menu11(const void* session, ID3D11Device* device, HWND window, const OverlayRuntime& runtime) noexcept {
    try {
        auto& global = state();
        if (!device) {
            std::lock_guard lock(global.mutex);
            if (global.renderer && global.renderer->headset_session11) {
                global.cursor_open = false;
                global.cursor_window = nullptr;
                global.clear_xr_inputs();
                destroy_renderer(global.renderer);
            }
            return;
        }
        if (!session || !runtime.attachment || !runtime.snapshot || !runtime.command) return;
        std::unique_lock lock(global.mutex, std::try_to_lock);
        if (!lock.owns_lock() || (global.renderer && !global.renderer->headset_session11)) return;
        auto* r = global.renderer.get();
        if (r && r->headset_session11 == session && r->device11.Get() == device && IsWindow(r->window))
            window = r->window;
        if (!IsWindow(window)) window = GetForegroundWindow();
        DWORD pid{};
        RECT client{};
        if (!window || !GetWindowThreadProcessId(window, &pid) || pid != GetCurrentProcessId() ||
            !GetClientRect(window, &client) || client.right < 160 || client.bottom < 100) return;
        if (r && (r->headset_session11 != session || r->window != window || r->device11.Get() != device)) {
            destroy_renderer(global.renderer);
            r = nullptr;
        }
        if (!r) {
            if (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) {
                set_status("OpenXR headset menu needs a thread-safe D3D11 device");
                return;
            }
            global.renderer = std::make_unique<Renderer>();
            r = global.renderer.get();
            r->headset_session11 = session;
            r->xr_menu_owner = true;
            r->device11 = device;
            r->window = window;
            r->format = DXGI_FORMAT_R8G8B8A8_UNORM;
            r->color_space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
            if (!initialize_context11(*r) || FAILED(r->context11.As(&r->headset_protection11))) {
                destroy_renderer(global.renderer);
                set_status("Unable to initialize the OpenXR D3D11 menu context");
                return;
            }
            r->headset_protection11->SetMultithreadProtected(TRUE);
            if (!initialize_menu_backend(*r)) {
                destroy_renderer(global.renderer);
                set_status("Unable to initialize the OpenXR D3D11 menu");
                return;
            }
        }
        if (r->framebuffer_width != UINT(client.right) || r->framebuffer_height != UINT(client.bottom)) {
            r->framebuffer_width = client.right;
            r->framebuffer_height = client.bottom;
            r->headset_rtv11.Reset();
            r->headset_texture11.Reset();
        }
        draw_overlay(*r, global, runtime, GetTickCount64());
    } catch (...) { set_status("OpenXR D3D11 menu exception contained"); }
}

// Caller holds the renderer mutex. A busy try-acquire preserves the old menu.
static bool openxr_menu_frame_locked(CheekyOpenXRMenuFrame* frame) noexcept {
    if (!frame || frame->size != sizeof(CheekyOpenXRMenuFrame)) return false;
    auto& global = cheeky::standalone::state();
    global.xr_last_request = GetTickCount64();
    auto* r = global.renderer.get();
    if (!r || !r->input || !r->input->open || r->poisoned) return false;
    auto* texture = r->dx12 ? static_cast<IUnknown*>(r->headset_texture12.Get())
        : static_cast<IUnknown*>(r->headset_texture11.Get());
    if (!texture) return false;
    texture->AddRef();
    frame->graphics_api = r->dx12 ? 12 : 11;
    frame->width = r->framebuffer_width;
    frame->height = r->framebuffer_height;
    frame->format = static_cast<std::uint32_t>(r->format);
    cheeky::standalone::ContextScope scope(r->context);
    frame->display_width = ImGui::GetIO().DisplaySize.x;
    frame->display_height = ImGui::GetIO().DisplaySize.y;
    frame->device = r->dx12 ? static_cast<void*>(r->device12.Get()) : static_cast<void*>(r->device11.Get());
    frame->queue = r->dx12 ? static_cast<void*>(r->queue.Get()) : nullptr;
    frame->texture = texture;
    return true;
}

extern "C" __declspec(dllexport) bool __cdecl CheekyOpenXRMenuAcquireFrame(
    CheekyOpenXRMenuFrame* frame) noexcept {
    auto& global = cheeky::standalone::state();
    std::lock_guard lock(global.mutex);
    return openxr_menu_frame_locked(frame);
}

extern "C" __declspec(dllexport) std::int32_t __cdecl CheekyOpenXRMenuTryAcquireFrame(
    CheekyOpenXRMenuFrame* frame) noexcept {
    if (!frame || frame->size != sizeof(*frame)) return E_INVALIDARG;
    auto& global = cheeky::standalone::state();
    std::unique_lock lock(global.mutex, std::try_to_lock);
    if (!lock.owns_lock()) return E_PENDING;
    return openxr_menu_frame_locked(frame) ? S_OK : S_FALSE;
}

extern "C" __declspec(dllexport) std::int32_t __cdecl CheekyOpenXRMenuAcquireShared11(
    void* source, void* device, void** texture, void** mutex) noexcept {
    if (!texture || !mutex || !device) return E_INVALIDARG;
    *texture = nullptr;
    *mutex = nullptr;
    auto& global = cheeky::standalone::state();
    std::lock_guard lock(global.mutex);
    auto* r = global.renderer.get();
    if (!r || r->dx12 || source != r->headset_texture11.Get()) return S_FALSE;
    auto* consumer = static_cast<ID3D11Device*>(device);
    auto& shared = r->xr_shared11;
    if (shared.reader_device.Get() != consumer) {
        const auto hr = shared.initialize(r->device11.Get(), consumer, r->headset_texture11.Get());
        if (FAILED(hr)) return hr;
        report_openxr_menu_diagnostic("OpenXR menu: shared D3D11 texture opened on the VR device");
    }
    ID3D11Texture2D* acquired{};
    IDXGIKeyedMutex* acquired_mutex{};
    const auto hr = shared.acquire(&acquired, &acquired_mutex);
    *texture = acquired;
    *mutex = acquired_mutex;
    return hr;
}

extern "C" __declspec(dllexport) bool __cdecl CheekyOpenXRMenuCopy11(
    void* target, void* source) noexcept {
    auto& global = cheeky::standalone::state();
    std::lock_guard lock(global.mutex);
    auto* r = global.renderer.get();
    if (!r || r->dx12 || !r->context11 || !target ||
        source != r->headset_texture11.Get()) return false;
    cheeky::standalone::D3D11ContextLock context_lock(r->headset_protection11.Get());
    r->context11->CopyResource(static_cast<ID3D11Texture2D*>(target),
        static_cast<ID3D11Texture2D*>(source));
    r->context11->Flush();
    return true;
}

extern "C" __declspec(dllexport) bool __cdecl CheekyOpenXRMenuExecute11(
    void* command_list, void* source) noexcept {
    auto& global = cheeky::standalone::state();
    std::lock_guard lock(global.mutex);
    auto* r = global.renderer.get();
    if (!r || r->dx12 || !r->context11 || !command_list ||
        source != r->headset_texture11.Get()) return false;
    cheeky::standalone::D3D11ContextLock context_lock(r->headset_protection11.Get());
    r->context11->ExecuteCommandList(static_cast<ID3D11CommandList*>(command_list), TRUE);
    r->context11->Flush();
    return true;
}

static bool submit_openxr_menu12_locked(
    void* host_queue, void* xr_queue, void* command_list, void* fence,
    std::uint64_t fence_value) noexcept {
    auto& global = cheeky::standalone::state();
    auto* r = global.renderer.get();
    if (!r || !r->dx12 || r->queue.Get() != host_queue || !xr_queue || !command_list || !fence) return false;
    auto* destination_queue = static_cast<ID3D12CommandQueue*>(xr_queue);
    auto* completion = static_cast<ID3D12Fence*>(fence);
    if (destination_queue != r->queue.Get() &&
        FAILED(destination_queue->Wait(r->fence.Get(), r->fence_value))) {
        report_openxr_menu_diagnostic("OpenXR menu: XR queue wait failed");
        return false;
    }
    auto* list = static_cast<ID3D12CommandList*>(command_list);
    if (fence_value == 1) report_openxr_menu_diagnostic("OpenXR menu: submitting first D3D12 menu command list");
    destination_queue->ExecuteCommandLists(1, &list);
    if (FAILED(destination_queue->Signal(completion, fence_value))) {
        report_openxr_menu_diagnostic("OpenXR menu: XR queue signal failed");
        return false;
    }
    // Keep the mirror's next menu render behind a copy on a separate XR queue.
    if (destination_queue != r->queue.Get() &&
        FAILED(r->queue->Wait(completion, fence_value))) {
        report_openxr_menu_diagnostic("OpenXR menu: mirror queue wait failed");
        return false;
    }
    if (fence_value == 1) report_openxr_menu_diagnostic("OpenXR menu: first D3D12 menu command list queued");
    return true;
}

extern "C" __declspec(dllexport) bool __cdecl CheekyOpenXRMenuSubmit12(
    void* host_queue, void* xr_queue, void* command_list, void* fence, std::uint64_t fence_value) noexcept {
    auto& global = cheeky::standalone::state();
    std::lock_guard lock(global.mutex);
    return submit_openxr_menu12_locked(host_queue, xr_queue, command_list, fence, fence_value);
}

extern "C" __declspec(dllexport) std::int32_t __cdecl CheekyOpenXRMenuTrySubmit12(
    void* host_queue, void* xr_queue, void* command_list, void* fence, std::uint64_t fence_value) noexcept {
    auto& global = cheeky::standalone::state();
    std::unique_lock lock(global.mutex, std::try_to_lock);
    if (!lock.owns_lock()) return E_PENDING;
    auto* r = global.renderer.get();
    if (!r || !r->dx12 || !r->fence) return E_FAIL;
    // The mutex keeps the source stable until the copy/return bridge is queued.
    // Same-queue copies are already ordered. Skip an unfinished render on a
    // different queue rather than introduce a new GPU wait for optional UI.
    if (xr_queue != r->queue.Get() && r->fence->GetCompletedValue() < r->fence_value) return S_FALSE;
    return submit_openxr_menu12_locked(host_queue, xr_queue, command_list, fence, fence_value) ? S_OK : E_FAIL;
}

extern "C" __declspec(dllexport) void __cdecl CheekyOpenXRMenuSetPointer(
    float x, float y, bool down, bool active) noexcept {
    auto& global = cheeky::standalone::state();
    global.push_xr_input({x, y, down, active});
}

extern "C" __declspec(dllexport) bool __cdecl CheekyOpenXRMenuGetCursorInput(
    CheekyOpenXRMenuCursorInput* input) noexcept {
    if (!input || input->size != sizeof(*input)) return false;
    auto& global = cheeky::standalone::state();
    *input = {}; input->controllers = global.cursor_controllers.load();
    input->desktop_activity = global.desktop_activity.load();
    const auto window = global.cursor_window.load();
    if (!global.cursor_open.load() || !window) return false;
    input->u = global.cursor_u.load(); input->v = global.cursor_v.load();
    if (!global.cursor_raw.load()) {
        POINT point{}; RECT client{};
        if (!GetCursorPos(&point) || !ScreenToClient(window, &point) || !GetClientRect(window, &client) ||
            client.right <= 0 || client.bottom <= 0) return true;
        input->u = float(point.x) / client.right; input->v = float(point.y) / client.bottom;
    }
    input->valid = foreground(window) && input->u >= 0 && input->u <= 1 && input->v >= 0 && input->v <= 1;
    input->down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    return true;
}

extern "C" __declspec(dllexport) void __cdecl CheekyOpenXRMenuCursorLayerActive(bool active) noexcept {
    cheeky::standalone::state().live_cursor_tick.store(active ? GetTickCount64() : 0);
}

extern "C" __declspec(dllexport) void __cdecl CheekyOpenXRMenuReportStatus(
    std::uint32_t status) noexcept {
    static const char* messages[]{
        "OpenXR headset menu submitted",
        "OpenXR menu: game and mirror use different graphics APIs",
        "OpenXR menu: game and mirror use different graphics devices",
        "OpenXR menu: mirror texture format unsupported by runtime",
        "OpenXR menu: runtime could not create menu swap chain",
        "OpenXR menu: headset pose unavailable",
        "OpenXR menu: runtime image acquisition failed",
        "OpenXR menu: GPU copy failed",
        "OpenXR menu: runtime rejected submitted menu layer",
    };
    if (status < std::size(messages)) cheeky::standalone::set_status(messages[status]);
}

void overlay_before_resize(IDXGISwapChain* swapchain) noexcept {
    try {
        auto& global = state(); std::lock_guard lock(global.mutex);
        if (global.renderer && global.renderer->swapchain == swapchain) destroy_renderer(global.renderer);
    } catch (...) { set_status("Unable to release overlay resources before resize"); }
}

void overlay_shutdown() noexcept {
    try { auto& global = state(); std::lock_guard lock(global.mutex); destroy_renderer(global.renderer); }
    catch (...) { set_status("Overlay shutdown deferred"); }
}

void overlay_before_create(HWND window) noexcept {
    try {
        auto& global = state(); std::lock_guard lock(global.mutex);
        if (global.renderer && global.renderer->window == window) destroy_renderer(global.renderer);
    } catch (...) { set_status("Unable to release previous overlay before swap-chain recreation"); }
}

void overlay_set_color_space(IDXGISwapChain* swapchain, std::uint32_t color_space) noexcept {
    try {
        if (!swapchain) return;
        auto& global = state(); std::lock_guard lock(global.mutex);
        DXGI_SWAP_CHAIN_DESC desc{};
        if (FAILED(swapchain->GetDesc(&desc))) return;
        auto metadata = chain_metadata(swapchain, desc.BufferDesc.Format);
        metadata.color_space = static_cast<DXGI_COLOR_SPACE_TYPE>(color_space);
        swapchain->SetPrivateData(overlay_metadata_guid, sizeof(metadata), &metadata);
    } catch (...) { set_status("Unable to record presentation color space"); }
}

const char* overlay_status() noexcept { return status.load(); }
}

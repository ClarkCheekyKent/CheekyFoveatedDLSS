// The real UEVR bridge, runtime and F8 menu with a fake UEVR: the connection
// to the companion, and the menu drawn on a software-rendered swap chain. The
// window is on a desktop of its own, so nothing appears on the user's.
#include "../companion/client.hpp"
#include "registry_scratch.hpp"
#include <uevr/API.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <MinHook.h>
#include <wrl/client.h>
#include <cstdio>
#include <optional>
#include <stdexcept>

namespace {
using Microsoft::WRL::ComPtr;
using namespace cheeky::companion;
namespace fs = std::filesystem;
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
void check(HRESULT result, const char* message) { if (FAILED(result)) throw std::runtime_error(message); }

fs::path profile;
UEVR_OnPresentCb present{};
UEVR_OnDeviceResetCb reset{};
UEVR_OnCustomEventCb custom{};
std::string loader_state;
unsigned int persistent_dir(wchar_t* text, unsigned int size) {
    const auto path = profile.wstring();
    if (text && size > path.size()) wcscpy_s(text, size, path.c_str());
    return static_cast<unsigned int>(path.size());
}
void to_lua(const char* event, const char* data) { if (!strcmp(event, "cheeky.foveated_dlss.load_state.v1")) loader_state = data; }
void log(const char* text, ...) { std::puts(text); }
bool drop(void*) { return true; }
constexpr char load_event[] = "cheeky.foveated_dlss.load.v2";

struct Chain {
    static constexpr UINT width = 1000, height = 700;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> chain;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    UINT64 value{};
    explicit Chain(HWND window) {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> warp;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "DXGI factory");
        check(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "WARP adapter");
        check(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "Software device");
        D3D12_COMMAND_QUEUE_DESC desc{};
        check(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "Queue");
        check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "Allocator");
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "Command list");
        list->Close();
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "Fence");
        DXGI_SWAP_CHAIN_DESC1 chain_desc{};
        chain_desc.Width = width; chain_desc.Height = height; chain_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; chain_desc.SampleDesc.Count = 1;
        chain_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; chain_desc.BufferCount = 2; chain_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ComPtr<IDXGISwapChain1> created;
        check(factory->CreateSwapChainForHwnd(queue.Get(), window, &chain_desc, nullptr, nullptr, &created), "Swap chain");
        check(created.As(&chain), "Swap chain 3");
    }
    void wait() {
        check(queue->Signal(fence.Get(), ++value), "Signal");
        for (int i = 0; i < 2000 && fence->GetCompletedValue() < value; ++i) Sleep(5);
        require(fence->GetCompletedValue() >= value, "Software rendering finishes");
    }
    // How many pixels of the current buffer are not black.
    unsigned drawn() {
        ComPtr<ID3D12Resource> buffer, copy;
        check(chain->GetBuffer(chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer)), "Buffer");
        constexpr UINT pitch = (width * 4 + 255) & ~255U;
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, UINT64{pitch} * height, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&copy)), "Readback");
        check(allocator->Reset(), "Allocator reset"); check(list->Reset(allocator.Get(), nullptr), "List reset");
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {buffer.Get(), 0, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &barrier);
        D3D12_TEXTURE_COPY_LOCATION to{copy.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, from{buffer.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        to.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, width, height, 1, pitch};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier); check(list->Close(), "Close");
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists); wait();
        const std::uint32_t* pixels{};
        check(copy->Map(0, nullptr, reinterpret_cast<void**>(const_cast<std::uint32_t**>(&pixels))), "Map");
        unsigned count{};
        for (UINT y = 0; y < height; ++y) for (UINT x = 0; x < width; ++x) count += (pixels[y * (pitch / 4) + x] & 0xFFFFFF) != 0;
        copy->Unmap(0, nullptr);
        return count;
    }
};
HWND game_window{}; // Windows reports no window in front on a desktop that is not shown.
HWND WINAPI in_front() { return game_window; }
void pump() { MSG message; while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); } }
}

int run_uevr_menu_tests(const fs::path& bin) {
    const auto root = fs::temp_directory_path() / ("cheeky-uevr-menu-" + std::to_string(GetCurrentProcessId()));
    const auto self = module_file();
    int result = 1;
    HWND window{};
    std::optional<RegistryScratch> user, machine; // The Cheeky of this test, not the one that is installed.
    const auto desktop = CreateDesktopW(L"CheekyUEVRMenuTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    try {
        require(desktop && SetThreadDesktop(desktop), "A desktop of its own");
        profile = root / "UnrealVRMod" / self.stem();
        fs::create_directories(profile);
        SetEnvironmentVariableW(L"LOCALAPPDATA", (root / "local").c_str());
        std::ofstream(profile / "CheekyOverlay.ini") << "[Overlay]\nTextScalePercent=100\n";
        std::ofstream(profile / "CheekyFoveatedDLSS.ini") << "[CheekyFoveatedDLSS]\nHeight=0.43\n";
        const auto config = config_directory(self), installed = root / "installed";
        fs::create_directories(installed / "Host");
        for (const auto* name : {"CheekyFoveatedDLSSRuntime.dll", "CheekyFoveatedDLSSHost.dll"}) fs::copy_file(bin / "CheekyFoveatedDLSS" / name, installed / "Host" / name);
        WNDCLASSW type{}; type.lpfnWndProc = DefWindowProcW; type.hInstance = GetModuleHandleW(nullptr); type.lpszClassName = L"CheekyUEVRMenuTest";
        RegisterClassW(&type);
        window = CreateWindowExW(0, type.lpszClassName, L"Game", WS_POPUP | WS_VISIBLE, 0, 0, Chain::width, Chain::height, nullptr, nullptr, type.hInstance, nullptr);
        require(window != nullptr, "Window");
        SetForegroundWindow(window); SetFocus(window); pump();
        game_window = window;
        require(MH_Initialize() == MH_OK && MH_CreateHook(reinterpret_cast<void*>(&GetForegroundWindow), reinterpret_cast<void*>(&in_front), nullptr) == MH_OK &&
            MH_EnableHook(reinterpret_cast<void*>(&GetForegroundWindow)) == MH_OK, "The game is in front");
        Chain gpu(window);

        user.emplace(HKEY_CURRENT_USER); machine.emplace(HKEY_LOCAL_MACHINE);
        const DWORD listed_on = 0;
        require(RegSetKeyValueW(HKEY_LOCAL_MACHINE, layers_key, (installed / "XR_APILAYER_CHEEKY_foveated_dlss.json").c_str(), REG_DWORD, &listed_on, sizeof(listed_on)) == ERROR_SUCCESS, "Install Cheeky");
        const auto game_name = self.filename().wstring();
        require(set_opted_in(game_name, true), "On in the companion");

        UEVR_PluginVersion version{UEVR_PLUGIN_VERSION_MAJOR, UEVR_PLUGIN_VERSION_MINOR, 0};
        UEVR_PluginFunctions functions{};
        functions.get_persistent_dir = persistent_dir; functions.dispatch_lua_event = to_lua; functions.remove_callback = drop;
        functions.log_error = functions.log_info = functions.log_warn = log;
        UEVR_PluginCallbacks callbacks{};
        callbacks.on_present = [](UEVR_OnPresentCb callback) { present = callback; return true; };
        callbacks.on_device_reset = [](UEVR_OnDeviceResetCb callback) { reset = callback; return true; };
        callbacks.on_custom_event = [](UEVR_OnCustomEventCb callback) { custom = callback; return true; };
        UEVR_RendererData renderer{UEVR_RENDERER_D3D12, gpu.device.Get(), gpu.chain.Get(), gpu.queue.Get()};
        UEVR_PluginInitializeParam api{};
        api.version = &version; api.functions = &functions; api.callbacks = &callbacks; api.renderer = &renderer;
        const auto plugin = LoadLibraryW((bin / "CheekyUEVRBridge.dll").c_str());
        const auto begin = plugin ? reinterpret_cast<UEVR_PluginInitializeFn>(GetProcAddress(plugin, "uevr_plugin_initialize")) : nullptr;
        require(begin && begin(&api), "The plugin starts");
        present();
        require(loader_state == "enabled", "Cheeky starts in the game");

        // The companion finds it, reads its folder and changes it live.
        std::string text;
        for (int i = 0; i < 100 && !send_request(GetCurrentProcessId(), "snapshot", text, 200); ++i) Sleep(20);
        require(text.find("\"host\":\"uevr\"") != text.npos && text.find("\"attached\":true") != text.npos, "The game answers the companion");
        bool listed{};
        for (int i = 0; i < 100 && !listed; ++i, Sleep(20)) for (const auto& game : running_games()) listed |= game.pid == GetCurrentProcessId() && game.config == config;
        require(listed && uevr_profile(self) == profile && known_path(game_name) == self && settings_file(self) == config / "CheekyFoveatedDLSS.ini", "It is listed as a UEVR game, with the settings folder of every other game");
        require(change_settings(self, "Width=0.31\n", text) && send_request(GetCurrentProcessId(), "snapshot", text) && text.find("\"Width\":0.31") != text.npos, "An edit reaches the game");
        require(text.find("\"Height\":0.43") != text.npos && fs::exists(config / "CheekyOverlay.ini") && fs::exists(profile / "CheekyFoveatedDLSS.ini"), "Settings from UEVR's folder were copied");

        const auto frame = [&](int count = 1) {
            while (count--) { pump(); present(); gpu.wait(); if (count) check(gpu.chain->Present(0, 0), "Present"); }
        };
        const auto key = [&](WPARAM code) { SendMessageW(window, WM_KEYDOWN, code, 1); SendMessageW(window, WM_KEYUP, code, 0xC0000001); };
        frame(3);
        require(GetModuleHandleW(L"CheekyFoveatedDLSSHost.dll") != nullptr, "The F8 menu is there without asking for it");
        require(!gpu.drawn(), "The menu starts closed");
        key(VK_F8); frame(6);
        const auto open = gpu.drawn();
        require(open > Chain::width * Chain::height / 3, "F8 opens the menu over the game");
        reset();
        check(gpu.chain->ResizeBuffers(0, Chain::width, Chain::height, DXGI_FORMAT_UNKNOWN, 0), "The game can resize its window");
        frame(3); key(VK_F8); frame(6);
        require(gpu.drawn() > Chain::width * Chain::height / 3, "The menu works after that");
        custom(load_event, "false"); present();
        require(!opted_in(game_name) && loader_state == "disabled" && send_request(GetCurrentProcessId(), "snapshot", text) && text.find("\"attached\":false") != text.npos, "Turning Cheeky off is reported");
        check(gpu.chain->ResizeBuffers(0, Chain::width, Chain::height, DXGI_FORMAT_UNKNOWN, 0), "And the menu lets go");
        frame(3); require(!gpu.drawn(), "And draws nothing");
        require(set_opted_in(game_name, true), "Turned on in the companion");
        for (int i = 0; i < 100 && loader_state != "enabled"; ++i) { Sleep(20); frame(); }
        frame(3); key(VK_F8); frame(6);
        require(loader_state == "enabled" && gpu.drawn() > 0, "Cheeky and its menu are back without restarting the game");
        printf("PASS: UEVR bridge, companion connection and F8 menu (%u pixels)\n", open);
        result = 0;
    } catch (const std::exception& error) { fprintf(stderr, "UEVR MENU TEST FAILED: %s\n", error.what()); }
    if (result) for (const auto* name : {"CheekyFoveatedDLSS-Host.log", "CheekyFoveatedDLSS-UEVR.log"}) {
        std::ifstream file(config_directory(self) / name);
        std::fprintf(stderr, "--- %s\n%s\n", name, std::string(std::istreambuf_iterator<char>(file), {}).substr(0, 6000).c_str());
    }
    machine.reset(); user.reset();
    std::error_code ignored;
    fs::remove_all(root, ignored);
    std::fflush(nullptr);
    TerminateProcess(GetCurrentProcess(), result); // The hooks stay until the process ends.
    return result;
}

// The real OpenXR layer DLL starting the real host and runtime from its Host
// subfolder, against a mock downstream runtime and WARP devices.
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include "../third_party/openxr/include/openxr/openxr.h"
#include "../third_party/openxr/include/openxr/openxr_loader_negotiation.h"
#include "../third_party/openxr/include/openxr/openxr_platform.h"
#include "../openxr_layer/layer_host.hpp"
#include "host_api.hpp"
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

using Microsoft::WRL::ComPtr;
namespace {
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
XrResult XRAPI_CALL mock_create(const XrInstanceCreateInfo*, const XrApiLayerCreateInfo*, XrInstance* instance) {
    *instance = reinterpret_cast<XrInstance>(std::uintptr_t{1});
    return XR_SUCCESS;
}
XrResult XRAPI_CALL mock_get(XrInstance, const char* name, PFN_xrVoidFunction* out) {
    *out = nullptr;
#define FN(n, ...) if (!std::strcmp(name, n)) { *out = reinterpret_cast<PFN_xrVoidFunction>(+__VA_ARGS__); return XR_SUCCESS; }
    FN("xrEnumerateInstanceExtensionProperties", [](const char*, uint32_t, uint32_t* count, XrExtensionProperties*) { *count = 0; return XR_SUCCESS; });
    FN("xrDestroyInstance", [](XrInstance) { return XR_SUCCESS; });
    FN("xrCreateSession", [](XrInstance, const XrSessionCreateInfo*, XrSession* s) { *s = reinterpret_cast<XrSession>(std::uintptr_t{2}); return XR_SUCCESS; });
    FN("xrDestroySession", [](XrSession) { return XR_SUCCESS; });
    FN("xrEndFrame", [](XrSession, const XrFrameEndInfo*) { return XR_SUCCESS; });
#undef FN
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}
void set_opt_in(HKEY root, const wchar_t* name, DWORD value) {
    require(RegSetKeyValueW(root, cheeky::layer_host::games_key, name, REG_DWORD, &value, sizeof(value)) == ERROR_SUCCESS, "Write opt-in value");
}
struct OptIn {
    std::wstring name;
    ~OptIn() { RegDeleteKeyValueW(HKEY_CURRENT_USER, cheeky::layer_host::games_key, name.c_str()); }
};
std::string read(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}
}

void run_layer_host_test(const std::filesystem::path& bin, const std::filesystem::path& root, bool dx11) {
    namespace fs = std::filesystem;
    using namespace cheeky::layer_host;
    const auto executable = module_path(nullptr);
    // The test must not touch the user's real settings.
    const auto local = root / "local";
    require(SetEnvironmentVariableW(L"LOCALAPPDATA", local.c_str()) != FALSE, "Redirect settings");
    const auto config = config_directory(executable);
    require(config == local / "CheekyFoveatedDLSS" / executable.stem(), "Settings folder is per game, without the extension");

    OptIn opt_in{executable.filename().wstring()};
    for (auto& c : opt_in.name) c = static_cast<wchar_t>(std::towlower(c));
    RegDeleteKeyValueW(HKEY_CURRENT_USER, games_key, opt_in.name.c_str());
    require(!opted_in(executable.filename().wstring()), "Games are off by default");
    set_opt_in(HKEY_CURRENT_USER, opt_in.name.c_str(), 0);
    require(!opted_in(executable.filename().wstring()), "Zero keeps a game off");

    fs::create_directories(root / "Host");
    for (const auto* name : {L"CheekyFoveatedDLSSHost.dll", L"CheekyFoveatedDLSSRuntime.dll"})
        fs::copy_file(bin / "CheekyFoveatedDLSS" / name, root / "Host" / name);
    fs::copy_file(bin / "CheekyOpenXRLayer.dll", root / "CheekyOpenXRLayer.dll");
    const auto layer = LoadLibraryW((root / "CheekyOpenXRLayer.dll").c_str());
    require(layer != nullptr, "Load the actual OpenXR layer");
    const auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderApiLayerInterface>(GetProcAddress(layer, "xrNegotiateLoaderApiLayerInterface"));
    XrNegotiateLoaderInfo loader{};
    loader.structType = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO; loader.structVersion = XR_LOADER_INFO_STRUCT_VERSION;
    loader.structSize = sizeof(loader); loader.minInterfaceVersion = loader.maxInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    loader.maxApiVersion = XR_CURRENT_API_VERSION;
    XrNegotiateApiLayerRequest request{};
    request.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST; request.structVersion = XR_API_LAYER_INFO_STRUCT_VERSION;
    request.structSize = sizeof(request);
    require(negotiate && negotiate(&loader, "XR_APILAYER_CHEEKY_foveated_dlss", &request) == XR_SUCCESS, "Negotiate layer");
    const auto create_instance = [&] {
        XrApiLayerNextInfo next{}; next.nextGetInstanceProcAddr = mock_get; next.nextCreateApiLayerInstance = mock_create;
        XrApiLayerCreateInfo create{}; create.nextInfo = &next;
        XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
        XrInstance instance{};
        require(request.createApiLayerInstance(&info, &create, &instance) == XR_SUCCESS, "Create instance");
        return instance;
    };
    const auto call = [&]<class T>(XrInstance instance, const char* name, T) {
        PFN_xrVoidFunction function{};
        require(request.getInstanceProcAddr(instance, name, &function) == XR_SUCCESS && function, name);
        return reinterpret_cast<T>(function);
    };
    auto instance = create_instance();
    require(!GetModuleHandleW(L"CheekyFoveatedDLSSHost.dll") && !fs::exists(local), "A game that is off loads and writes nothing");
    call(instance, "xrDestroyInstance", PFN_xrDestroyInstance{})(instance);

    set_opt_in(HKEY_CURRENT_USER, opt_in.name.c_str(), 1);
    require(opted_in(L"CHEEKYStandaloneHostTests.EXE"), "Executable names ignore case");
    instance = create_instance();
    const auto host = GetModuleHandleW(L"CheekyFoveatedDLSSHost.dll");
    require(host && module_path(host).parent_path() == root / "Host", "An enabled game loads the layer's own host");
    require(fs::exists(config / "CheekyFoveatedDLSS-Host.log") && fs::exists(config / "CheekyFoveatedDLSS-OpenXR.log"), "Logs use the settings folder");
    require(read(config / "CheekyFoveatedDLSS-Host.log").find("Host ready") != std::string::npos, "Host startup completed");
    const auto snapshot = reinterpret_cast<CheekyHostSnapshotFn>(GetProcAddress(host, "CheekyHost_Snapshot"));
    const auto state = [&] {
        static std::array<char, 32768> text;
        require(snapshot && snapshot(text.data(), static_cast<std::uint32_t>(text.size())), "Host snapshot");
        return std::string(text.data());
    };
    // "attached" precedes the graphics state; the D3D12 observer has its own "ready".
    const auto ready = [&] { return state().find("\"attached\":true,\"ready\":true") != std::string::npos; };
    require(state().find("\"host\":\"openxr_layer\"") != std::string::npos && !ready(), "Processing waits for a graphics device");
    const auto started = reinterpret_cast<CheekyHostStartFn>(GetProcAddress(host, "CheekyHost_Start"));
    require(started && !started(1), "A game-folder loader cannot take over the layer's host");
    require(loaded_cheeky_module() != nullptr, "A second start is skipped");

    ComPtr<IDXGIFactory4> factory; ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D11Device> d11; ComPtr<ID3D12Device> d12; ComPtr<ID3D12CommandQueue> queue;
    require(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))), "Factory");
    if (dx11) require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d11, nullptr, nullptr)), "DX11 device");
    else {
        D3D12_COMMAND_QUEUE_DESC desc{};
        require(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) &&
            SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12))) &&
            SUCCEEDED(d12->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))), "DX12 device");
    }
    XrGraphicsBindingD3D11KHR binding11{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR}; binding11.device = d11.Get();
    XrGraphicsBindingD3D12KHR binding12{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR}; binding12.device = d12.Get(); binding12.queue = queue.Get();
    XrSessionCreateInfo session_info{XR_TYPE_SESSION_CREATE_INFO};
    session_info.next = dx11 ? static_cast<const void*>(&binding11) : &binding12;
    const auto create_session = call(instance, "xrCreateSession", PFN_xrCreateSession{});
    const auto destroy_session = call(instance, "xrDestroySession", PFN_xrDestroySession{});
    const auto end_frame = call(instance, "xrEndFrame", PFN_xrEndFrame{});
    const XrFrameEndInfo frame{XR_TYPE_FRAME_END_INFO};
    XrSession session{};
    require(create_session(instance, &session_info, &session) == XR_SUCCESS && ready(), "A session is enough without a desktop window");
    require(end_frame(session, &frame) == XR_SUCCESS && ready(), "Submitted frames keep processing ready");
    require(destroy_session(session) == XR_SUCCESS && !ready(), "Ending the session pauses processing");
    require(create_session(instance, &session_info, &session) == XR_SUCCESS && ready(), "A new session resumes processing");

    // A desktop window that appears later takes over, then keeps running alone.
    const auto window = CreateWindowExW(0, L"STATIC", L"Cheeky layer host test", WS_POPUP, 0, 0, 320, 240, nullptr, nullptr, nullptr, nullptr);
    DXGI_SWAP_CHAIN_DESC1 desc{}; desc.Width = 320; desc.Height = 240; desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1; desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; desc.BufferCount = 2; desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> chain;
    require(window && SUCCEEDED(factory->CreateSwapChainForHwnd(dx11 ? static_cast<IUnknown*>(d11.Get()) : queue.Get(), window, &desc, nullptr, nullptr, &chain)), "Desktop swap chain");
    require(SUCCEEDED(chain->Present(0, 0)) && end_frame(session, &frame) == XR_SUCCESS && ready(), "Desktop presentation and OpenXR frames coexist");
    require(destroy_session(session) == XR_SUCCESS && ready(), "A presenting desktop window outlives the session");
    const auto host_log = read(config / "CheekyFoveatedDLSS-Host.log");
    require(host_log.find("No desktop presentation") != std::string::npos && host_log.find("first_game_present_tick_complete") != std::string::npos,
        "Host log records both graphics sources");
    chain.Reset(); DestroyWindow(window);
    for (unsigned i = 0; i < 100 && !fs::exists(config / "CheekyFoveatedDLSS.ini"); ++i) Sleep(20);
    require(fs::exists(config / "CheekyFoveatedDLSS.ini"), "Settings are saved per game");
    for (const auto& entry : fs::directory_iterator(root / "Host"))
        require(entry.path().extension() == L".dll", "Nothing is written beside the installed host");
    std::printf("PASS: OpenXR layer %s opt-in, host loading, per-game settings, readiness without and with a desktop window\n", dx11 ? "DX11" : "DX12");
}

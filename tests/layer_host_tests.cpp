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
#include "../companion/worker.hpp"
#include "../companion/native_vr.hpp"
#include "../companion/support.hpp"
#include "host_api.hpp"
#include "registry_scratch.hpp"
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
    FN("xrBeginSession", [](XrSession, const XrSessionBeginInfo*) { return XR_SUCCESS; });
    FN("xrEndSession", [](XrSession) { return XR_SUCCESS; });
    FN("xrEndFrame", [](XrSession, const XrFrameEndInfo*) { return XR_SUCCESS; });
#undef FN
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}
void set_opt_in(HKEY root, const wchar_t* name, DWORD value) {
    require(RegSetKeyValueW(root, cheeky::layer_host::games_key, name, REG_DWORD, &value, sizeof(value)) == ERROR_SUCCESS, "Write opt-in value");
}
struct OptIn {
    std::wstring name;
    ~OptIn() {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, cheeky::layer_host::games_key, name.c_str());
        // A companion that was open during the test notes where this program is.
        RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\CheekyFoveatedDLSS\\Companion\\Games", name.c_str());
    }
};
// Runs the command-line tool and returns its exit code and combined output.
int run_tool(const std::filesystem::path& tool, const std::wstring& arguments, std::string& output) {
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE read_end{}, write_end{};
    require(CreatePipe(&read_end, &write_end, &inherit, 1 << 18) && SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0), "Tool output pipe");
    STARTUPINFOW startup{sizeof(startup)}; startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = startup.hStdError = write_end;
    PROCESS_INFORMATION process{};
    auto command = L"\"" + tool.wstring() + L"\" " + arguments;
    require(CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process) != FALSE, "Start cheeky-ctl");
    CloseHandle(write_end);
    output.clear();
    std::array<char, 4096> part;
    DWORD bytes{}, code{};
    while (ReadFile(read_end, part.data(), static_cast<DWORD>(part.size()), &bytes, nullptr) && bytes) output.append(part.data(), bytes);
    WaitForSingleObject(process.hProcess, INFINITE); GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(read_end); CloseHandle(process.hThread); CloseHandle(process.hProcess);
    return static_cast<int>(code);
}
std::string read(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}
}

void run_native_vr_test(const std::filesystem::path& bin, const std::filesystem::path& root) {
    namespace fs = std::filesystem;
    using namespace cheeky::companion;
    namespace native = cheeky::native_vr;
    const auto executable = cheeky::layer_host::module_path(nullptr);
    const auto game = root / executable.filename();
    const auto package = root / L"Payload";
    fs::copy_file(executable, game);
    fs::create_directories(package / L"NativeVR");
    fs::create_directories(package / L"Host");
    fs::copy_file(bin / L"standalone-loader" / L"dxgi.dll", package / L"NativeVR" / L"dxgi.dll");
    fs::copy_file(bin / L"version-loader" / L"version.dll", package / L"NativeVR" / L"version.dll");
    for (const auto* name : {native::host_name, native::runtime_name})
        fs::copy_file(bin / native::folder_name / name, package / L"Host" / name);

    const RegistryScratch user(HKEY_CURRENT_USER), machine(HKEY_LOCAL_MACHINE);
    const auto dxgi = root / L"dxgi.dll", version = root / L"version.dll", marker = native::marker(root);
    const auto runtime = root / native::folder_name / native::runtime_name;
    const auto host = root / native::folder_name / native::host_name;
    const auto update = root / L"Update";
    fs::copy(package, update, fs::copy_options::recursive);
    std::ofstream(update / L"Host" / native::runtime_name, std::ios::binary | std::ios::app) << "Updated shared runtime";

    fs::create_directory(marker.parent_path());
    fs::copy_file(package / L"NativeVR" / L"dxgi.dll", dxgi);
    fs::copy_file(package / L"Host" / native::host_name, host);
    fs::copy_file(package / L"Host" / native::runtime_name, runtime);
    {
        const auto name = game.filename().u8string();
        std::ofstream legacy(marker);
        legacy << "Cheeky Native VR 1\n" << std::string(name.begin(), name.end()) << "\ndxgi.dll\n";
        for (const auto& file : {dxgi, host, runtime}) legacy << sha256(read_file(file)) << '\n';
    }
    require(track_native_vr(game) == ERROR_SUCCESS && native::manages(game), "Recognize an older proxy");
    const auto old = native::read_installation(marker);
    require(old && !old->shared_runtime && refresh_installed_native_vr(update) == 0 && refresh_native_vr(game, update) == ERROR_REVISION_MISMATCH &&
        native::read_installation(marker)->hashes == old->hashes && sha256(read_file(runtime)) == old->hashes[2],
        "Setup leaves earlier copied runtimes in place for cleanup");
    SetupCheck check{game.filename().wstring(), game, {}, true};
    check.native_vr = true;
    const auto problems = find_problems(check, {});
    require(problems.size() == 1 && problems.front().title == L"Older Native VR Proxy installed" &&
        problems.front().fix == Fix::remove_native_vr, "Diagnostics offers cleanup before replacing an older proxy");
    require(change_native_vr_files(game, update, NativeVrChange::install) == ERROR_ALREADY_EXISTS,
        "Installation waits for the older proxy to be removed");
    require(remove_installed_native_vr(game) == ERROR_SUCCESS && !fs::exists(dxgi) && !fs::exists(host) && !fs::exists(runtime),
        "Cleanup removes the older proxy's loader, host and runtime");

    require(install_native_vr(game, package) == ERROR_SUCCESS && native_vr_tracked(game), "Install a shared-runtime proxy by default");
    require(native::manages(game) && fs::exists(dxgi) && !fs::exists(version) && !fs::exists(host) && !fs::exists(runtime),
        "Use one DXGI loader and no local runtime");
    require(!native::manages(root / L"Another.exe"), "A game sharing this folder is not registered for the proxy");
    const auto initial = native::read_installation(marker);
    require(initial && initial->shared_runtime && refresh_installed_native_vr(update) == 0 &&
        sha256(read_file(dxgi)) == initial->hashes[0] && !fs::exists(runtime), "Updating the shared runtime leaves the same loader in place");
    std::ofstream(update / L"NativeVR" / L"dxgi.dll", std::ios::binary | std::ios::app) << "Updated loader";
    {
        const Handle locked(CreateFileW(dxgi.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        require(locked && refresh_native_vr(game, update) == ERROR_SHARING_VIOLATION && native::read_installation(marker)->hashes == initial->hashes,
            "A locked loader prevents updating its marker");
    }
    fs::remove(dxgi);
    require(refresh_installed_native_vr(update) == 0 && read_file(dxgi) == read_file(update / L"NativeVR" / L"dxgi.dll") &&
        native::read_installation(marker)->hashes[0] == sha256(read_file(dxgi)), "Setup restores a missing loader and updates its marker");
    const auto renamed_game = root / L"MovedGame.exe";
    const auto extra = root / native::folder_name / L"user.ini";
    fs::rename(game, renamed_game);
    std::ofstream(extra) << "User settings";
    require(remove_all_native_vr() == 0 && !native_vr_tracked(game) && !fs::exists(dxgi) && !fs::exists(marker) &&
        read(extra) == "User settings", "Uninstall removes the tracked proxy after the game moves and preserves unrelated files");
    require(remove_all_native_vr() == 0, "Uninstall can retry an empty inventory");
    fs::rename(renamed_game, game);

    std::ofstream(dxgi) << "Another mod's DXGI";
    std::ofstream(version) << "Another mod's VERSION";
    require(change_native_vr_files(game, package, NativeVrChange::install) == ERROR_FILE_EXISTS && !fs::exists(marker), "Refuse if both loader names are occupied");
    fs::remove(version);
    require(install_native_vr(game, package) == ERROR_SUCCESS && native_vr_tracked(game) && fs::exists(version), "Track a new VERSION install when DXGI is occupied");
    require(read(dxgi) == "Another mod's DXGI", "Preserve another mod's DXGI");
    std::ofstream(version) << "A replacement";
    require(refresh_native_vr(game, update) == ERROR_FILE_INVALID && read(version) == "A replacement", "Refresh refuses to overwrite a changed loader");
    require(remove_installed_native_vr(game) == ERROR_SUCCESS && !native_vr_tracked(game) && read(version) == "A replacement" &&
        read(dxgi) == "Another mod's DXGI", "Removing the proxy keeps a replaced loader");
    fs::remove(version);
    require(install_native_vr(game, package) == ERROR_SUCCESS, "Install the VERSION proxy again for the live host test");

    // Like UEVR, the proxy resolves the shared installation even with the layer switched off.
    const auto manifest = package / L"XR_APILAYER_CHEEKY_foveated_dlss.json";
    const DWORD disabled = 1;
    require(RegSetKeyValueW(HKEY_LOCAL_MACHINE, layers_key, manifest.c_str(), REG_DWORD, &disabled, sizeof(disabled)) == ERROR_SUCCESS,
        "Register the shared installation with the OpenXR layer disabled");
    const auto local = root / L"local";
    require(SetEnvironmentVariableW(L"LOCALAPPDATA", local.c_str()) && set_opted_in(executable.filename().wstring(), true) && set_layer_off(true),
        "Native VR is enabled without the OpenXR layer");
    const auto config = config_directory(executable);
    fs::create_directories(config);
    std::ofstream(config / L"CheekyFoveatedDLSS.ini") << "[CheekyFoveatedDLSS]\nFgEnabled=true\nNrEnabled=true\nNrProcessingOrder=2\n";
    // The test program already imports DXGI from Windows. Explicitly loading VERSION exercises the second bootstrap path.
    const auto loader = LoadLibraryExW(version.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    require(loader != nullptr, "Load the actual managed VERSION proxy");
    const auto status = reinterpret_cast<unsigned (*)()>(GetProcAddress(loader, "CheekyBootstrap_Status"));
    require(status != nullptr, "Native proxy exports a bootstrap status");
    for (unsigned i = 0; i < 250 && status() < 2; ++i) Sleep(20);
    require(status() == 2, "Native proxy reaches the resident runtime");
    require(module_file(GetModuleHandleW(native::host_name)) == package / L"Host" / native::host_name &&
        module_file(GetModuleHandleW(native::runtime_name)) == package / L"Host" / native::runtime_name,
        "Native VR starts the shared host and runtime from the same folder as UEVR");
    const auto pid = GetCurrentProcessId();
    for (unsigned i = 0; i < 100 && running_games().empty(); ++i) Sleep(20);
    const auto running = running_games();
    require(running.size() == 1 && running.front().pid == pid && running.front().config == config, "Native proxy publishes the Companion pipe and the per-user config");
    std::string snapshot;
    require(send_request(pid, "snapshot", snapshot) && read_status(snapshot).native_vr, "Companion sees the native runtime");
    const auto effective = [&](const char* field) { return json_member(json_member(json_member(snapshot, "game_dlss"), "effective"), field); };
    require(effective("nr_processing_order") == "0" && read_status(snapshot).settings.at("NrProcessingOrder") == 2,
        "Native VR uses game NR after upscaling and preserves the saved OpenXR choice");
    std::string message;
    require(send_command(executable, "calibration_recalibrate", {}, message), "Companion can request recalibration from the live native host");
    require(change_settings(executable, "Width=0.73\nNrProcessingOrder=1\n", message) && send_request(pid, "snapshot", snapshot), "Companion can edit native VR settings live");
    require(effective("nr_processing_order") == "1" && std::abs(read_status(snapshot).settings.at("Width") - 0.73) < .001,
        "Native mode keeps game NR before upscaling and updates foveation");
    std::puts("PASS: native proxy choice, ownership, live Companion settings and game DLSS 5");
}

// The switch for the whole layer, with a game that is on. The user's own switch
// and games are out of reach: this process sees another HKEY_CURRENT_USER meanwhile.
void run_layer_off_test(const std::filesystem::path& bin, const std::filesystem::path& root) {
    const auto local = root / "local", file = root / "CheekyOpenXRLayer.dll";
    require(SetEnvironmentVariableW(L"LOCALAPPDATA", local.c_str()) != FALSE, "Redirect settings");
    std::filesystem::create_directories(root / "Host");
    for (const auto* name : {L"CheekyFoveatedDLSSHost.dll", L"CheekyFoveatedDLSSRuntime.dll"})
        std::filesystem::copy_file(bin / "CheekyFoveatedDLSS" / name, root / "Host" / name);
    std::filesystem::copy_file(bin / "CheekyOpenXRLayer.dll", file);
    namespace companion = cheeky::companion;
    const RegistryScratch user(HKEY_CURRENT_USER);
    const auto name = cheeky::layer_host::module_path(nullptr).filename().wstring();
    require(!companion::layer_off() && companion::set_layer_off(false) && !companion::layer_off(), "The layer is on by default");
    require(companion::set_opted_in(name, true) && companion::opted_in(name) && companion::set_layer_off(true) && companion::layer_off(), "Turn the layer off, the game stays on");
    const auto layer = LoadLibraryW(file.c_str());
    require(layer != nullptr, "Load the layer");
    const auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderApiLayerInterface>(GetProcAddress(layer, "xrNegotiateLoaderApiLayerInterface"));
    XrNegotiateLoaderInfo loader{};
    loader.structType = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO; loader.structVersion = XR_LOADER_INFO_STRUCT_VERSION;
    loader.structSize = sizeof(loader); loader.minInterfaceVersion = loader.maxInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    loader.maxApiVersion = XR_CURRENT_API_VERSION;
    XrNegotiateApiLayerRequest request{};
    request.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST; request.structVersion = XR_API_LAYER_INFO_STRUCT_VERSION;
    request.structSize = sizeof(request);
    require(negotiate(&loader, "XR_APILAYER_CHEEKY_foveated_dlss", &request) == XR_SUCCESS, "A layer that is off still lets the game start");
    static const XrInstanceCreateInfo* forwarded_info{};
    static const XrApiLayerNextInfo* forwarded_next{};
    XrApiLayerNextInfo after{}, next{};
    next.next = &after; next.nextGetInstanceProcAddr = mock_get;
    next.nextCreateApiLayerInstance = [](const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* create, XrInstance* instance) -> XrResult {
        forwarded_info = info; forwarded_next = create->nextInfo;
        return mock_create(info, create, instance);
    };
    XrApiLayerCreateInfo create{}; create.nextInfo = &next;
    const XrInstanceCreateInfo info{XR_TYPE_INSTANCE_CREATE_INFO};
    XrInstance instance{};
    require(request.createApiLayerInstance(&info, &create, &instance) == XR_SUCCESS && instance && forwarded_info == &info && forwarded_next == &after,
        "The game's request goes on unchanged");
    for (const auto* function : {"xrCreateSession", "xrEndFrame", "xrDestroyInstance", "xrWaitFrame"}) {
        PFN_xrVoidFunction direct{}, through{};
        const auto expected = mock_get(instance, function, &direct);
        require(request.getInstanceProcAddr(instance, function, &through) == expected && through == direct, "Every function is the next layer's own");
    }
    // Turning it on while the game runs changes nothing in it.
    require(companion::set_layer_off(false) && negotiate(&loader, "XR_APILAYER_CHEEKY_foveated_dlss", &request) == XR_SUCCESS &&
        request.createApiLayerInstance(&info, &create, &instance) == XR_SUCCESS, "A second instance");
    require(!GetModuleHandleW(L"CheekyFoveatedDLSSHost.dll") && !std::filesystem::exists(local), "A layer that is off loads and writes nothing");
    std::puts("PASS: OpenXR layer turned off passes every call on and loads nothing");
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
    {   // The layer reads its own switch here, once.
        const RegistryScratch user(HKEY_CURRENT_USER);
        require(negotiate && negotiate(&loader, "XR_APILAYER_CHEEKY_foveated_dlss", &request) == XR_SUCCESS, "Negotiate layer");
    }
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

    // Settings changed while the game is closed are used at its next launch.
    namespace companion = cheeky::companion;
    const auto tool = bin / "cheeky-ctl.exe";
    const auto name = executable.filename().wstring();
    std::string output;
    require(run_tool(tool, L"set " + name + L" Width=0.5 FgMultiplier=3", output) == 0, "Edit settings while the game is closed");
    require(run_tool(tool, L"set " + name + L" Width=0.75 FgMultiplier=99", output) == 1, "Reject an invalid offline edit");
    require(run_tool(tool, L"get " + name, output) == 0 && output.find("Width=0.5") != std::string::npos && output.find("FgMultiplier=3") != std::string::npos,
        "Offline edits are all or nothing");
    require(run_tool(tool, L"set " + name + L" Height=9", output) == 0 && run_tool(tool, L"get " + name, output) == 0 &&
        output.find("\nHeight=1\r\n") != std::string::npos, "Offline edits use the game's limits");
    require(run_tool(tool, L"snapshot " + name, output) == 1, "No snapshot of a closed game");
    require(run_tool(tool, L"get 1234", output) == 2 && run_tool(tool, L"set 1234 Width=0.5", output) == 2, "Settings need an executable name");

    require(run_tool(tool, L"enable " + name, output) == 0 && run_tool(tool, L"list", output) == 0 &&
        output.find("enabled  cheekystandalonehosttests.exe") != std::string::npos, "The tool enables a game");
    require(opted_in(L"CHEEKYStandaloneHostTests.EXE"), "Executable names ignore case");
    {   // With UEVR in the game its bridge starts Cheeky. Any DLL will do, only the name counts.
        fs::copy_file(L"C:\\Windows\\System32\\version.dll", root / "UEVRBackend.dll");
        const auto uevr = LoadLibraryW((root / "UEVRBackend.dll").c_str());
        require(uevr && uevr_is_host(), "UEVR is recognized");
        instance = create_instance();
        require(!GetModuleHandleW(L"CheekyFoveatedDLSSHost.dll"), "The layer leaves the game to UEVR's bridge");
        call(instance, "xrDestroyInstance", PFN_xrDestroyInstance{})(instance);
        require(FreeLibrary(uevr) && !uevr_is_host(), "UEVR is gone");
    }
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

    require(state().find("\"Width\":0.5") != std::string::npos, "Offline edits are loaded at launch");
    std::vector<companion::RunningGame> running;
    for (unsigned i = 0; i < 100 && running.empty(); ++i) {
        Sleep(20);
        for (auto& game : companion::running_games()) if (game.pid == GetCurrentProcessId()) running.push_back(game);
    }
    require(running.size() == 1 && running[0].executable == executable && running[0].config == config, "A running game can be found");
    const auto pid = std::to_wstring(GetCurrentProcessId());
    require(run_tool(tool, L"list", output) == 0 && output.find("pid=" + std::to_string(GetCurrentProcessId())) != std::string::npos, "The tool lists the running game");
    require(run_tool(tool, L"snapshot " + pid, output) == 0 && output.starts_with("{\"protocol\":1") && output.find("}") != std::string::npos, "Another process reads the snapshot");
    require(run_tool(tool, L"set " + name + L" Width=0.625", output) == 0 && state().find("\"Width\":0.625") != std::string::npos, "Another process changes a live setting");
    require(run_tool(tool, L"set " + name + L" Width=0.75 Nonsense=1", output) == 1 && state().find("\"Width\":0.625") != std::string::npos, "Reject an invalid live edit");
    require(run_tool(tool, L"command " + pid + L" nonsense", output) == 1 && output.find("Unknown command") != std::string::npos, "Errors reach the tool");
    {   // The companion app's connection, as its window uses it.
        companion::Worker worker(nullptr, WM_APP);
        companion::Update update;
        const auto wait_for = [&](auto condition) {
            for (unsigned i = 0; i < 250; ++i, Sleep(20)) if (worker.take(update) && condition()) return true;
            return false;
        };
        worker.select(opt_in.name);
        require(wait_for([&] { return update.status.reachable; }) && !update.failed && companion::value_of(update.values, "Width") == .625, "The app shows a live game");
        for (const auto* value : {"0.5", "0.5625", "0.6875"}) worker.edit(opt_in.name, "Width", value);
        const auto last = worker.edit(opt_in.name, "Height", "0.375");
        require(wait_for([&] { return update.edits >= last; }) && !update.failed && companion::value_of(update.values, "Width") == .6875 &&
            companion::value_of(update.values, "Height") == .375 && state().find("\"Width\":0.6875") != std::string::npos, "The app changes a live game");
        worker.edit(opt_in.name, "Width", "nonsense");
        require(wait_for([&] { return update.failed; }) && update.message.find("invalid") != std::string::npos, "The app shows why an edit failed");
        worker.edit(opt_in.name, "Width", "0.625"); // Closing the app right away still saves it.
    }
    require(state().find("\"Width\":0.625") != std::string::npos, "The last edit is saved when the app closes");
    {   // A stuck program may delay the next one but never block it.
        const companion::Handle idle(CreateFileW(companion::pipe_name(GetCurrentProcessId()).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr));
        require(bool(idle), "Open an idle connection");
        std::string reply;
        require(companion::send_request(GetCurrentProcessId(), "snapshot", reply, 5000) && reply.starts_with("{\"protocol\":1"), "An idle connection is dropped");
        require(!companion::send_request(GetCurrentProcessId(), std::string(companion::pipe_request_capacity + 1, 'x'), reply), "Oversized requests are refused");
        require(companion::send_request(GetCurrentProcessId(), "1\n1\nget\n", reply), "The pipe recovers from a refused request");
        HANDLE second = CreateNamedPipeW(companion::pipe_name(GetCurrentProcessId()).c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE, 2, 0, 0, 0, nullptr);
        require(second == INVALID_HANDLE_VALUE, "Nothing else can serve the game's pipe");
    }
    {   // Entries of games that ended are ignored and removed.
        const auto key = std::wstring(companion::running_key) + L"\\4294967292";
        companion::Key stale;
        const std::uint64_t created = 1;
        require(RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_WRITE, nullptr, &stale.value, nullptr) == ERROR_SUCCESS &&
            RegSetValueExW(stale.value, L"Created", 0, REG_QWORD, reinterpret_cast<const BYTE*>(&created), sizeof(created)) == ERROR_SUCCESS, "Write a stale entry");
        for (const auto& game : companion::running_games()) require(game.pid != 4294967292, "A game that ended is not listed");
        companion::Key gone;
        require(RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_READ, &gone.value) == ERROR_FILE_NOT_FOUND, "A stale entry is removed");
    }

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
    const auto begin_session = call(instance, "xrBeginSession", PFN_xrBeginSession{});
    const auto end_session = call(instance, "xrEndSession", PFN_xrEndSession{});
    const auto end_frame = call(instance, "xrEndFrame", PFN_xrEndFrame{});
    XrSessionBeginInfo begin_info{XR_TYPE_SESSION_BEGIN_INFO};
    begin_info.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    const std::string submission = dx11 ? R"("submission_api":"DX11")" : R"("submission_api":"DX12")";
    const std::string renderer = dx11 ? R"("render_api":"DX11")" : R"("render_api":"DX12")";
    const XrFrameEndInfo frame{XR_TYPE_FRAME_END_INFO};
    XrSession session{};
    require(create_session(instance, &session_info, &session) == XR_SUCCESS && ready(), "A session is enough without a desktop window");
    require(begin_session(session, &begin_info) == XR_SUCCESS, "Begin the OpenXR session");
    require(end_frame(session, &frame) == XR_SUCCESS && ready(), "Submitted frames keep processing ready");
    require(state().find(submission) != std::string::npos && state().find(R"("render_api":"")") != std::string::npos,
        "The headset device supplies only the headset submission API");
    require(end_session(session) == XR_SUCCESS && state().find(R"("submission_api":"")") != std::string::npos,
        "Ending the session clears the headset submission API");
    require(destroy_session(session) == XR_SUCCESS && !ready(), "Destroying the session pauses processing");
    require(create_session(instance, &session_info, &session) == XR_SUCCESS && ready() &&
        begin_session(session, &begin_info) == XR_SUCCESS, "A new session resumes processing");

    // A desktop window that appears later takes over, then keeps running alone.
    const auto window = CreateWindowExW(0, L"STATIC", L"Cheeky layer host test", WS_POPUP, 0, 0, 320, 240, nullptr, nullptr, nullptr, nullptr);
    DXGI_SWAP_CHAIN_DESC1 desc{}; desc.Width = 320; desc.Height = 240; desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1; desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; desc.BufferCount = 2; desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> chain;
    require(window && SUCCEEDED(factory->CreateSwapChainForHwnd(dx11 ? static_cast<IUnknown*>(d11.Get()) : queue.Get(), window, &desc, nullptr, nullptr, &chain)), "Desktop swap chain");
    require(SUCCEEDED(chain->Present(0, 0)) && end_frame(session, &frame) == XR_SUCCESS && ready(), "Desktop presentation and OpenXR frames coexist");
    require(state().find(renderer) != std::string::npos && state().find(submission) != std::string::npos,
        "Desktop presentation supplies the render API while OpenXR supplies the submission API");
    require(destroy_session(session) == XR_SUCCESS && ready() && state().find(R"("submission_api":"")") != std::string::npos,
        "A presenting desktop window outlives the session");
    const auto host_log = read(config / "CheekyFoveatedDLSS-Host.log");
    require(host_log.find("No desktop presentation") != std::string::npos && host_log.find("first_game_present_tick_complete") != std::string::npos,
        "Host log records both graphics sources");
    chain.Reset(); DestroyWindow(window);
    for (unsigned i = 0; i < 100 && !fs::exists(config / "CheekyFoveatedDLSS.ini"); ++i) Sleep(20);
    require(fs::exists(config / "CheekyFoveatedDLSS.ini"), "Settings are saved per game");
    for (const auto& entry : fs::directory_iterator(root / "Host"))
        require(entry.path().extension() == L".dll", "Nothing is written beside the installed host");
    std::printf("PASS: OpenXR layer %s opt-in, host loading, per-game settings, companion pipe, readiness without and with a desktop window\n", dx11 ? "DX11" : "DX12");
}

#include "loader.hpp"
#include "../shared/companion.hpp"
#include "../shared/native_vr_install.hpp"
#include "../shared/runtime_host_api.hpp"
#include "../standalone/host_api.hpp"

#include <cwchar>

namespace {
HMODULE g_module{};
volatile LONG g_state{};
volatile LONG g_factory_wait_timed_out{};
PVOID volatile g_worker{};
thread_local bool g_inside_worker{};

void report(const wchar_t* message) noexcept {
    OutputDebugStringW(message);
}

void enable_local_vulkan(HMODULE module) noexcept {
    // Publish before returning from DLL attach, before the game can create a
    // Vulkan instance. Only Kernel32 path/environment operations occur here;
    // the Vulkan loader loads the layer later, outside this entry point.
    wchar_t directory[32768]{}, existing[32768]{}, combined[32768]{};
    const DWORD length=GetModuleFileNameW(module,directory,ARRAYSIZE(directory));
    auto* filename=wcsrchr(directory,L'\\');
    constexpr wchar_t suffix[]=L"CheekyFoveatedDLSS\\Vulkan";
    if(!length || length>=ARRAYSIZE(directory) || !filename ||
        static_cast<size_t>(filename+1-directory)+ARRAYSIZE(suffix)>ARRAYSIZE(directory))return;
    wcscpy_s(filename+1,ARRAYSIZE(directory)-static_cast<size_t>(filename+1-directory),suffix);
    const auto attributes=GetFileAttributesW(directory);
    if(attributes==INVALID_FILE_ATTRIBUTES || !(attributes&FILE_ATTRIBUTE_DIRECTORY))return;
    // Respect and preserve an existing explicit search-path override as well
    // as other mods' additional implicit-layer directories.
    const wchar_t* variable=L"VK_IMPLICIT_LAYER_PATH";
    DWORD count=GetEnvironmentVariableW(variable,existing,ARRAYSIZE(existing));
    if(!count) {variable=L"VK_ADD_IMPLICIT_LAYER_PATH";count=GetEnvironmentVariableW(variable,existing,ARRAYSIZE(existing));}
    if(count>=ARRAYSIZE(existing))return;
    for(const wchar_t* part=existing;*part;) {
        const auto* end=wcschr(part,L';');const size_t size=end?static_cast<size_t>(end-part):wcslen(part);
        if(size==wcslen(directory) && _wcsnicmp(part,directory,size)==0)return;
        if(!end)break;part=end+1;
    }
    if(wcslen(directory)+count+2>ARRAYSIZE(combined))return;
    wcscpy_s(combined,directory);
    if(count){wcscat_s(combined,L";");wcscat_s(combined,existing);}
    if(!SetEnvironmentVariableW(variable,combined))report(L"Cheeky: could not activate the process-local Vulkan layer.\n");
}

bool load_host() {
    namespace companion = cheeky::companion;
    namespace native_vr = cheeky::native_vr;
    const auto loader = companion::module_file(g_module);
    if (loader.empty()) {
        report(L"Cheeky: cannot locate bootstrap DLL.\n");
        return false;
    }
    auto directory = loader.parent_path() / native_vr::folder_name;
    std::filesystem::path config;
    const auto marker = directory / native_vr::marker_name;
    if (GetFileAttributesW(marker.c_str()) != INVALID_FILE_ATTRIBUTES) {
        const auto install = native_vr::read_installation(marker);
        const auto program = companion::module_file();
        if (!install || program.empty()) {
            report(L"Cheeky: cannot read the Native VR Proxy installation.\n");
            return false;
        }
        if (!install->matches(program) || !companion::opted_in(program.filename().wstring())) return true;
        if (install->shared_runtime) {
            const auto layer = companion::layer_directory();
            config = companion::config_directory(program);
            if (layer.empty() || !layer.is_absolute() || config.empty()) {
                report(L"Cheeky: cannot locate the installed Native VR host or settings folder.\n");
                return false;
            }
            directory = layer / L"Host";
        }
    }

    // The host imports dxgi.dll, so loading it binds "dxgi.dll" to System32.
    // Every later LoadLibrary("dxgi.dll") then returns that module, and a
    // dxgi.dll proxy from another mod beside the game never loads in games
    // that load DXGI late. If no dxgi.dll is loaded yet and one sits beside the
    // executable, load it first so the host's import binds to it, as the game
    // itself would have. An already loaded DXGI module is left alone.
    if (GetModuleHandleW(L"dxgi.dll") == nullptr) {
        wchar_t local[32768]{};
        const DWORD local_length = GetModuleFileNameW(nullptr, local, ARRAYSIZE(local));
        wchar_t* slash = local_length != 0 && local_length < ARRAYSIZE(local) ? wcsrchr(local, L'\\') : nullptr;
        if (slash != nullptr && static_cast<size_t>(slash + 1 - local) + ARRAYSIZE(L"dxgi.dll") <= ARRAYSIZE(local)) {
            wcscpy_s(slash + 1, ARRAYSIZE(local) - static_cast<size_t>(slash + 1 - local), L"dxgi.dll");
            if (GetFileAttributesW(local) != INVALID_FILE_ATTRIBUTES)
                static_cast<void>(LoadLibraryExW(local, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH));
        }
    }

    // The host and runtime are packaged together in the resolved directory.
    const auto host = LoadLibraryExW((directory / native_vr::host_name).c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (host == nullptr) {
        report(L"Cheeky: missing or unloadable CheekyFoveatedDLSSHost.dll.\n");
        return false;
    }

    // Retain the reference even on initialization failure. A host may already
    // have installed process-resident hooks before reporting its error.
    if (!config.empty()) {
        const auto start = reinterpret_cast<CheekyHostStartWithConfigFn>(GetProcAddress(host, "CheekyHost_StartWithConfig"));
        return start && start(static_cast<unsigned>(CheekyRuntimeHost::native_vr), config.c_str());
    }
    const auto start = reinterpret_cast<CheekyHostStartFn>(GetProcAddress(host, "CheekyHost_Start"));
    return start && start(static_cast<unsigned>(CheekyRuntimeHost::standalone));
}

DWORD WINAPI start_host(void*) noexcept {
    g_inside_worker = true;
    // Windows serializes thread startup against DllMain notifications. The
    // thread is never waited for from an entry point, so host loading cannot
    // run under the entry point's loader lock.
    bool started{};
    try { started = load_host(); } catch (...) {}
    if (!started) report(L"Cheeky: host initialization failed. See the Cheeky host log.\n");
    InterlockedExchange(&g_state, started ? 2 : 3);
    return 0;
}
}

void cheeky_bootstrap_attach(HMODULE module) noexcept {
    g_module = module;
    enable_local_vulkan(module);
}

void cheeky_bootstrap_start() noexcept {
    if (InterlockedCompareExchange(&g_state, 1, 0) != 0) return;

    // Keep the worker's code mapped if the caller releases the loader DLL.
    HMODULE pinned{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&cheeky_bootstrap_start), &pinned)) {
        InterlockedExchange(&g_state, 3);
        return;
    }
    const HANDLE worker = CreateThread(nullptr, 0, start_host, nullptr, 0, nullptr);
    if (worker == nullptr) {
        report(L"Cheeky: could not start the host worker.\n");
        InterlockedExchange(&g_state, 3);
        return;
    }
    // One process-resident handle permits a successful factory call to wait
    // for startup before the game creates its first swap chain.
    InterlockedExchangePointer(&g_worker, worker);
}

void cheeky_bootstrap_after_factory() noexcept {
    if (g_inside_worker || InterlockedCompareExchange(&g_state, 0, 0) != 1 ||
        InterlockedCompareExchange(&g_factory_wait_timed_out, 0, 0) != 0) return;
    const HANDLE worker = InterlockedCompareExchangePointer(&g_worker, nullptr, nullptr);
    if (worker != nullptr && WaitForSingleObject(worker, 10000) == WAIT_TIMEOUT) {
        InterlockedExchange(&g_factory_wait_timed_out, 1);
        report(L"Cheeky: graphics host startup timed out; DXGI remains available.\n");
    }
}

extern "C" __declspec(dllexport) unsigned CheekyBootstrap_Status() noexcept {
    return static_cast<unsigned>(InterlockedCompareExchange(&g_state, 0, 0));
}

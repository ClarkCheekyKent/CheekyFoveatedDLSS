#include "layer_host.hpp"
#include "../third_party/vulkan/include/vulkan/vk_layer.h"
#include <mutex>

namespace {
using Negotiate = VkResult(VKAPI_PTR*)(VkNegotiateLayerInterface*);
using ObserverActive = bool (*)();
std::mutex negotiate_mutex;
Negotiate resident_observer{};
}

extern "C" __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL
CheekyVulkanObserve(VkNegotiateLayerInterface* info) noexcept {
    if (!info || info->loaderLayerInterfaceVersion < 2) return VK_ERROR_INITIALIZATION_FAILED;
    try {
        std::lock_guard lock(negotiate_mutex);
        if (resident_observer) return resident_observer(info);
        namespace host = cheeky::layer_host;
        namespace companion = cheeky::companion;
        const auto executable = companion::module_file();
        if (companion::layer_off() || !companion::opted_in(executable.filename().wstring()) ||
            cheeky::native_vr::manages(executable) || host::uevr_is_host())
            return VK_ERROR_INITIALIZATION_FAILED;

        HMODULE layer{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&CheekyVulkanObserve), &layer)) return VK_ERROR_INITIALIZATION_FAILED;
        const auto path = companion::module_file(layer).parent_path() / L"Host" / L"CheekyFoveatedDLSSRuntime.dll";
        // The Vulkan loader can unload this DLL after the last instance dies.
        // Reuse our observer if it is still resident when a new instance starts.
        auto runtime = GetModuleHandleW(path.c_str());
        const auto active = runtime ? reinterpret_cast<ObserverActive>(
            GetProcAddress(runtime, "CheekyVkSharedObserverActive")) : nullptr;
        const bool resident = active && active();
        if (!resident) {
            if (host::loaded_cheeky_module()) return VK_ERROR_INITIALIZATION_FAILED;
            runtime = LoadLibraryExW(path.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!runtime) return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto negotiate = reinterpret_cast<Negotiate>(GetProcAddress(runtime, "CheekyVkNegotiateObserver"));
        const auto result = negotiate ? negotiate(info) : VK_ERROR_INITIALIZATION_FAILED;
        // The Vulkan dispatch lives in the runtime, which owns its reference
        // for the rest of the process once negotiation succeeds.
        if (result == VK_SUCCESS) resident_observer = negotiate;
        else if (!resident) FreeLibrary(runtime);
        return result;
    } catch (...) { return VK_ERROR_INITIALIZATION_FAILED; }
}

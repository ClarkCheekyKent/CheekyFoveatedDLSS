#include "vulkan_calibration.hpp"
#include "vulkan_observer.hpp"
#include "vulkan_backend.hpp"
#include "ngx_frame_contract.hpp"
#include "ngx_parameter_overlay.hpp"
#include "runtime.hpp"
#include "diagnostics.hpp"
#include "ngx_runtime_discovery.hpp"
#include <MinHook.h>
#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>

namespace cheeky::foveated_dlss {
namespace {
struct Route {
    HMODULE module{};
    bool sr{}, cached{};
    VulkanNgxCallbacks callbacks{};

};
std::array<Route,8> routes{};
std::mutex hooks_mutex,features_mutex;
using Scope=VulkanNgxScope;
thread_local bool inside_cached_sr{};
struct GameFeature {
    unsigned type{},width{},height{},out_width{},out_height{},flags{},quality{},roughness{},hardware_depth{};
    unsigned creation_node{},visibility_node{};
};
std::unordered_map<const NgxHandle*,GameFeature> features;
void created(const NgxHandle* handle,unsigned type,const NgxParameters* p) {
    if(!handle || !p)return;
    std::lock_guard lock(features_mutex);
    features[handle]={type,get_ui(p,"Width"),get_ui(p,"Height"),get_ui(p,"OutWidth"),get_ui(p,"OutHeight"),
        get_ngx_integer_bits(p,"DLSS.Feature.Create.Flags"),get_ngx_integer_bits(p,"PerfQualityValue"),
        get_ngx_integer_bits(p,"DLSS.Roughness.Mode"),get_ngx_integer_bits(p,"DLSS.Use.HW.Depth"),
        get_ui(p,"CreationNodeMask"),get_ui(p,"VisibilityNodeMask")};
    if(type==1 || type==13)register_stereo_view(reinterpret_cast<std::uintptr_t>(handle));
}
template<unsigned I> NgxResult create(VkCommandBuffer cmd,unsigned type,NgxParameters* p,NgxHandle** out) {
    Scope scope;const auto result=routes[I].callbacks.create(cmd,type,p,out);
    if(vulkan_ngx_private_depth==1 && ngx_succeeded(result) && out)created(*out,type,p);
    return result;
}
template<unsigned I> NgxResult create1(VkDevice device,VkCommandBuffer cmd,unsigned type,NgxParameters* p,NgxHandle** out) {
    Scope scope;const auto result=routes[I].callbacks.create1(device,cmd,type,p,out);
    if(vulkan_ngx_private_depth==1 && ngx_succeeded(result) && out)created(*out,type,p);
    return result;
}
template<unsigned I> NgxResult evaluate(VkCommandBuffer cmd,const NgxHandle* handle,const NgxParameters* p,NgxProgressCallback callback) {
    Scope scope;
    auto& route=routes[I];
    struct SourceScope {
        bool previous{inside_cached_sr};
        explicit SourceScope(bool cached) { inside_cached_sr = previous || cached; }
        ~SourceScope() { inside_cached_sr = previous; }
    } source_scope(route.cached);
    if (route.sr && (route.cached || !source_scope.previous))
        diagnostic_note_vulkan_dlss_source(route.cached);
    if(vulkan_ngx_private_depth==1 && p && (route.callbacks.create || route.callbacks.create1) && route.callbacks.release) {
        GameFeature feature{};
        {std::lock_guard lock(features_mutex);const auto it=features.find(handle);if(it!=features.end())feature=it->second;}
        if(feature.type==1 || feature.type==13) {
            if(const auto api=vulkan_command_device(cmd))vulkan_runtime_frame(api->device);
            NgxParameterOverlay parameters(p);
            // Creation-time dimensions can be absent from per-frame parameter maps.
            for(const auto& pair:{std::pair{"Width",feature.width},{"Height",feature.height},{"OutWidth",feature.out_width},{"OutHeight",feature.out_height}})
                if(!get_ui(p,pair.first))parameters.Set(pair.first,pair.second);
            note_stereo_view_evaluation(reinterpret_cast<std::uintptr_t>(handle), 1,
                get_ui(&parameters,"DLSS.Render.Subrect.Dimensions.Width") ? get_ui(&parameters,"DLSS.Render.Subrect.Dimensions.Width") : get_ui(&parameters,"Width"),
                get_ui(&parameters,"DLSS.Render.Subrect.Dimensions.Height") ? get_ui(&parameters,"DLSS.Render.Subrect.Dimensions.Height") : get_ui(&parameters,"Height"),
                get_ui(&parameters,"OutWidth"),get_ui(&parameters,"OutHeight"));
            unsigned value{};
            if(!try_get_ngx_integer_bits(p,"DLSS.Feature.Create.Flags",value))parameters.Set("DLSS.Feature.Create.Flags",feature.flags);
            if(!try_get_ngx_integer_bits(p,"PerfQualityValue",value))parameters.Set("PerfQualityValue",feature.quality);
            if(feature.type==13) {
                if(!try_get_ngx_integer_bits(p,"DLSS.Roughness.Mode",value))parameters.Set("DLSS.Roughness.Mode",feature.roughness);
                if(!try_get_ngx_integer_bits(p,"DLSS.Use.HW.Depth",value))parameters.Set("DLSS.Use.HW.Depth",feature.hardware_depth);
                if(feature.creation_node && !get_ui(p,"CreationNodeMask"))parameters.Set("CreationNodeMask",feature.creation_node);
                if(feature.visibility_node && !get_ui(p,"VisibilityNodeMask"))parameters.Set("VisibilityNodeMask",feature.visibility_node);
            }
            DlssFrameContract frame{};NgxResult result{};
            if(read_ngx_frame_contract(&parameters,reinterpret_cast<std::uintptr_t>(handle),feature.type,frame)) {
                const auto settings=current_settings();
                if (!evaluate_vulkan_backend(cmd,&parameters,frame,settings,route.callbacks,result,handle,callback))
                    result=evaluate_vulkan_game_sr(cmd,handle,p,callback,route.callbacks,frame,!settings.enabled);
                if (ngx_succeeded(result)) vulkan_calibration_stamp(cmd,&parameters,frame);
                return result;
            }
        }
    }
    return route.callbacks.evaluate(cmd,handle,p,callback);
}
template<unsigned I> NgxResult release(NgxHandle* handle) {
    Scope scope;
    if(vulkan_ngx_private_depth==1){vulkan_release_view(reinterpret_cast<std::uintptr_t>(handle));unregister_stereo_view(reinterpret_cast<std::uintptr_t>(handle));std::lock_guard lock(features_mutex);features.erase(handle);}
    return routes[I].callbacks.release(handle);
}
template<unsigned I> bool install(HMODULE module) {
    auto& route=routes[I];route.module=module;
    std::array<wchar_t, 2048> path{};
    const auto length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (length && length < path.size()) {
        const std::wstring_view full(path.data(), length);
        route.sr = is_dlss_sr_runtime_path(full);
        route.cached = route.sr && !ngx_identity_equal(full.substr(full.find_last_of(L"/\\") + 1), L"nvngx_dlss.dll");
        if (route.cached) diagnostic_note_cached_dlss_loaded();
    }
    const auto hook=[&](const char* name,auto replacement,auto& original) {
        const auto target=GetProcAddress(module,name);if(!target)return false;
        void* trampoline{};
        if(MH_CreateHook(reinterpret_cast<void*>(target),reinterpret_cast<void*>(replacement),&trampoline)!=MH_OK)return false;
        original=reinterpret_cast<std::remove_reference_t<decltype(original)>>(trampoline);
        if(MH_EnableHook(reinterpret_cast<void*>(target))!=MH_OK)return false;
        return true;
    };
    const bool c=hook("NVSDK_NGX_VULKAN_CreateFeature",create<I>,route.callbacks.create);
    hook("NVSDK_NGX_VULKAN_CreateFeature1",create1<I>,route.callbacks.create1);
    const bool e=hook("NVSDK_NGX_VULKAN_EvaluateFeature",evaluate<I>,route.callbacks.evaluate);
    const bool r=hook("NVSDK_NGX_VULKAN_ReleaseFeature",release<I>,route.callbacks.release);
    trace_event("Vulkan NGX hook route=%u create=%u evaluate=%u release=%u",I,c,e,r);
    return c&&e&&r;
}
}
void vulkan_install_ngx_hooks(HMODULE module) noexcept {
    static thread_local bool installing{};
    if(installing)return;
    struct Guard { bool& value; Guard(bool& v):value(v){value=true;} ~Guard(){value=false;} } guard(installing);
    if(!module || !GetProcAddress(module,"NVSDK_NGX_VULKAN_EvaluateFeature"))return;
    std::lock_guard lock(hooks_mutex);
    for(const auto& route:routes)if(route.module==module)return;
    unsigned slot{};while(slot<routes.size() && routes[slot].module)++slot;
    if(slot==routes.size())return;
    const auto mh=MH_Initialize();if(mh!=MH_OK && mh!=MH_ERROR_ALREADY_INITIALIZED)return;
    HMODULE pinned{};if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,reinterpret_cast<LPCWSTR>(module),&pinned))return;
    using Install=bool(*)(HMODULE);
    static constexpr Install installers[]={install<0>,install<1>,install<2>,install<3>,install<4>,install<5>,install<6>,install<7>};
    installers[slot](module);
}
}

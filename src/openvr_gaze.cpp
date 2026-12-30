#include "eye_calibration.hpp"
#include "eye_identity_gpu.hpp"
#include "gaze_foveation.hpp"
#include "openvr_gaze.hpp"
#include "openvr_gaze_math.hpp"
#include "openvr_menu.hpp"
#include "openvr_vtable_hook.hpp"
#include "varjo_gaze.hpp"
#include "gaze_math.hpp"
#include "diagnostics.hpp"
#include "runtime.hpp"
#include <Windows.h>
#include <Psapi.h>
#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <openvr.h>
#include <MinHook.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace cheeky::foveated_dlss {
namespace {
using Microsoft::WRL::ComPtr;
using GetInterface = void* (__cdecl*)(const char*,vr::EVRInitError*);
using Shutdown = void (__cdecl*)();
using InterfaceValid = bool (__cdecl*)(const char*);
using InitToken = std::uint32_t (__cdecl*)();
using Wait = vr::EVRCompositorError (*)(void*,vr::TrackedDevicePose_t*,std::uint32_t,vr::TrackedDevicePose_t*,std::uint32_t);
using Submit = vr::EVRCompositorError (*)(void*,vr::EVREye,const vr::Texture_t*,const vr::VRTextureBounds_t*,vr::EVRSubmitFlags);
using SubmitArray = vr::EVRCompositorError (*)(void*,vr::EVREye,const vr::Texture_t*,std::uint32_t,const vr::VRTextureBounds_t*,vr::EVRSubmitFlags);
std::mutex state_mutex;
GetInterface get_interface{};
Shutdown original_shutdown{};
HMODULE api_module{};
std::vector<void*> hooks;
std::mutex hook_mutex;
std::vector<OpenVRVtableHook> vtable_hooks;
std::vector<HMODULE> retained_modules;
std::atomic<bool> stopping{};
std::atomic<unsigned> submission_graphics_api{};
std::atomic<bool> late_recovery_enabled{};
ULONGLONG next_recovery_check{}; // hook_mutex
bool recovery_token_valid{}, recovery_reshade_reported{};
std::uint32_t recovery_token{};
bool runtime_stopping{}; // protected by state_mutex
CheekyGazeSnapshotV1 snapshot{};
std::uint64_t generation=0x8000000000000001ULL, frame{}, simulation_start{};
thread_local unsigned wait_depth{};
thread_local unsigned submit_depth{};
std::uint32_t pattern{};
bool simulate{};
std::atomic<bool> runtime_gaze_wanted{};
// Periodic gaze-source counts while runtime gaze is selected; state_mutex.
struct GazeSourceSummary {
    unsigned frames{}, steamvr_valid{}, varjo_session{}, varjo_valid{};
    ULONGLONG next{};
} gaze_summary;
struct Submitted {
    ComPtr<IUnknown> identity;
    CheekyGazeViewV1 view{};
    ULONGLONG observed{};
};
std::array<std::vector<Submitted>,2> submitted;
using Retired = decltype(submitted);
std::uint64_t qpc() { LARGE_INTEGER n{}; QueryPerformanceCounter(&n); return static_cast<std::uint64_t>(n.QuadPart); }
void clear_state(Retired& retired) {
    snapshot={}; retired.swap(submitted); ++generation; simulation_start=0;
    submission_graphics_api.store(0);
}
void shutdown_hook() {
    // Exclude runtime queries without holding our mutex across runtime cleanup,
    // which can invoke ReShade resource destruction callbacks.
    {
        Retired retired;
        std::lock_guard lock(state_mutex);
        runtime_stopping=true;
        clear_state(retired);
    }
    original_shutdown();
    std::lock_guard lock(state_mutex);
    runtime_stopping=false;
}
bool own_menu_allows_gaze() {
    vr::EVRInitError error{};
    auto* overlay = static_cast<vr::IVROverlay*>(get_interface(vr::IVROverlay_Version, &error));
    return overlay && error == vr::VRInitError_None &&
        cheeky::openvr_menu_allows_gaze(*overlay, GetCurrentProcessId());
}
void observe_frame(bool focused) {
    if (stopping.load()) return;
    Retired retired; // Release resources after state_mutex, outside coordinator lock order.
    std::lock_guard lock(state_mutex);
    if (runtime_stopping) return;
    vr::EVRInitError error{};
    auto* system=static_cast<vr::IVRSystem*>(get_interface(vr::IVRSystem_Version,&error));
    if (!system || error!=vr::VRInitError_None) { clear_state(retired); return; }
    const auto now=GetTickCount64();
    snapshot={};
    snapshot.abi_version=CHEEKY_GAZE_ABI_VERSION;
    snapshot.structure_size=sizeof(snapshot);
    snapshot.view_count=2;
    snapshot.sequence=++frame;
    // Opaque frame stamp for shared mapping/freshness policy; not an XrTime.
    snapshot.predicted_display_time=static_cast<std::int64_t>(frame);
    snapshot.sample_time=snapshot.predicted_display_time;
    snapshot.publication_qpc=qpc();
    snapshot.session_generation=generation;
    snapshot.swapchain_generation=generation;
    snapshot.status_flags=CHEEKY_GAZE_STATUS_LAYER_ACTIVE|CHEEKY_GAZE_STATUS_OPENVR;
    // Our menu's laser mode consumes controller input without invalidating
    // eye tracking. Preserve scene-focus/head-pose and sample-validity checks.
    if (focused && (system->IsInputAvailable() || own_menu_allows_gaze()))
        snapshot.status_flags|=CHEEKY_GAZE_STATUS_SESSION_FOCUSED;
    const char* runtime=system->GetRuntimeVersion();
    sprintf_s(snapshot.runtime_name,"SteamVR / OpenVR %s",runtime ? runtime : "");
    vr::HmdVector2_t ndc[2]{};
    float ray[3]{0,0,-1}, next_ray[3]{};
    bool valid=!simulate && system->GetEyeTrackedFoveationCenter(&ndc[0],&ndc[1]);
    const bool steamvr_valid=valid;
    // Varjo's SteamVR driver never forwards gaze; read the Varjo runtime directly.
    bool varjo_session{};
    const bool varjo=!simulate && !valid && read_varjo_gaze(ray,varjo_session);
    valid=valid || varjo;
    if (varjo_session)
        sprintf_s(snapshot.runtime_name,"SteamVR / OpenVR %s + Varjo gaze",runtime ? runtime : "");
    vr::ETrackedPropertyError property_error{};
    if (valid || varjo_session || system->GetBoolTrackedDeviceProperty(0,vr::Prop_SupportsXrEyeGazeInteraction_Bool,&property_error))
        snapshot.status_flags|=CHEEKY_GAZE_STATUS_SYSTEM_SUPPORTED;
    if (!simulate && runtime_gaze_wanted.load()) {
        auto& s=gaze_summary;
        ++s.frames; s.steamvr_valid+=steamvr_valid; s.varjo_session+=varjo_session; s.varjo_valid+=varjo;
        if (now>=s.next) {
            if (s.next) trace_event("OpenVR gaze sources frames=%u steamvr_valid=%u varjo_session=%u varjo_valid=%u focused=%d",
                s.frames,s.steamvr_valid,s.varjo_session,s.varjo_valid,focused ? 1 : 0);
            s={}; s.next=now+10000;
        }
    }
    bool next_valid=false;
    if (simulate) {
        snapshot.status_flags|=CHEEKY_GAZE_STATUS_SIMULATED;
        if (!simulation_start) simulation_start=now;
        const double elapsed=(now-simulation_start)/1000.0;
        auto direction=[](const gaze_math::Pose& pose,float* result) {
            const auto& q=pose.orientation;
            result[0]=-2*(q.x*q.z+q.w*q.y);
            result[1]=-2*(q.y*q.z-q.w*q.x);
            result[2]=-(1-2*(q.x*q.x+q.y*q.y));
        };
        direction(gaze_math::simulated_gaze_pose({},elapsed,pattern),ray);
        next_valid=pattern==2 || pattern==3;
        if (next_valid) direction(gaze_math::simulated_gaze_pose({},gaze_math::next_simulated_jump_time(elapsed,pattern),pattern),next_ray);
        valid=gaze_math::simulated_gaze_valid(elapsed,pattern);
    }
    bool mapped=true;
    for (unsigned eye=0;eye<2;++eye) {
        auto& history=submitted[eye];
        for (auto& entry:history) if (now-entry.observed>500) retired[eye].push_back(std::move(entry));
        history.erase(std::remove_if(history.begin(),history.end(),[](const Submitted& s){return !s.view.resource_identity;}),history.end());
        auto& view=snapshot.views[eye];
        if (!history.empty()) view=history.back().view;
        else mapped=false;
        view.structure_size=sizeof(view); view.view_index=eye;
        float left{},right{},top{},bottom{};
        const auto e=static_cast<vr::EVREye>(eye);
        system->GetProjectionRaw(e,&left,&right,&top,&bottom);
        const auto transform=system->GetEyeToHeadTransform(e);
        const float forward[3]{0,0,-1};
        if (openvr_project_direction(transform.m,left,right,top,bottom,forward,view.forward_u,view.forward_v)) {
            view.flags|=CHEEKY_GAZE_VIEW_FOV_VALID|CHEEKY_GAZE_VIEW_FORWARD_VALID;
            view.fov_left=std::atan(left); view.fov_right=std::atan(right);
            view.fov_up=-std::atan(top); view.fov_down=-std::atan(bottom);
        } else valid=false;
        const bool projected=simulate || varjo
            ? openvr_project_direction(transform.m,left,right,top,bottom,ray,view.center_u,view.center_v)
            : openvr_ndc_center(ndc[eye].v[0],ndc[eye].v[1],view.center_u,view.center_v);
        valid=valid && projected;
        if (simulate && next_valid && openvr_project_direction(transform.m,left,right,top,bottom,next_ray,view.next_jump_u,view.next_jump_v))
            view.flags|=CHEEKY_GAZE_VIEW_NEXT_JUMP_VALID;
    }
    if (mapped) snapshot.status_flags|=CHEEKY_GAZE_STATUS_MAPPING_READY;
    if (valid && focused) {
        snapshot.status_flags|=CHEEKY_GAZE_STATUS_GAZE_VALID|CHEEKY_GAZE_STATUS_ACTION_ACTIVE;
        for (auto& view:snapshot.views) view.flags|=CHEEKY_GAZE_VIEW_ORIENTATION_VALID;
    }
}
void observe_submit(vr::EVREye eye,const vr::Texture_t* texture,const vr::VRTextureBounds_t* bounds,
    std::uint32_t slice,vr::EVRSubmitFlags flags,vr::EVRCompositorError result) {
    if (stopping.load() || eye<0 || eye>1) return;
    Submitted entry;
    std::vector<Submitted> retired;
    bool valid=result==vr::VRCompositorError_None && texture && texture->handle && slice==0;
    std::uint32_t width{},height{};
    // Reject nonstandard layouts rather than interpreting their payload as a 2D image.
    valid=valid && (static_cast<unsigned>(flags)&~static_cast<unsigned>(vr::Submit_TextureWithPose|vr::Submit_TextureWithDepth|vr::Submit_FrameDiscontinuity))==0;
    if (valid && texture->eType==vr::TextureType_DirectX) {
        ComPtr<ID3D11Texture2D> resource;
        valid=SUCCEEDED(static_cast<IUnknown*>(texture->handle)->QueryInterface(IID_PPV_ARGS(&resource)));
        if (valid) {
            D3D11_TEXTURE2D_DESC desc{}; resource->GetDesc(&desc);
            valid=desc.ArraySize==1 && desc.SampleDesc.Count==1;
            width=desc.Width; height=desc.Height;
            resource.As(&entry.identity);
        }
    } else if (valid && texture->eType==vr::TextureType_DirectX12) {
        const auto* data=static_cast<const vr::D3D12TextureData_t*>(texture->handle);
        valid=data->m_pResource!=nullptr;
        if (valid) {
            const auto desc=data->m_pResource->GetDesc();
            valid=desc.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.DepthOrArraySize==1 &&
                desc.SampleDesc.Count==1 && desc.Width<=UINT32_MAX;
            width=static_cast<std::uint32_t>(desc.Width); height=desc.Height;
            data->m_pResource->QueryInterface(IID_PPV_ARGS(&entry.identity));
        }
    } else if(valid && texture->eType==vr::TextureType_Vulkan) {
        const auto* data=static_cast<const vr::VRVulkanTextureData_t*>(texture->handle);
        valid=data->m_nImage!=0 && data->m_nSampleCount==1;
        width=data->m_nWidth;height=data->m_nHeight;entry.view.resource_identity=data->m_nImage;
    } else valid=false;
    const vr::VRTextureBounds_t full{0,0,1,1};
    const auto& b=bounds ? *bounds : full;
    auto& view=entry.view;
    valid=valid && (entry.identity || entry.view.resource_identity) && openvr_bounds(b.uMin,b.uMax,width,view.image_rect_x,view.image_rect_width) &&
        openvr_bounds(b.vMin,b.vMax,height,view.image_rect_y,view.image_rect_height);
    std::lock_guard lock(state_mutex);
    if (runtime_stopping) return;
    if (result==vr::VRCompositorError_None && texture && texture->handle) {
        const unsigned api=texture->eType==vr::TextureType_DirectX ? 11 :
            texture->eType==vr::TextureType_DirectX12 ? 12 : texture->eType==vr::TextureType_Vulkan ? 100 : 0;
        submission_graphics_api.store(api);
    }
    auto& history=submitted[eye];
    if (!valid) { if (!history.empty()) { retired.swap(history); ++generation; } return; }
    view.structure_size=sizeof(view); view.view_index=eye;
    if(entry.identity)view.resource_identity=reinterpret_cast<std::uint64_t>(entry.identity.Get());
    view.swapchain_identity=view.resource_identity;
    view.flags=CHEEKY_GAZE_VIEW_RESOURCE_VALID;
    entry.observed=GetTickCount64();
    if (!history.empty()) {
        const auto& previous=history.back().view;
        if (previous.image_rect_x!=view.image_rect_x || previous.image_rect_y!=view.image_rect_y ||
            previous.image_rect_width!=view.image_rect_width || previous.image_rect_height!=view.image_rect_height) {
            retired.swap(history); ++generation;
        }
    }
    const bool first=history.empty();
    history.erase(std::remove_if(history.begin(),history.end(),[&](const Submitted& s){return s.view.resource_identity==view.resource_identity;}),history.end());
    if (history.size()>=4) { retired.push_back(std::move(history.front())); history.erase(history.begin()); }
    history.push_back(std::move(entry));
    if (first) trace_event("OpenVR submit eye=%u resource=0x%llx rect=%d,%d %ux%u",static_cast<unsigned>(eye),
        static_cast<unsigned long long>(view.resource_identity),view.image_rect_x,view.image_rect_y,view.image_rect_width,view.image_rect_height);
}
// Separate original slot values for each ABI version. Do not deduplicate by
// implementation address: unrelated methods can share the same forwarding thunk.
std::uint64_t capture_eye_submission(vr::EVREye eye, const vr::Texture_t* texture,
    unsigned slice, const vr::VRTextureBounds_t* bounds, vr::EVRSubmitFlags flags) {
    if (!eye_calibration_enabled()) return 0;
    const auto supported = vr::Submit_TextureWithPose | vr::Submit_TextureWithDepth | vr::Submit_FrameDiscontinuity;
    if (!texture || !texture->handle || (static_cast<unsigned>(flags) & ~static_cast<unsigned>(supported))) {
        eye_calibration_unsupported_submit(); return 0;
    }
    const vr::VRTextureBounds_t full{0, 0, 1, 1}; const auto& b = bounds ? *bounds : full;
    if (texture->eType == vr::TextureType_DirectX) {
        ComPtr<ID3D11Texture2D> image;
        if (SUCCEEDED(static_cast<IUnknown*>(texture->handle)->QueryInterface(IID_PPV_ARGS(&image))))
            return eye_calibration_submit(image.Get(), unsigned(eye), b.uMin, b.vMin, b.uMax, b.vMax, slice);
    } else if (texture->eType == vr::TextureType_DirectX12) {
        const auto* image = static_cast<const vr::D3D12TextureData_t*>(texture->handle);
        return eye_calibration_submit12(image->m_pResource, image->m_pCommandQueue, unsigned(eye),
            b.uMin, b.vMin, b.uMax, b.vMax, slice);
    }
    eye_calibration_unsupported_submit(); return 0;
}
// Shadow eye identity thumbnail of a D3D12 eye image, read on the game's
// queue before the runtime owns it. OpenVR D3D12 images are pixel-shader
// resources at submit.
void sample_eye_identity_submission(vr::EVREye eye, const vr::Texture_t* texture, unsigned slice,
    const vr::VRTextureBounds_t* bounds) noexcept {
    if (!texture || !texture->handle || texture->eType != vr::TextureType_DirectX12 ||
        (eye != vr::Eye_Left && eye != vr::Eye_Right) || !eye_identity_gpu_enabled()) return;
    const vr::VRTextureBounds_t full{0, 0, 1, 1}; const auto& b = bounds ? *bounds : full;
    const auto* image = static_cast<const vr::D3D12TextureData_t*>(texture->handle);
    eye_identity_gpu12_submission(image->m_pResource, image->m_pCommandQueue,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, unsigned(eye), slice, b.uMin, b.vMin, b.uMax, b.vMax);
}
template<unsigned N> struct CompositorHooks {
    static inline Wait wait{};
    static inline Submit submit{};
    static inline SubmitArray array{};
    static vr::EVRCompositorError wait_hook(void* self,vr::TrackedDevicePose_t* r,std::uint32_t nr,vr::TrackedDevicePose_t* g,std::uint32_t ng) {
        ++wait_depth;
        const auto result=wait(self,r,nr,g,ng);
        if (--wait_depth==0) {
            observe_frame(result==vr::VRCompositorError_None && (!r || nr==0 || r[0].bPoseIsValid));
            if (result == vr::VRCompositorError_None) eye_calibration_frame();
            eye_calibration_tick();
        }
        return result;
    }
    static vr::EVRCompositorError submit_hook(void* self,vr::EVREye eye,const vr::Texture_t* texture,const vr::VRTextureBounds_t* bounds,vr::EVRSubmitFlags flags) {
        ++submit_depth;
        // Read before forwarding: the runtime owns the submitted texture after
        // the original call. D3D12 restores the OpenVR pixel-shader state.
        const auto calibration_ticket = submit_depth == 1 ? capture_eye_submission(eye, texture, 0, bounds, flags) : 0;
        if (submit_depth == 1) sample_eye_identity_submission(eye, texture, 0, bounds);
        LARGE_INTEGER submitted_at{}; QueryPerformanceCounter(&submitted_at);
        const auto result=submit(self,eye,texture,bounds,flags);
        eye_calibration_result(calibration_ticket, int(result));
        if (submit_depth==1 && result==vr::VRCompositorError_None && texture && (eye==vr::Eye_Left || eye==vr::Eye_Right))
            eye_identity_note_release(1U << unsigned(eye), std::uint64_t(submitted_at.QuadPart));
        if (--submit_depth==0) observe_submit(eye,texture,bounds,0,flags,result); return result;
    }
    static vr::EVRCompositorError array_hook(void* self,vr::EVREye eye,const vr::Texture_t* texture,std::uint32_t slice,const vr::VRTextureBounds_t* bounds,vr::EVRSubmitFlags flags) {
        ++submit_depth;
        const auto ticket = submit_depth == 1 ? capture_eye_submission(eye, texture, slice, bounds, flags) : 0;
        if (submit_depth == 1) sample_eye_identity_submission(eye, texture, slice, bounds);
        LARGE_INTEGER submitted_at{}; QueryPerformanceCounter(&submitted_at);
        const auto result=array(self,eye,texture,slice,bounds,flags);
        eye_calibration_result(ticket, int(result));
        if (submit_depth==1 && result==vr::VRCompositorError_None && texture && (eye==vr::Eye_Left || eye==vr::Eye_Right))
            eye_identity_note_release(1U << unsigned(eye), std::uint64_t(submitted_at.QuadPart));
        if (--submit_depth==0) observe_submit(eye,texture,bounds,slice,flags,result); return result;
    }
};
bool install(void* target,void* detour,void** original) {
    if (std::find(hooks.begin(),hooks.end(),target)!=hooks.end()) return true;
    if (MH_CreateHook(target,detour,original)!=MH_OK) return false;
    // Keep implementation code mapped until hooks have been removed, even after VR shutdown.
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,reinterpret_cast<LPCWSTR>(target),&module)) {
        MH_RemoveHook(target); return false;
    }
    if (MH_EnableHook(target)!=MH_OK) { MH_RemoveHook(target); FreeLibrary(module); return false; }
    retained_modules.push_back(module); hooks.push_back(target); return true;
}
bool install_slot(void** slot,void* detour,void** original) {
    for (const auto& hook:vtable_hooks) if (hook.slot==slot) return true;
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,reinterpret_cast<LPCWSTR>(slot),&module)) return false;
    OpenVRVtableHook hook;
    if (!hook.install(slot,detour,original)) { FreeLibrary(module); return false; }
    retained_modules.push_back(module); vtable_hooks.push_back(hook); return true;
}
template<unsigned N> bool arm(const char* version,void* object) {
    auto** vtable=*static_cast<void***>(object);
    const auto slot=openvr_submit_slot(version);
    const auto before=vtable_hooks.size();
    using H=CompositorHooks<N>;
    const bool wait_ok=install_slot(&vtable[2],reinterpret_cast<void*>(&H::wait_hook),reinterpret_cast<void**>(&H::wait));
    const bool submit_ok=install_slot(&vtable[slot],reinterpret_cast<void*>(&H::submit_hook),reinterpret_cast<void**>(&H::submit));
    bool array_ok=true;
    if constexpr (N<2) array_ok=install_slot(&vtable[slot+1],reinterpret_cast<void*>(&H::array_hook),reinterpret_cast<void**>(&H::array));
    if (vtable_hooks.size()!=before) trace_event("OpenVR compositor table hooks armed interface=%s",version);
    return wait_ok && submit_ok && array_ok;
}
bool arm_compositor(const char* version,void* object) {
    if (!std::strcmp(version,"IVRCompositor_029")) return arm<0>(version,object);
    if (!std::strcmp(version,"IVRCompositor_028")) return arm<1>(version,object);
    if (!std::strcmp(version,"IVRCompositor_027")) return arm<2>(version,object);
    if (!std::strcmp(version,"IVRCompositor_022")) return arm<3>(version,object);
    return false;
}
bool reshade_interface_owner_present() noexcept {
    // ReShade can be renamed to dxgi/d3d11/etc.; identify its public API rather
    // than a filename. If enumeration is incomplete, do not probe interfaces.
    std::array<HMODULE, 2048> modules{};
    DWORD bytes{};
    if (!K32EnumProcessModules(GetCurrentProcess(), modules.data(), sizeof(modules), &bytes) || bytes > sizeof(modules)) return true;
    for (std::size_t i = 0; i < bytes / sizeof(HMODULE); ++i)
        if (GetProcAddress(modules[i], "ReShadeRegisterAddon") && GetProcAddress(modules[i], "ReShadeUnregisterAddon")) return true;
    return false;
}
void recover_cached_compositors() {
    if (!late_recovery_enabled.load() || !get_interface) return;
    const auto now = GetTickCount64();
    if (now < next_recovery_check) return;
    next_recovery_check = now + 1000;
    const auto valid = reinterpret_cast<InterfaceValid>(GetProcAddress(api_module, "VR_IsInterfaceVersionValid"));
    if (!valid) return;
    if (reshade_interface_owner_present()) {
        if (!recovery_reshade_reported) {
            log_info("OpenVR cached-interface recovery deferred to application requests while ReShade is loaded");
            recovery_reshade_reported = true;
        }
        return;
    }
    std::lock_guard state_lock(state_mutex);
    if (runtime_stopping || stopping.load()) return;
    const auto token_fn = reinterpret_cast<InitToken>(GetProcAddress(api_module, "VR_GetInitToken"));
    const auto token = token_fn ? token_fn() : 0;
    if (token_fn && recovery_token_valid && token == recovery_token) return;
    constexpr const char* versions[]{"IVRCompositor_029", "IVRCompositor_028", "IVRCompositor_027", "IVRCompositor_022"};
    std::array<void*, std::size(versions)> objects{};
    for (std::size_t i = 0; i < objects.size(); ++i) {
        // Valve's validity query and generic getter return false/NotInitialized
        // when no session exists. Neither loads or initializes OpenVR. An init
        // token alone is insufficient: it also increments during shutdown.
        if (!valid(versions[i])) continue;
        vr::EVRInitError error{};
        auto* object = get_interface(versions[i], &error);
        if (object && error == vr::VRInitError_None) objects[i] = object;
    }
    bool found{}, complete{true};
    for (std::size_t i = 0; i < objects.size(); ++i) {
        if (!objects[i]) continue;
        const auto table = *static_cast<void***>(objects[i]);
        bool ambiguous{};
        for (std::size_t j = 0; j < objects.size(); ++j)
            if (i != j && objects[j] && table == *static_cast<void***>(objects[j]) &&
                openvr_submit_slot(versions[i]) != openvr_submit_slot(versions[j])) ambiguous = true;
        // A wrapper advertising incompatible layouts on the same table is not
        // enough evidence to patch either layout. Future application requests
        // can still provide the exact selected interface through interface_hook.
        if (ambiguous) { complete = false; continue; }
        const bool armed = arm_compositor(versions[i], objects[i]);
        found |= armed; complete &= armed;
    }
    if (found && complete && token_fn) { recovery_token = token; recovery_token_valid = true; }
}
void* interface_hook(const char* version,vr::EVRInitError* error) {
    auto* object=get_interface(version,error);
    if (!object || stopping.load() || !openvr_submit_slot(version)) return object;
    std::lock_guard lock(hook_mutex);
    if (stopping.load()) return object;
    arm_compositor(version,object);
    return object;
}
}
void enable_openvr_late_recovery(bool enabled) noexcept { late_recovery_enabled.store(enabled, std::memory_order_release); }
namespace {
// Returns whether the application has loaded OpenVR.
bool poll_compositor_hooks() noexcept {
    std::lock_guard lock(hook_mutex);
    if (stopping.load()) return false;
    if (!api_module) {
        if (!GetModuleHandleExW(0,L"openvr_api.dll",&api_module)) return false;
    }
    if (!original_shutdown) {
        auto* target=reinterpret_cast<void*>(GetProcAddress(api_module,"VR_ShutdownInternal"));
        if (!target || !install(target,reinterpret_cast<void*>(&shutdown_hook),reinterpret_cast<void**>(&original_shutdown))) return false;
    }
    if (!get_interface) {
        auto* target=reinterpret_cast<void*>(GetProcAddress(api_module,"VR_GetGenericInterface"));
        if (target) install(target,reinterpret_cast<void*>(&interface_hook),reinterpret_cast<void**>(&get_interface));
    }
    // Observe the interfaces requested by the application. Proactively querying
    // every version can also force ReShade to select the wrong first interface.
    // Native hosts may recover a cached compositor only without that conflict.
    try { recover_cached_compositors(); }
    catch (...) { log_warning("OpenVR cached-interface recovery failed; waiting for an application request"); }
    return true;
}
}
void poll_openvr_hooks() noexcept {
    if (stopping.load()) return;
    // Outside hook_mutex: opening a Varjo session performs runtime IPC.
    if (poll_compositor_hooks()) poll_varjo_gaze(runtime_gaze_wanted.load());
}
bool attach_openvr_compositor(void* compositor) noexcept {
    if (!compositor || stopping.load()) return false;
    poll_openvr_hooks();
    std::lock_guard hooks_lock(hook_mutex);
    if (stopping.load() || !get_interface) return false;
    std::lock_guard state_lock(state_mutex);
    if (runtime_stopping) return false;
    // UEVR has already requested/cached its compositor, so ReShade's first-ABI
    // selection has already happened. Use our original export and arm only the
    // object the host actually uses, not the compatibility wrappers we probe.
    for (const auto* version : {"IVRCompositor_027", "IVRCompositor_029", "IVRCompositor_028", "IVRCompositor_022"}) {
        vr::EVRInitError error{};
        if (get_interface(version,&error)==compositor && error==vr::VRInitError_None) {
            const bool armed=arm_compositor(version,compositor);
            if (armed) trace_event("OpenVR cached host compositor attached interface=%s",version);
            return armed;
        }
    }
    return false;
}
void stop_openvr_hooks() noexcept {
    stopping.store(true);
    stop_varjo_gaze();
    eye_calibration_stop();
    std::lock_guard hooks_lock(hook_mutex);
    for (auto it=vtable_hooks.rbegin();it!=vtable_hooks.rend();++it) it->restore();
    for (auto* target:hooks) MH_DisableHook(target);
    Retired retired;
    std::lock_guard lock(state_mutex);
    clear_state(retired);
    // Trampolines are removed by the shared MinHook owner immediately after this.
    // Retain target modules through that teardown; process exit releases them.
}
unsigned openvr_submission_graphics_api() noexcept {
    return submission_graphics_api.load();
}
bool read_openvr_gaze(const Settings& settings,IUnknown* resource,CheekyGazeSnapshotV1& output,std::uint64_t native_identity) noexcept {
    std::lock_guard lock(state_mutex);
    const bool next_simulate=settings.center_mode==FoveationCenterMode::simulated_gaze;
    runtime_gaze_wanted.store(settings.center_mode==FoveationCenterMode::openxr_gaze);
    if (next_simulate!=simulate || pattern!=settings.simulation_pattern) simulation_start=0;
    simulate=next_simulate; pattern=settings.simulation_pattern;
    if (snapshot.abi_version!=CHEEKY_GAZE_ABI_VERSION) return false;
    output=snapshot;
    if (snapshot.swapchain_generation!=generation)
        output.status_flags&=~CHEEKY_GAZE_STATUS_MAPPING_READY;
    LARGE_INTEGER frequency{}; QueryPerformanceFrequency(&frequency);
    const auto current_qpc=qpc();
    if (current_qpc<output.publication_qpc ||
        static_cast<double>(current_qpc-output.publication_qpc)/frequency.QuadPart>0.050)
        output.status_flags&=~(CHEEKY_GAZE_STATUS_GAZE_VALID|CHEEKY_GAZE_STATUS_SESSION_FOCUSED);
    ComPtr<IUnknown> identity;
    if (resource) resource->QueryInterface(IID_PPV_ARGS(&identity));
    const auto id=native_identity?native_identity:reinterpret_cast<std::uint64_t>(identity.Get());
    const auto now=GetTickCount64();
    // Select an observed member of the game's rotating render-target set for
    // exact matching. Other-eye metadata remains available to existing routes.
    for (unsigned eye=0;eye<2;++eye) {
        for (const auto& entry:submitted[eye]) {
            if (id && entry.view.resource_identity==id && now-entry.observed<=500) {
                auto& v=output.views[eye];
                v.resource_identity=entry.view.resource_identity;
                v.swapchain_identity=entry.view.swapchain_identity;
                v.image_rect_x=entry.view.image_rect_x; v.image_rect_y=entry.view.image_rect_y;
                v.image_rect_width=entry.view.image_rect_width; v.image_rect_height=entry.view.image_rect_height;
                v.flags|=CHEEKY_GAZE_VIEW_RESOURCE_VALID;
            }
        }
    }
    return true;
}
}
